#ifndef __WINE_D3D12_PRIVATE_H
#define __WINE_D3D12_PRIVATE_H

#include <stdarg.h>

#define COBJMACROS
#define VKD3D_NO_VULKAN_H
#define VKD3D_NO_WIN32_TYPES

#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "dxgi1_6.h"
#include "d3d12.h"
#include "wine/debug.h"
#include "wine/vulkan.h"

#include <vkd3d.h>

PFN_vkGetInstanceProcAddr load_vulkan(void);
HRESULT d3d12_command_queue_query_interface(ID3D12CommandQueue *queue, REFIID iid, void **object);

#endif /* __WINE_D3D12_PRIVATE_H */
