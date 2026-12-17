/* X11DRV Vulkan implementation
 *
 * Copyright 2017 Roderick Colenbrander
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

/* NOTE: If making changes here, consider whether they should be reflected in
 * the other drivers. */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stdio.h>
#include <dlfcn.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"

#include "wine/debug.h"
#include "x11drv.h"
#include "xcomposite.h"

#define WINE_VULKAN_NO_X11_TYPES
#include "wine/vulkan.h"
#include "wine/vulkan_driver.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

#ifdef SONAME_LIBVULKAN

static VkResult (*pvkCreateXlibSurfaceKHR)(VkInstance, const VkXlibSurfaceCreateInfoKHR *, const VkAllocationCallbacks *, VkSurfaceKHR *);
static VkBool32 (*pvkGetPhysicalDeviceXlibPresentationSupportKHR)(VkPhysicalDevice, uint32_t, Display *, VisualID);

static const struct vulkan_driver_funcs x11drv_vulkan_driver_funcs;

struct x11drv_vulkan_surface
{
    Window window;
    RECT rect;

    BOOL offscreen;
    BOOL image_presented;
    HDC hdc_src;
    HDC hdc_dst;

    struct other_process_client other_process;
};

static void vulkan_surface_destroy( HWND hwnd, struct x11drv_vulkan_surface *surface )
{
    if (surface->other_process.window) destroy_other_process_client( hwnd, &surface->other_process );
    else destroy_client_window( hwnd, surface->window );
    if (surface->hdc_dst) NtGdiDeleteObjectApp( surface->hdc_dst );
    if (surface->hdc_src) NtGdiDeleteObjectApp( surface->hdc_src );
    free( surface );
}

static BOOL is_update_layered_window( HWND hwnd )
{
    return (NtUserGetWindowLongW( hwnd, GWL_EXSTYLE ) & WS_EX_LAYERED) &&
           !NtUserGetLayeredWindowAttributes( hwnd, NULL, NULL, NULL );
}

static BOOL clips_client_area( HWND hwnd )
{
    return NtUserGetAncestor( hwnd, GA_PARENT ) == NtUserGetDesktopWindow() && !is_update_layered_window( hwnd );
}

static BOOL has_client_images( HWND hwnd )
{
    struct x11drv_win_data *data;
    BOOL ret = FALSE;

    if ((data = get_win_data( hwnd )))
    {
        ret = data->client_images;
        release_win_data( data );
    }
    return ret;
}

static BOOL use_vulkan_readback( HWND hwnd, struct x11drv_vulkan_surface *surface, BOOL create )
{
    if (surface->other_process.window || !surface->offscreen || !vulkan_readback) return FALSE;
    if (vulkan_readback == 1) return TRUE;
    if (!clips_client_area( hwnd )) return FALSE;
    if (NtUserGetDpiForWindow( hwnd ) != NtUserGetWinMonitorDpi( hwnd, MDT_RAW_DPI )) return FALSE;
    return create || has_client_images( hwnd );
}

static BOOL vulkan_needs_offscreen_rendering( HWND hwnd )
{
    if (vulkan_readback && !is_update_layered_window( hwnd ))
    {
        if (vulkan_readback == 1) return TRUE;
        if (has_client_images( hwnd )) return TRUE;
    }
    return needs_offscreen_rendering( hwnd, FALSE );
}

static Window create_vulkan_client_window( HWND hwnd )
{
    if (vulkan_needs_offscreen_rendering( hwnd ) || is_update_layered_window( hwnd ))
        return create_detached_client_window( hwnd, &default_visual, default_colormap );
    return create_client_window( hwnd, &default_visual, default_colormap );
}

static VkResult X11DRV_vulkan_surface_create( HWND hwnd, const struct vulkan_instance *instance, VkSurfaceKHR *handle, void **private )
{
    VkXlibSurfaceCreateInfoKHR info =
    {
        .sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR,
        .dpy = gdi_display,
    };
    struct x11drv_vulkan_surface *surface;

    TRACE( "%p %p %p %p\n", hwnd, instance, handle, private );

    if (!(surface = calloc(1, sizeof(*surface))))
    {
        ERR("Failed to allocate vulkan surface for hwnd=%p\n", hwnd);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (create_other_process_client( hwnd, &default_visual, default_colormap, &surface->other_process ))
        surface->window = surface->other_process.window;
    else if (!(surface->window = create_vulkan_client_window( hwnd )))
    {
        ERR("Failed to allocate client window for hwnd=%p\n", hwnd);
        free( surface );
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    NtUserGetClientRect( hwnd, &surface->rect, NtUserGetDpiForWindow( hwnd ) );

    info.window = surface->window;
    if (pvkCreateXlibSurfaceKHR( instance->host.instance, &info, NULL /* allocator */, handle ))
    {
        ERR("Failed to create Xlib surface\n");
        vulkan_surface_destroy( hwnd, surface );
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    *private = (void *)surface;

    TRACE("Created surface 0x%s, private %p\n", wine_dbgstr_longlong(*handle), *private);
    return VK_SUCCESS;
}

static void X11DRV_vulkan_surface_destroy( HWND hwnd, void *private )
{
    struct x11drv_vulkan_surface *surface = private;

    TRACE( "%p %p\n", hwnd, private );

    vulkan_surface_destroy( hwnd, surface );
}

static void X11DRV_vulkan_surface_detach( HWND hwnd, void *private )
{
    struct x11drv_vulkan_surface *surface = private;
    Window client_window = surface->window;
    struct x11drv_win_data *data;

    TRACE( "%p %p\n", hwnd, private );

    if (surface->other_process.window)
    {
        update_other_process_client( NULL, &surface->other_process );
        return;
    }

    if ((data = get_win_data( hwnd )))
    {
        detach_client_window( data, client_window );
        release_win_data( data );
    }
}

static void vulkan_surface_update_size( HWND hwnd, struct x11drv_vulkan_surface *surface )
{
    XWindowChanges changes;
    RECT rect;

    if (!NtUserGetClientRect( hwnd, &rect, NtUserGetDpiForWindow( hwnd ) )) return;
    if (EqualRect( &surface->rect, &rect )) return;

    changes.width  = min( max( 1, rect.right ), 65535 );
    changes.height = min( max( 1, rect.bottom ), 65535 );
    XConfigureWindow( gdi_display, surface->window, CWWidth | CWHeight, &changes );
    surface->rect = rect;
}

static void vulkan_surface_update_offscreen( HWND hwnd, struct x11drv_vulkan_surface *surface, BOOL offscreen )
{
    struct x11drv_win_data *data;

    if (offscreen == surface->offscreen)
    {
        if (!offscreen && (data = get_win_data( hwnd )))
        {
            attach_client_window( data, surface->window );
            release_win_data( data );
        }
        return;
    }
    surface->offscreen = offscreen;

    if (!surface->offscreen)
    {
#ifdef SONAME_LIBXCOMPOSITE
        if (usexcomposite) pXCompositeUnredirectWindow( gdi_display, surface->window, CompositeRedirectManual );
#endif
        if (surface->hdc_dst)
        {
            NtGdiDeleteObjectApp( surface->hdc_dst );
            surface->hdc_dst = NULL;
        }
        if (surface->hdc_src)
        {
            NtGdiDeleteObjectApp( surface->hdc_src );
            surface->hdc_src = NULL;
        }
    }
    else
    {
        static const WCHAR displayW[] = {'D','I','S','P','L','A','Y'};
        UNICODE_STRING device_str = RTL_CONSTANT_STRING(displayW);
        surface->hdc_dst = NtGdiOpenDCW( &device_str, NULL, NULL, 0, TRUE, NULL, NULL, NULL );
        surface->hdc_src = NtGdiOpenDCW( &device_str, NULL, NULL, 0, TRUE, NULL, NULL, NULL );
        set_dc_drawable( surface->hdc_src, surface->window, &surface->rect, IncludeInferiors );
        if (clips_client_area( hwnd )) NtUserPostMessage( hwnd, WM_X11DRV_CLIP_CLIENT_SURFACE, 0, 0 );
    }

    if ((data = get_win_data( hwnd )))
    {
        if (surface->offscreen) detach_client_window( data, surface->window );
        else attach_client_window( data, surface->window );
        release_win_data( data );
    }

#ifdef SONAME_LIBXCOMPOSITE
    if (surface->offscreen && usexcomposite)
        pXCompositeRedirectWindow( gdi_display, surface->window, CompositeRedirectManual );
#endif
    XFlush( gdi_display );
}

static void X11DRV_vulkan_surface_update( HWND hwnd, void *private )
{
    struct x11drv_vulkan_surface *surface = private;

    TRACE( "%p %p\n", hwnd, private );

    if (surface->other_process.window)
    {
        update_other_process_client( hwnd, &surface->other_process );
        return;
    }

    vulkan_surface_update_size( hwnd, surface );
    vulkan_surface_update_offscreen( hwnd, surface, vulkan_needs_offscreen_rendering( hwnd ) );
}

static BOOL X11DRV_vulkan_surface_readback( HWND hwnd, void *private, BOOL create )
{
    struct x11drv_vulkan_surface *surface = private;

    return use_vulkan_readback( hwnd, surface, create );
}

static BOOL X11DRV_vulkan_surface_wait_present( HWND hwnd, void *private )
{
    struct x11drv_vulkan_surface *surface = private;

    return !surface->other_process.window && surface->offscreen;
}

static void vulkan_surface_copy( HWND hwnd, struct x11drv_vulkan_surface *surface, UINT width, UINT height,
                                 const void *bits )
{
    struct x11drv_win_data *data;
    RECT rect_dst, rect;
    Drawable window;
    HWND toplevel;
    HRGN region;
    HDC hdc;

    if (!(hdc = NtUserGetDCEx( hwnd, 0, DCX_CACHE | DCX_USESTYLE ))) return;
    toplevel = NtUserGetAncestor( hwnd, GA_ROOT );
    window = X11DRV_get_whole_window( toplevel );
    region = get_dc_monitor_region( hwnd, hdc );

    NtUserGetClientRect( hwnd, &rect_dst, NtUserGetWinMonitorDpi( hwnd, MDT_RAW_DPI ) );
    NtUserMapWindowPoints( hwnd, toplevel, (POINT *)&rect_dst, 2, NtUserGetWinMonitorDpi( hwnd, MDT_RAW_DPI ) );

    if ((data = get_win_data( toplevel )))
    {
        OffsetRect( &rect_dst, data->rects.client.left - data->rects.visible.left,
                    data->rects.client.top - data->rects.visible.top );
        release_win_data( data );
    }

    if (get_dc_drawable( surface->hdc_dst, &rect ) != window || !EqualRect( &rect, &rect_dst ))
        set_dc_drawable( surface->hdc_dst, window, &rect_dst, IncludeInferiors );
    if (region) NtGdiExtSelectClipRgn( surface->hdc_dst, region, RGN_COPY );

    if (bits)
    {
        BITMAPINFO info = {.bmiHeader = {.biSize = sizeof(BITMAPINFOHEADER), .biWidth = width, .biHeight = -(int)height,
                                         .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB}};
        NtGdiStretchDIBitsInternal( surface->hdc_dst, 0, 0, rect_dst.right - rect_dst.left, rect_dst.bottom - rect_dst.top,
                                    0, 0, width, height, bits, &info, DIB_RGB_COLORS, SRCCOPY, sizeof(info),
                                    width * height * 4, 0 );
    }
    else
        NtGdiStretchBlt( surface->hdc_dst, 0, 0, rect_dst.right - rect_dst.left, rect_dst.bottom - rect_dst.top,
                         surface->hdc_src, 0, 0, surface->rect.right, surface->rect.bottom, SRCCOPY, 0 );
    XFlush( gdi_display );

    if (region) NtGdiDeleteObjectApp( region );
    if (hdc) NtUserReleaseDC( hwnd, hdc );
}

static void X11DRV_vulkan_surface_presented_image( HWND hwnd, void *private, UINT width, UINT height, const void *bits )
{
    struct x11drv_vulkan_surface *surface = private;

    TRACE( "%p %p %ux%u\n", hwnd, private, width, height );

    if (!surface->offscreen) return;
    vulkan_surface_copy( hwnd, surface, width, height, bits );
    surface->image_presented = TRUE;
}

static void X11DRV_vulkan_surface_presented( HWND hwnd, void *private, VkResult result )
{
    struct x11drv_vulkan_surface *surface = private;
    BOOL offscreen;

    if (surface->other_process.window)
    {
        update_other_process_client( hwnd, &surface->other_process );
        return;
    }

    vulkan_surface_update_size( hwnd, surface );
    offscreen = vulkan_needs_offscreen_rendering( hwnd );
    if (surface->offscreen && !surface->image_presented) vulkan_surface_copy( hwnd, surface, 0, 0, NULL );
    surface->image_presented = FALSE;
    vulkan_surface_update_offscreen( hwnd, surface, offscreen );
}

static VkBool32 X11DRV_vkGetPhysicalDeviceWin32PresentationSupportKHR(VkPhysicalDevice phys_dev,
        uint32_t index)
{
    TRACE("%p %u\n", phys_dev, index);

    return pvkGetPhysicalDeviceXlibPresentationSupportKHR(phys_dev, index, gdi_display,
            default_visual.visual->visualid);
}

static const char *X11DRV_get_host_surface_extension(void)
{
    return "VK_KHR_xlib_surface";
}

static const struct vulkan_driver_funcs x11drv_vulkan_driver_funcs =
{
    .p_vulkan_surface_create = X11DRV_vulkan_surface_create,
    .p_vulkan_surface_destroy = X11DRV_vulkan_surface_destroy,
    .p_vulkan_surface_detach = X11DRV_vulkan_surface_detach,
    .p_vulkan_surface_update = X11DRV_vulkan_surface_update,
    .p_vulkan_surface_readback = X11DRV_vulkan_surface_readback,
    .p_vulkan_surface_wait_present = X11DRV_vulkan_surface_wait_present,
    .p_vulkan_surface_presented_image = X11DRV_vulkan_surface_presented_image,
    .p_vulkan_surface_presented = X11DRV_vulkan_surface_presented,

    .p_vkGetPhysicalDeviceWin32PresentationSupportKHR = X11DRV_vkGetPhysicalDeviceWin32PresentationSupportKHR,
    .p_get_host_surface_extension = X11DRV_get_host_surface_extension,
};

UINT X11DRV_VulkanInit( UINT version, void *vulkan_handle, const struct vulkan_driver_funcs **driver_funcs )
{
    if (version != WINE_VULKAN_DRIVER_VERSION)
    {
        ERR( "version mismatch, win32u wants %u but driver has %u\n", version, WINE_VULKAN_DRIVER_VERSION );
        return STATUS_INVALID_PARAMETER;
    }

#define LOAD_FUNCPTR( f ) if (!(p##f = dlsym( vulkan_handle, #f ))) return STATUS_PROCEDURE_NOT_FOUND;
    LOAD_FUNCPTR( vkCreateXlibSurfaceKHR );
    LOAD_FUNCPTR( vkGetPhysicalDeviceXlibPresentationSupportKHR );
#undef LOAD_FUNCPTR

    *driver_funcs = &x11drv_vulkan_driver_funcs;
    return STATUS_SUCCESS;
}

#else /* No vulkan */

UINT X11DRV_VulkanInit( UINT version, void *vulkan_handle, const struct vulkan_driver_funcs **driver_funcs )
{
    ERR( "Wine was built without Vulkan support.\n" );
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* SONAME_LIBVULKAN */
