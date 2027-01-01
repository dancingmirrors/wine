/* Avrt dll implementation
 *
 * Copyright (C) 2009 Maarten Lankhorst
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "winnls.h"
#include "wine/debug.h"
#include "wine/list.h"
#include "avrt.h"

WINE_DEFAULT_DEBUG_CHANNEL(avrt);

static inline WCHAR *strdupAW(const char *src)
{
    int len;
    WCHAR *dst;
    if (!src) return NULL;
    len = MultiByteToWideChar(CP_ACP, 0, src, -1, NULL, 0);
    if ((dst = malloc(len * sizeof(*dst)))) MultiByteToWideChar(CP_ACP, 0, src, -1, dst, len);
    return dst;
}

/* The multimedia class scheduler itself isn't implemented, but we can give the threads of a task
 * the priority that is closest to what they would get on Windows. */
struct task
{
    struct list entry;
    DWORD tid;              /* thread that joined the task */
    int thread_priority;    /* priority of the thread before it joined the task */
    int task_priority;      /* priority of the thread according to its task */
};

static struct list tasks = LIST_INIT(tasks);

static CRITICAL_SECTION tasks_cs;
static CRITICAL_SECTION_DEBUG tasks_cs_debug =
{
    0, 0, &tasks_cs,
    { &tasks_cs_debug.ProcessLocksList, &tasks_cs_debug.ProcessLocksList },
    0, 0, { (DWORD_PTR)(__FILE__ ": tasks_cs") }
};
static CRITICAL_SECTION tasks_cs = { &tasks_cs_debug, -1, 0, 0, 0, 0 };

/* must be called with tasks_cs held */
static struct task *find_task(HANDLE handle)
{
    struct task *task;

    LIST_FOR_EACH_ENTRY(task, &tasks, struct task, entry)
        if (task == handle) return task;

    SetLastError(ERROR_INVALID_HANDLE);
    return NULL;
}

static int get_task_priority(const WCHAR *name)
{
    /* These aren't waiting for a device most of the time, so they shouldn't preempt the ones that are. */
    if (!wcsicmp(name, L"Games") || !wcsicmp(name, L"Distribution")) return THREAD_PRIORITY_HIGHEST;
    return THREAD_PRIORITY_TIME_CRITICAL;
}

static BOOL set_thread_priority(DWORD tid, int priority)
{
    HANDLE thread;
    BOOL ret;

    if (!(thread = OpenThread(THREAD_SET_INFORMATION, FALSE, tid))) return FALSE;
    ret = SetThreadPriority(thread, priority);
    CloseHandle(thread);
    return ret;
}

static HANDLE join_task(const WCHAR *name, DWORD *index)
{
    static LONG next_index;
    struct task *task;

    if (!(task = malloc(sizeof(*task))))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    task->tid = GetCurrentThreadId();
    task->thread_priority = GetThreadPriority(GetCurrentThread());
    task->task_priority = get_task_priority(name);
    if (!SetThreadPriority(GetCurrentThread(), task->task_priority))
        WARN("Failed to set thread priority, error %lu.\n", GetLastError());

    if (!*index) *index = InterlockedIncrement(&next_index);

    EnterCriticalSection(&tasks_cs);
    list_add_tail(&tasks, &task->entry);
    LeaveCriticalSection(&tasks_cs);

    return task;
}

HANDLE WINAPI AvSetMmThreadCharacteristicsA(const char *name, DWORD *index)
{
    WCHAR *nameW = NULL;
    HANDLE ret;

    if (name && !(nameW = strdupAW(name)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    ret = AvSetMmThreadCharacteristicsW(nameW, index);

    free(nameW);
    return ret;
}

HANDLE WINAPI AvSetMmThreadCharacteristicsW(const WCHAR *name, DWORD *index)
{
    TRACE("(%s,%p)\n", debugstr_w(name), index);

    if (!name)
    {
        SetLastError(ERROR_INVALID_TASK_NAME);
        return NULL;
    }

    if (!index)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }

    return join_task(name, index);
}

BOOL WINAPI AvQuerySystemResponsiveness(HANDLE AvrtHandle, ULONG *value)
{
    FIXME("(%p, %p): stub\n", AvrtHandle, value);
    return FALSE;
}

BOOL WINAPI AvRevertMmThreadCharacteristics(HANDLE AvrtHandle)
{
    struct task *task;

    TRACE("(%p)\n", AvrtHandle);

    EnterCriticalSection(&tasks_cs);
    if ((task = find_task(AvrtHandle))) list_remove(&task->entry);
    LeaveCriticalSection(&tasks_cs);
    if (!task) return FALSE;

    set_thread_priority(task->tid, task->thread_priority);
    free(task);
    return TRUE;
}

BOOL WINAPI AvSetMmThreadPriority(HANDLE AvrtHandle, AVRT_PRIORITY prio)
{
    struct task *task;
    BOOL ret = FALSE;

    TRACE("(%p)->(%d)\n", AvrtHandle, prio);

    EnterCriticalSection(&tasks_cs);
    if ((task = find_task(AvrtHandle)))
    {
        /* a lower priority than normal within the task is still above the threads without a task */
        if (prio < AVRT_PRIORITY_NORMAL) ret = set_thread_priority(task->tid, THREAD_PRIORITY_ABOVE_NORMAL);
        else ret = set_thread_priority(task->tid, task->task_priority);
    }
    LeaveCriticalSection(&tasks_cs);
    return ret;
}

HANDLE WINAPI AvSetMmMaxThreadCharacteristicsA(const char *task1, const char *task2, DWORD *index)
{
    WCHAR *task1W = NULL, *task2W = NULL;
    HANDLE ret;

    if (task1 && !(task1W = strdupAW(task1)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    if (task2 && !(task2W = strdupAW(task2)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    ret = AvSetMmMaxThreadCharacteristicsW(task1W, task2W, index);

    free(task2W);
    free(task1W);
    return ret;
}

HANDLE WINAPI AvSetMmMaxThreadCharacteristicsW(const WCHAR *task1, const WCHAR *task2, DWORD *index)
{
    TRACE("(%s,%s,%p)\n", debugstr_w(task1), debugstr_w(task2), index);

    if (!task1 || task2)
    {
        SetLastError(ERROR_INVALID_TASK_NAME);
        return NULL;
    }

    if (!index)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }

    return join_task(task1, index);
}
