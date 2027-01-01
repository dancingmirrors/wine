/*
 * Scheduler priority management
 *
 * Copyright (C) 2015 Joakim Hernberg
 * Copyright (C) 2015 Sebastian Lackner
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "config.h"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE  /* for SCHED_BATCH, SCHED_IDLE */
#endif
#include <assert.h>
#include <stdio.h>
#include <stdarg.h>
#ifdef HAVE_SYS_RESOURCE_H
# include <sys/resource.h>
#endif
#ifdef HAVE_SYS_SYSCALL_H
# include <sys/syscall.h>
#endif
#ifdef HAVE_SCHED_H
# include <sched.h>
#endif
#include <unistd.h>
#ifndef SCHED_RESET_ON_FORK
# define SCHED_RESET_ON_FORK 0x40000000
#endif
#ifndef SCHED_IDLE
 #define SCHED_IDLE 5
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "winternl.h"
#include "process.h"
#include "thread.h"

#if defined(__linux__) && defined(HAVE_SYS_RESOURCE_H) && defined(HAVE_SCHED_H)

/* slice requested for time critical threads, 100 us is the minimum */
#define SHORT_SLICE_NS 100000

static int thread_base_priority = -1;  /* SCHED_FIFO base priority, or -1 if not used */
static int nice_limit;                 /* lowest niceness we can use, or 0 if not used */

/* The libc functions operate on processes instead of threads according to POSIX. glibc doesn't
 * care, but musl refuses to implement something else and always fails with ENOSYS. */
static int set_scheduler( int unix_tid, int policy, const struct sched_param *param )
{
    return syscall( __NR_sched_setscheduler, unix_tid, policy, param );
}

/* gets the priority value from an environment variable */
static int get_priority( const char *variable, int min, int max )
{
    const char *env;
    int val;

    env = getenv( variable );
    if (!env) return -1;

    val = atoi( env );
    if (val >= min && val <= max) return val;
    fprintf( stderr, "wineserver: %s should be between %d and %d\n", variable, min, max );
    return -1;
}

/* check if we can use niceness for thread priorities */
static void init_niceness(void)
{
    int prev = getpriority( PRIO_PROCESS, 0 );
    struct rlimit rlimit;

    /* if wineserver has cap_sys_nice we are unlimited, but leave -20 to the user */
    if (!setpriority( PRIO_PROCESS, 0, -20 ))
    {
        setpriority( PRIO_PROCESS, 0, prev );
        nice_limit = -19;
    }

#ifdef RLIMIT_NICE
    if (!nice_limit && !getrlimit( RLIMIT_NICE, &rlimit ))
    {
        rlimit.rlim_cur = rlimit.rlim_max;
        setrlimit( RLIMIT_NICE, &rlimit );
        /* without a negative limit we wouldn't be able to raise the priority again after lowering it */
        if (rlimit.rlim_max > 20) nice_limit = max( -20, 20 - (int)min( rlimit.rlim_max, 40 ));
    }
#endif
    if (nice_limit && debug_level) fprintf( stderr, "wineserver: using niceness in the [%d,%d] range\n",
                                            nice_limit, -nice_limit );
}

/* initializes the scheduler */
void init_scheduler( void )
{
    int min, max, priority;

    init_niceness();

    min = sched_get_priority_min( SCHED_FIFO );
    max = sched_get_priority_max( SCHED_FIFO );
    if (min == -1 || max == -1)
        return;

    /* change the wineserver priority */
    if ((priority = get_priority( "STAGING_RT_PRIORITY_SERVER", min, max )) != -1)
    {
        struct sched_param param;
        memset( &param, 0, sizeof(param) );
        param.sched_priority = priority;
        if (set_scheduler( 0, SCHED_FIFO | SCHED_RESET_ON_FORK, &param ) == -1 &&
            set_scheduler( 0, SCHED_FIFO, &param ) == -1)
        {
            fprintf( stderr, "wineserver: failed to change priority to SCHED_FIFO/%d\n",
                     param.sched_priority );
            /* do not bother to check the rest */
            return;
        }

        if (debug_level) fprintf( stderr, "wineserver: changed priority to SCHED_FIFO/%d\n",
                                  param.sched_priority );
    }

    /* determine base priority which will be used for all threads */
    if ((priority = get_priority( "STAGING_RT_PRIORITY_BASE", min, max - 4 )) != -1)
    {
        thread_base_priority = priority;

        if (debug_level) fprintf( stderr, "wineserver: initialized thread base priority to %d\n",
                                  thread_base_priority );
    }
}

/* returns the Windows priority of a thread, between 1 and 15 */
static int get_windows_priority( const struct thread *thread )
{
    int priority;

    if (thread->priority >= THREAD_PRIORITY_TIME_CRITICAL) return 15;
    if (thread->priority <= THREAD_PRIORITY_IDLE) return 1;

    switch (thread->process->priority)
    {
    case PROCESS_PRIOCLASS_IDLE:         priority = 4; break;
    case PROCESS_PRIOCLASS_BELOW_NORMAL: priority = 6; break;
    case PROCESS_PRIOCLASS_ABOVE_NORMAL: priority = 10; break;
    case PROCESS_PRIOCLASS_HIGH:         priority = 13; break;
    case PROCESS_PRIOCLASS_REALTIME:     return 15;
    default:                             priority = 8; break;
    }
    return max( 1, min( priority + thread->priority, 15 ));
}

/* Request a short slice for time critical threads. Since Linux 6.12 this makes them run earlier
 * after a wakeup without increasing their share of the CPU, so it doesn't need any privileges.
 * Older kernels ignore it. */
static void set_thread_slice( struct thread *thread )
{
#if defined(__NR_sched_getattr) && defined(__NR_sched_setattr)
    struct
    {
        unsigned int       size;
        unsigned int       policy;
        unsigned long long flags;
        int                nice;
        unsigned int       priority;
        unsigned long long runtime;
        unsigned long long deadline;
        unsigned long long period;
    } attr;
    int short_slice = (thread->priority >= THREAD_PRIORITY_TIME_CRITICAL);

    if (short_slice == thread->short_slice) return;
    if (syscall( __NR_sched_getattr, thread->unix_tid, &attr, sizeof(attr), 0 ) == -1) return;
    if (attr.policy != SCHED_OTHER && attr.policy != SCHED_BATCH) return;
    attr.size    = sizeof(attr);
    attr.flags   = 1; /* SCHED_FLAG_RESET_ON_FORK */
    attr.runtime = short_slice ? SHORT_SLICE_NS : 0;
    if (syscall( __NR_sched_setattr, thread->unix_tid, &attr, 0 ) == -1) return;
    thread->short_slice = short_slice;
#endif
}

/* sets the scheduler priority of a windows thread */
void set_scheduler_priority( struct thread *thread )
{
    struct sched_param param;
    int policy;

    /* if the thread hasn't started yet, this is called again once the tid is known */
    if (thread->state != RUNNING || thread->unix_tid == -1) return;

    if (thread_base_priority == -1)
    {
        /* map the priority from [1,15] to [-nice_limit, nice_limit], this is 0 for normal threads */
        if (nice_limit) setpriority( PRIO_PROCESS, thread->unix_tid,
                                     -nice_limit + (get_windows_priority( thread ) - 1) * 2 * nice_limit / 14 );
        set_thread_slice( thread );
        return;
    }

    memset( &param, 0, sizeof(param) );
    if (thread->priority >= THREAD_PRIORITY_TIME_CRITICAL)
    {
        policy = SCHED_FIFO;
        param.sched_priority = thread_base_priority + 4;
    }
    else if (thread->priority >= THREAD_PRIORITY_HIGHEST)
    {
        policy = SCHED_FIFO;
        param.sched_priority = thread_base_priority + 2;
    }
    else if (thread->priority >= THREAD_PRIORITY_ABOVE_NORMAL)
    {
        policy = SCHED_FIFO;
        param.sched_priority = thread_base_priority;
    }
    else if (thread->priority >= THREAD_PRIORITY_NORMAL)
    {
        policy = SCHED_OTHER;
    }
    else if (thread->priority >= THREAD_PRIORITY_LOWEST)
    {
        policy = SCHED_BATCH;
    }
    else
    {
        policy = SCHED_IDLE;
    }

    if (set_scheduler(thread->unix_tid, policy | SCHED_RESET_ON_FORK, &param) == -1 &&
        set_scheduler(thread->unix_tid, policy, &param) == -1)
    {
        static int once;
        if (debug_level || !once++)
            fprintf( stderr, "%04x: failed to change priority to %d/%d\n",
                     thread->id, policy, param.sched_priority );
        return;
    }

    if (debug_level) fprintf( stderr, "%04x: changed priority to %d/%d\n",
                              thread->id, policy, param.sched_priority );
}

#else

void init_scheduler( void )
{
}

void set_scheduler_priority( struct thread *thread )
{
}

#endif
