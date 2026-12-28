#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>

#include "d3d12_private.h"

#include "initguid.h"
#include "dxvk_dxgi.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d12);

#define INVALID_VK_IMAGE_INDEX (~(uint32_t)0)

/* The frame latency fence is biased, so that waiting for a frame that precedes
 * the first one doesn't underflow. */
#define FRAME_LATENCY_BIAS DXGI_MAX_SWAP_CHAIN_BUFFERS

#define VK_INSTANCE_FUNCS \
    X(vkDestroySurfaceKHR) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)

#define VK_DEVICE_FUNCS \
    X(vkAcquireNextImageKHR) \
    X(vkAllocateCommandBuffers) \
    X(vkAllocateMemory) \
    X(vkBeginCommandBuffer) \
    X(vkBindImageMemory) \
    X(vkCmdBlitImage) \
    X(vkCmdPipelineBarrier) \
    X(vkCreateCommandPool) \
    X(vkCreateFence) \
    X(vkCreateImage) \
    X(vkCreateSemaphore) \
    X(vkCreateSwapchainKHR) \
    X(vkDestroyCommandPool) \
    X(vkDestroyFence) \
    X(vkDestroyImage) \
    X(vkDestroySemaphore) \
    X(vkDestroySwapchainKHR) \
    X(vkEndCommandBuffer) \
    X(vkFreeMemory) \
    X(vkGetImageMemoryRequirements) \
    X(vkGetSwapchainImagesKHR) \
    X(vkQueuePresentKHR) \
    X(vkQueueSubmit) \
    X(vkQueueWaitIdle) \
    X(vkResetCommandBuffer) \
    X(vkResetFences) \
    X(vkWaitForFences)

struct swapchain_vk_funcs
{
#define X(name) PFN_##name p_##name;
    VK_INSTANCE_FUNCS
    VK_DEVICE_FUNCS
#undef X
};

struct present_op
{
    VkImage vk_image;
    RECT region;
    unsigned int sync_interval;
};

struct dxvk_swapchain
{
    IDXGIVkSwapChain IDXGIVkSwapChain_iface;
    LONG refcount;

    ID3D12CommandQueue *command_queue;
    ID3D12Device *device;

    struct swapchain_vk_funcs vk_funcs;
    VkInstance vk_instance;
    VkPhysicalDevice vk_physical_device;
    VkDevice vk_device;
    VkSurfaceKHR vk_surface;

    /* Everything visible to the client. This only changes in
     * ChangeProperties(), while the worker thread is idle. */
    DXGI_SWAP_CHAIN_DESC1 desc;
    VkDeviceMemory vk_memory;
    VkImage vk_images[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    ID3D12Resource *buffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    unsigned int current_buffer_index;
    RECT region;
    bool has_region;
    unsigned int frame_latency;
    HANDLE frame_latency_event;
    ID3D12Fence *frame_latency_fence;
    ID3D12Fence *present_fence;

    /* Client images are copied to the Vulkan swapchain on a separate thread,
     * because it has to wait for the frame to leave the vkd3d queue. This is
     * a ring buffer; frame_number is the next frame to queue, and
     * worker_frame_number is the next one to be handled by the worker. */
    HANDLE worker_thread;
    CRITICAL_SECTION worker_cs;
    CONDITION_VARIABLE worker_cv;
    bool worker_running;
    struct present_op ops[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    UINT64 frame_number;
    UINT64 worker_frame_number;

    /* The Vulkan swapchain, only accessed by the worker thread, or while the
     * worker thread is idle. */
    VkSwapchainKHR vk_swapchain;
    bool vsync;
    unsigned int vk_width, vk_height;
    unsigned int vk_image_count;
    uint32_t vk_image_index;
    VkImage vk_swapchain_images[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    VkCommandPool vk_cmd_pool;
    VkCommandBuffer vk_cmd_buffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    VkSemaphore vk_semaphores[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    VkFence vk_acquire_fence;
    bool recreate;
    bool recreated_suboptimal;
};

static HRESULT hresult_from_vk_result(VkResult vr)
{
    switch (vr)
    {
        case VK_SUCCESS:
            return S_OK;
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        case VK_ERROR_OUT_OF_HOST_MEMORY:
            return E_OUTOFMEMORY;
        case VK_ERROR_DEVICE_LOST:
            return DXGI_ERROR_DEVICE_REMOVED;
        default:
            FIXME("Unhandled VkResult %d.\n", vr);
            return E_FAIL;
    }
}

static bool init_vk_funcs(struct swapchain_vk_funcs *vk_funcs,
        PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr, VkInstance vk_instance, VkDevice vk_device)
{
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr;

    if (!(vkGetDeviceProcAddr = (void *)vkGetInstanceProcAddr(vk_instance, "vkGetDeviceProcAddr")))
        return false;

#define X(name) \
    if (!(vk_funcs->p_##name = (void *)vkGetInstanceProcAddr(vk_instance, #name))) \
    { \
        ERR("Failed to get instance proc " #name ".\n"); \
        return false; \
    }
    VK_INSTANCE_FUNCS
#undef X
#define X(name) \
    if (!(vk_funcs->p_##name = (void *)vkGetDeviceProcAddr(vk_device, #name))) \
    { \
        ERR("Failed to get device proc " #name ".\n"); \
        return false; \
    }
    VK_DEVICE_FUNCS
#undef X

    return true;
}

static HRESULT select_memory_type(struct dxvk_swapchain *swapchain, uint32_t type_mask, uint32_t *type_index)
{
    VkPhysicalDeviceMemoryProperties properties;
    unsigned int i;

    swapchain->vk_funcs.p_vkGetPhysicalDeviceMemoryProperties(swapchain->vk_physical_device, &properties);
    for (i = 0; i < properties.memoryTypeCount; ++i)
    {
        if ((type_mask & (1u << i))
                && (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        {
            *type_index = i;
            return S_OK;
        }
    }

    FIXME("Failed to find memory type (allowed types %#x).\n", type_mask);
    return E_FAIL;
}

/* Client images. */

static void dxvk_swapchain_destroy_buffers(struct dxvk_swapchain *swapchain)
{
    const struct swapchain_vk_funcs *vk_funcs = &swapchain->vk_funcs;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(swapchain->buffers); ++i)
    {
        if (swapchain->buffers[i])
            vkd3d_resource_decref(swapchain->buffers[i]);
        swapchain->buffers[i] = NULL;

        if (swapchain->vk_images[i])
            vk_funcs->p_vkDestroyImage(swapchain->vk_device, swapchain->vk_images[i], NULL);
        swapchain->vk_images[i] = VK_NULL_HANDLE;
    }

    if (swapchain->vk_memory)
        vk_funcs->p_vkFreeMemory(swapchain->vk_device, swapchain->vk_memory, NULL);
    swapchain->vk_memory = VK_NULL_HANDLE;
}

static HRESULT dxvk_swapchain_create_buffers(struct dxvk_swapchain *swapchain)
{
    const struct swapchain_vk_funcs *vk_funcs = &swapchain->vk_funcs;
    struct vkd3d_image_resource_create_info resource_info = {0};
    VkDeviceSize offsets[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    VkMemoryAllocateInfo allocate_info = {0};
    VkDevice vk_device = swapchain->vk_device;
    VkMemoryRequirements requirements;
    VkImageCreateInfo image_info = {0};
    uint32_t memory_type_mask = ~0u;
    unsigned int i;
    VkResult vr;
    HRESULT hr;

    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = vkd3d_get_vk_format(swapchain->desc.Format);
    image_info.extent.width = swapchain->desc.Width;
    image_info.extent.height = swapchain->desc.Height;
    image_info.extent.depth = 1;
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
            | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    for (i = 0; i < swapchain->desc.BufferCount; ++i)
    {
        if ((vr = vk_funcs->p_vkCreateImage(vk_device, &image_info, NULL, &swapchain->vk_images[i])) < 0)
        {
            WARN("Failed to create image, vr %d.\n", vr);
            swapchain->vk_images[i] = VK_NULL_HANDLE;
            hr = hresult_from_vk_result(vr);
            goto fail;
        }

        vk_funcs->p_vkGetImageMemoryRequirements(vk_device, swapchain->vk_images[i], &requirements);
        offsets[i] = (allocate_info.allocationSize + requirements.alignment - 1) & ~(requirements.alignment - 1);
        allocate_info.allocationSize = offsets[i] + requirements.size;
        memory_type_mask &= requirements.memoryTypeBits;
    }

    allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    if (FAILED(hr = select_memory_type(swapchain, memory_type_mask, &allocate_info.memoryTypeIndex)))
        goto fail;

    if ((vr = vk_funcs->p_vkAllocateMemory(vk_device, &allocate_info, NULL, &swapchain->vk_memory)) < 0)
    {
        WARN("Failed to allocate device memory, vr %d.\n", vr);
        swapchain->vk_memory = VK_NULL_HANDLE;
        hr = hresult_from_vk_result(vr);
        goto fail;
    }

    resource_info.type = VKD3D_STRUCTURE_TYPE_IMAGE_RESOURCE_CREATE_INFO;
    resource_info.desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resource_info.desc.Width = swapchain->desc.Width;
    resource_info.desc.Height = swapchain->desc.Height;
    resource_info.desc.DepthOrArraySize = 1;
    resource_info.desc.MipLevels = 1;
    resource_info.desc.Format = swapchain->desc.Format;
    resource_info.desc.SampleDesc.Count = 1;
    resource_info.desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    resource_info.desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    resource_info.flags = VKD3D_RESOURCE_INITIAL_STATE_TRANSITION | VKD3D_RESOURCE_PRESENT_STATE_TRANSITION;
    resource_info.present_state = D3D12_RESOURCE_STATE_COPY_SOURCE;

    for (i = 0; i < swapchain->desc.BufferCount; ++i)
    {
        if ((vr = vk_funcs->p_vkBindImageMemory(vk_device, swapchain->vk_images[i],
                swapchain->vk_memory, offsets[i])) < 0)
        {
            WARN("Failed to bind image memory, vr %d.\n", vr);
            hr = hresult_from_vk_result(vr);
            goto fail;
        }

        resource_info.vk_image = swapchain->vk_images[i];
        if (FAILED(hr = vkd3d_create_image_resource(swapchain->device, &resource_info, &swapchain->buffers[i])))
        {
            WARN("Failed to create resource for image %u, hr %#lx.\n", i, hr);
            swapchain->buffers[i] = NULL;
            goto fail;
        }

        /* Only the references held by the client are supposed to be public,
         * ChangeProperties() relies on that. */
        vkd3d_resource_incref(swapchain->buffers[i]);
        ID3D12Resource_Release(swapchain->buffers[i]);
    }

    swapchain->current_buffer_index = 0;
    return S_OK;

fail:
    dxvk_swapchain_destroy_buffers(swapchain);
    return hr;
}

/* Vulkan swapchain. */

static void dxvk_swapchain_wait_queue_idle(struct dxvk_swapchain *swapchain)
{
    VkQueue vk_queue = vkd3d_acquire_vk_queue(swapchain->command_queue);

    swapchain->vk_funcs.p_vkQueueWaitIdle(vk_queue);
    vkd3d_release_vk_queue(swapchain->command_queue);
}

static void dxvk_swapchain_destroy_vk_swapchain(struct dxvk_swapchain *swapchain)
{
    const struct swapchain_vk_funcs *vk_funcs = &swapchain->vk_funcs;
    VkDevice vk_device = swapchain->vk_device;
    unsigned int i;

    if (!swapchain->vk_swapchain)
        return;

    dxvk_swapchain_wait_queue_idle(swapchain);

    for (i = 0; i < ARRAY_SIZE(swapchain->vk_semaphores); ++i)
    {
        if (swapchain->vk_semaphores[i])
            vk_funcs->p_vkDestroySemaphore(vk_device, swapchain->vk_semaphores[i], NULL);
        swapchain->vk_semaphores[i] = VK_NULL_HANDLE;
    }

    if (swapchain->vk_cmd_pool)
        vk_funcs->p_vkDestroyCommandPool(vk_device, swapchain->vk_cmd_pool, NULL);
    swapchain->vk_cmd_pool = VK_NULL_HANDLE;

    vk_funcs->p_vkDestroySwapchainKHR(vk_device, swapchain->vk_swapchain, NULL);
    swapchain->vk_swapchain = VK_NULL_HANDLE;
    swapchain->vk_image_index = INVALID_VK_IMAGE_INDEX;
}

static VkResult select_surface_format(struct dxvk_swapchain *swapchain, VkFormat *vk_format)
{
    VkFormat format = vkd3d_get_vk_format(swapchain->desc.Format);
    VkSurfaceFormatKHR *formats;
    VkFormat fallback;
    unsigned int i;
    uint32_t count;
    VkResult vr;

    if ((vr = swapchain->vk_funcs.p_vkGetPhysicalDeviceSurfaceFormatsKHR(swapchain->vk_physical_device,
            swapchain->vk_surface, &count, NULL)) < 0)
        return vr;
    if (!(formats = calloc(count, sizeof(*formats))))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    if ((vr = swapchain->vk_funcs.p_vkGetPhysicalDeviceSurfaceFormatsKHR(swapchain->vk_physical_device,
            swapchain->vk_surface, &count, formats)) < 0)
    {
        free(formats);
        return vr;
    }

    /* The images are blitted, so any other UNORM format works too. */
    fallback = VK_FORMAT_UNDEFINED;
    for (i = 0; i < count; ++i)
    {
        if (formats[i].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            continue;
        if (formats[i].format == format)
            break;
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM
                || (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM && !fallback))
            fallback = formats[i].format;
    }
    if (i == count)
    {
        WARN("Surface format %#x is not supported, using %#x.\n", format, fallback);
        format = fallback;
    }
    free(formats);

    if (!(*vk_format = format))
    {
        FIXME("Failed to find a surface format for DXGI format %#x.\n", swapchain->desc.Format);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    return VK_SUCCESS;
}

static VkPresentModeKHR select_present_mode(struct dxvk_swapchain *swapchain, bool vsync)
{
    VkPresentModeKHR modes[16], ret = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t count = ARRAY_SIZE(modes);
    unsigned int i;

    if (vsync)
        return ret;

    if (swapchain->vk_funcs.p_vkGetPhysicalDeviceSurfacePresentModesKHR(swapchain->vk_physical_device,
            swapchain->vk_surface, &count, modes) < 0)
        return ret;

    for (i = 0; i < count; ++i)
    {
        if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR)
            return modes[i];
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR)
            ret = modes[i];
    }

    return ret;
}

/* This may succeed without creating a swapchain if the window has no client
 * area, i.e. if it's minimised. */
static VkResult dxvk_swapchain_create_vk_swapchain(struct dxvk_swapchain *swapchain, bool vsync)
{
    const struct swapchain_vk_funcs *vk_funcs = &swapchain->vk_funcs;
    VkCommandBufferAllocateInfo allocate_info = {0};
    VkSwapchainCreateInfoKHR swapchain_info = {0};
    VkSemaphoreCreateInfo semaphore_info = {0};
    VkCommandPoolCreateInfo pool_info = {0};
    VkDevice vk_device = swapchain->vk_device;
    VkSurfaceCapabilitiesKHR caps;
    unsigned int i;
    VkFormat format;
    VkResult vr;

    dxvk_swapchain_destroy_vk_swapchain(swapchain);
    swapchain->recreate = false;

    if ((vr = vk_funcs->p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(swapchain->vk_physical_device,
            swapchain->vk_surface, &caps)) < 0)
    {
        WARN("Failed to get surface capabilities, vr %d.\n", vr);
        return vr;
    }

    swapchain_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swapchain_info.surface = swapchain->vk_surface;
    swapchain_info.minImageCount = max(swapchain->desc.BufferCount, caps.minImageCount);
    if (caps.maxImageCount)
        swapchain_info.minImageCount = min(swapchain_info.minImageCount, caps.maxImageCount);
    swapchain_info.imageExtent.width = min(max(swapchain->desc.Width,
            caps.minImageExtent.width), caps.maxImageExtent.width);
    swapchain_info.imageExtent.height = min(max(swapchain->desc.Height,
            caps.minImageExtent.height), caps.maxImageExtent.height);

    if (!swapchain_info.imageExtent.width || !swapchain_info.imageExtent.height)
    {
        TRACE("Not creating a swapchain for an empty surface.\n");
        return VK_SUCCESS;
    }

    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
    {
        FIXME("Transfers to swapchain images are not supported.\n");
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    if ((vr = select_surface_format(swapchain, &format)) < 0)
        return vr;

    swapchain_info.imageFormat = format;
    swapchain_info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    swapchain_info.imageArrayLayers = 1;
    swapchain_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    swapchain_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swapchain_info.preTransform = caps.currentTransform;
    swapchain_info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
        swapchain_info.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    swapchain_info.presentMode = select_present_mode(swapchain, vsync);
    swapchain_info.clipped = VK_TRUE;

    if ((vr = vk_funcs->p_vkCreateSwapchainKHR(vk_device, &swapchain_info, NULL, &swapchain->vk_swapchain)) < 0)
    {
        WARN("Failed to create swapchain, vr %d.\n", vr);
        swapchain->vk_swapchain = VK_NULL_HANDLE;
        return vr;
    }

    swapchain->vk_width = swapchain_info.imageExtent.width;
    swapchain->vk_height = swapchain_info.imageExtent.height;
    swapchain->vsync = vsync;

    swapchain->vk_image_count = ARRAY_SIZE(swapchain->vk_swapchain_images);
    if ((vr = vk_funcs->p_vkGetSwapchainImagesKHR(vk_device, swapchain->vk_swapchain,
            &swapchain->vk_image_count, swapchain->vk_swapchain_images)))
    {
        WARN("Failed to get swapchain images, vr %d.\n", vr);
        if (vr > 0)
            vr = VK_ERROR_TOO_MANY_OBJECTS;
        goto fail;
    }

    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = vkd3d_get_vk_queue_family_index(swapchain->command_queue);
    if ((vr = vk_funcs->p_vkCreateCommandPool(vk_device, &pool_info, NULL, &swapchain->vk_cmd_pool)) < 0)
    {
        WARN("Failed to create command pool, vr %d.\n", vr);
        swapchain->vk_cmd_pool = VK_NULL_HANDLE;
        goto fail;
    }

    allocate_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate_info.commandPool = swapchain->vk_cmd_pool;
    allocate_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate_info.commandBufferCount = swapchain->vk_image_count;
    if ((vr = vk_funcs->p_vkAllocateCommandBuffers(vk_device, &allocate_info, swapchain->vk_cmd_buffers)) < 0)
    {
        WARN("Failed to allocate command buffers, vr %d.\n", vr);
        goto fail;
    }

    semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (i = 0; i < swapchain->vk_image_count; ++i)
    {
        if ((vr = vk_funcs->p_vkCreateSemaphore(vk_device, &semaphore_info, NULL, &swapchain->vk_semaphores[i])) < 0)
        {
            WARN("Failed to create semaphore, vr %d.\n", vr);
            swapchain->vk_semaphores[i] = VK_NULL_HANDLE;
            goto fail;
        }
    }

    TRACE("Created swapchain, extent %ux%u, format %#x, present mode %#x, %u images.\n",
            swapchain->vk_width, swapchain->vk_height, format, swapchain_info.presentMode, swapchain->vk_image_count);
    return VK_SUCCESS;

fail:
    dxvk_swapchain_destroy_vk_swapchain(swapchain);
    return vr;
}

static void image_barrier(const struct swapchain_vk_funcs *vk_funcs, VkCommandBuffer cmd_buffer,
        VkPipelineStageFlags src_stage_mask, VkPipelineStageFlags dst_stage_mask,
        VkAccessFlags src_access_mask, VkAccessFlags dst_access_mask,
        VkImageLayout old_layout, VkImageLayout new_layout, VkImage image)
{
    VkImageMemoryBarrier barrier = {0};

    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = src_access_mask;
    barrier.dstAccessMask = dst_access_mask;
    barrier.oldLayout = old_layout;
    barrier.newLayout = new_layout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;

    vk_funcs->p_vkCmdPipelineBarrier(cmd_buffer, src_stage_mask, dst_stage_mask, 0, 0, NULL, 0, NULL, 1, &barrier);
}

static VkResult dxvk_swapchain_record_blit(struct dxvk_swapchain *swapchain,
        VkCommandBuffer cmd_buffer, VkImage dst_image, const struct present_op *op)
{
    const struct swapchain_vk_funcs *vk_funcs = &swapchain->vk_funcs;
    VkCommandBufferBeginInfo begin_info = {0};
    VkImageBlit blit = {{0}};
    int width, height;
    VkResult vr;

    if ((vr = vk_funcs->p_vkResetCommandBuffer(cmd_buffer, 0)) < 0)
        return vr;

    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if ((vr = vk_funcs->p_vkBeginCommandBuffer(cmd_buffer, &begin_info)) < 0)
        return vr;

    image_barrier(vk_funcs, cmd_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_image);

    width = op->region.right - op->region.left;
    height = op->region.bottom - op->region.top;

    blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.layerCount = 1;
    blit.dstSubresource = blit.srcSubresource;
    blit.srcOffsets[0].x = op->region.left;
    blit.srcOffsets[0].y = op->region.top;
    blit.srcOffsets[1].z = 1;
    blit.dstOffsets[1].x = swapchain->vk_width;
    blit.dstOffsets[1].y = swapchain->vk_height;
    blit.dstOffsets[1].z = 1;
    /* FIXME: handle DXGI_SCALING_ASPECT_RATIO_STRETCH. */
    if (swapchain->desc.Scaling == DXGI_SCALING_NONE)
    {
        width = min(width, blit.dstOffsets[1].x);
        height = min(height, blit.dstOffsets[1].y);
        blit.dstOffsets[1].x = width;
        blit.dstOffsets[1].y = height;
    }
    blit.srcOffsets[1].x = op->region.left + width;
    blit.srcOffsets[1].y = op->region.top + height;

    /* Client images are in this layout after a transition to
     * D3D12_RESOURCE_STATE_PRESENT, see dxvk_swapchain_create_buffers(). */
    vk_funcs->p_vkCmdBlitImage(cmd_buffer, op->vk_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
            width == blit.dstOffsets[1].x && height == blit.dstOffsets[1].y ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);

    image_barrier(vk_funcs, cmd_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, dst_image);

    return vk_funcs->p_vkEndCommandBuffer(cmd_buffer);
}

static VkResult dxvk_swapchain_acquire_image(struct dxvk_swapchain *swapchain)
{
    const struct swapchain_vk_funcs *vk_funcs = &swapchain->vk_funcs;
    VkResult vr;

    if (swapchain->vk_image_index != INVALID_VK_IMAGE_INDEX)
        return VK_SUCCESS;

    if ((vr = vk_funcs->p_vkAcquireNextImageKHR(swapchain->vk_device, swapchain->vk_swapchain, UINT64_MAX,
            VK_NULL_HANDLE, swapchain->vk_acquire_fence, &swapchain->vk_image_index)) < 0)
    {
        swapchain->vk_image_index = INVALID_VK_IMAGE_INDEX;
        return vr;
    }

    vk_funcs->p_vkWaitForFences(swapchain->vk_device, 1, &swapchain->vk_acquire_fence, VK_TRUE, UINT64_MAX);
    vk_funcs->p_vkResetFences(swapchain->vk_device, 1, &swapchain->vk_acquire_fence);
    return VK_SUCCESS;
}

static VkResult dxvk_swapchain_queue_present(struct dxvk_swapchain *swapchain, const struct present_op *op)
{
    const struct swapchain_vk_funcs *vk_funcs = &swapchain->vk_funcs;
    VkPresentInfoKHR present_info = {0};
    VkSubmitInfo submit_info = {0};
    VkCommandBuffer cmd_buffer;
    VkQueue vk_queue;
    VkResult vr;

    if ((vr = dxvk_swapchain_acquire_image(swapchain)) < 0)
        return vr;

    cmd_buffer = swapchain->vk_cmd_buffers[swapchain->vk_image_index];
    if ((vr = dxvk_swapchain_record_blit(swapchain, cmd_buffer,
            swapchain->vk_swapchain_images[swapchain->vk_image_index], op)) < 0)
        return vr;

    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd_buffer;
    submit_info.signalSemaphoreCount = 1;
    submit_info.pSignalSemaphores = &swapchain->vk_semaphores[swapchain->vk_image_index];

    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &swapchain->vk_semaphores[swapchain->vk_image_index];
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &swapchain->vk_swapchain;
    present_info.pImageIndices = &swapchain->vk_image_index;

    vk_queue = vkd3d_acquire_vk_queue(swapchain->command_queue);
    if ((vr = vk_funcs->p_vkQueueSubmit(vk_queue, 1, &submit_info, VK_NULL_HANDLE)) >= 0)
    {
        vr = vk_funcs->p_vkQueuePresentKHR(vk_queue, &present_info);
        swapchain->vk_image_index = INVALID_VK_IMAGE_INDEX;
    }
    vkd3d_release_vk_queue(swapchain->command_queue);

    return vr;
}

static void dxvk_swapchain_execute_present(struct dxvk_swapchain *swapchain, const struct present_op *op)
{
    bool vsync = op->sync_interval;
    unsigned int attempt;
    VkResult vr = VK_SUCCESS;

    for (attempt = 0; attempt < 2; ++attempt)
    {
        if (!swapchain->vk_swapchain || swapchain->recreate || swapchain->vsync != vsync)
        {
            if ((vr = dxvk_swapchain_create_vk_swapchain(swapchain, vsync)) < 0)
                break;
            if (!swapchain->vk_swapchain)
                return;
        }

        if ((vr = dxvk_swapchain_queue_present(swapchain, op)) != VK_ERROR_OUT_OF_DATE_KHR)
            break;
        swapchain->recreate = true;
    }

    if (vr == VK_SUBOPTIMAL_KHR)
    {
        /* Either the window was resized, or win32u wants a different kind of
         * swapchain. Recreate it once, but no more than that in case it's
         * still suboptimal afterwards. */
        if (!swapchain->recreated_suboptimal)
            swapchain->recreate = true;
        swapchain->recreated_suboptimal = true;
    }
    else if (vr == VK_SUCCESS)
    {
        swapchain->recreated_suboptimal = false;
    }
    else if (vr == VK_ERROR_OUT_OF_DATE_KHR)
    {
        WARN("The window is still changing, dropping a frame.\n");
    }
    else if (vr < 0)
    {
        ERR("Failed to present, vr %d.\n", vr);
        swapchain->recreate = true;
    }
}

static DWORD WINAPI dxvk_swapchain_worker(void *data)
{
    struct dxvk_swapchain *swapchain = data;
    struct present_op op;
    UINT64 frame_number;
    HRESULT hr;

    SetThreadDescription(GetCurrentThread(), L"wine_d3d12_present");

    EnterCriticalSection(&swapchain->worker_cs);

    while (swapchain->worker_running)
    {
        if (swapchain->worker_frame_number == swapchain->frame_number)
        {
            SleepConditionVariableCS(&swapchain->worker_cv, &swapchain->worker_cs, INFINITE);
            continue;
        }

        frame_number = swapchain->worker_frame_number;
        op = swapchain->ops[frame_number % ARRAY_SIZE(swapchain->ops)];
        LeaveCriticalSection(&swapchain->worker_cs);

        if (FAILED(hr = ID3D12Fence_SetEventOnCompletion(swapchain->present_fence, frame_number + 1, NULL)))
            ERR("Failed to wait for frame %I64u, hr %#lx.\n", frame_number, hr);
        else
            dxvk_swapchain_execute_present(swapchain, &op);

        if (swapchain->frame_latency_fence && FAILED(hr = ID3D12CommandQueue_Signal(swapchain->command_queue,
                swapchain->frame_latency_fence, frame_number + 1 + FRAME_LATENCY_BIAS)))
            ERR("Failed to signal frame latency fence, hr %#lx.\n", hr);

        EnterCriticalSection(&swapchain->worker_cs);
        ++swapchain->worker_frame_number;
        WakeAllConditionVariable(&swapchain->worker_cv);
    }

    LeaveCriticalSection(&swapchain->worker_cs);
    return 0;
}

/* Wait until at most "count" frames are left to be handled by the worker. */
static void dxvk_swapchain_wait_pending(struct dxvk_swapchain *swapchain, unsigned int count)
{
    EnterCriticalSection(&swapchain->worker_cs);
    while (swapchain->frame_number - swapchain->worker_frame_number > count)
        SleepConditionVariableCS(&swapchain->worker_cv, &swapchain->worker_cs, INFINITE);
    LeaveCriticalSection(&swapchain->worker_cs);
}

/* IDXGIVkSwapChain methods */

static inline struct dxvk_swapchain *impl_from_IDXGIVkSwapChain(IDXGIVkSwapChain *iface)
{
    return CONTAINING_RECORD(iface, struct dxvk_swapchain, IDXGIVkSwapChain_iface);
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_QueryInterface(IDXGIVkSwapChain *iface, REFIID iid, void **object)
{
    TRACE("iface %p, iid %s, object %p.\n", iface, debugstr_guid(iid), object);

    if (IsEqualGUID(iid, &IID_IDXGIVkSwapChain) || IsEqualGUID(iid, &IID_IUnknown))
    {
        IDXGIVkSwapChain_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    /* The newer versions of this interface are optional. */
    TRACE("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(iid));
    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE dxvk_swapchain_AddRef(IDXGIVkSwapChain *iface)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);
    ULONG refcount = InterlockedIncrement(&swapchain->refcount);

    TRACE("%p increasing refcount to %lu.\n", swapchain, refcount);
    return refcount;
}

static void dxvk_swapchain_destroy(struct dxvk_swapchain *swapchain)
{
    const struct swapchain_vk_funcs *vk_funcs = &swapchain->vk_funcs;

    if (swapchain->worker_thread)
    {
        EnterCriticalSection(&swapchain->worker_cs);
        swapchain->worker_running = false;
        WakeAllConditionVariable(&swapchain->worker_cv);
        LeaveCriticalSection(&swapchain->worker_cs);

        WaitForSingleObject(swapchain->worker_thread, INFINITE);
        CloseHandle(swapchain->worker_thread);
    }

    dxvk_swapchain_wait_queue_idle(swapchain);
    dxvk_swapchain_destroy_vk_swapchain(swapchain);
    dxvk_swapchain_destroy_buffers(swapchain);

    if (swapchain->vk_acquire_fence)
        vk_funcs->p_vkDestroyFence(swapchain->vk_device, swapchain->vk_acquire_fence, NULL);
    if (swapchain->vk_surface)
        vk_funcs->p_vkDestroySurfaceKHR(swapchain->vk_instance, swapchain->vk_surface, NULL);
    if (swapchain->present_fence)
        ID3D12Fence_Release(swapchain->present_fence);
    if (swapchain->frame_latency_fence)
        ID3D12Fence_Release(swapchain->frame_latency_fence);
    if (swapchain->frame_latency_event)
        CloseHandle(swapchain->frame_latency_event);

    DeleteCriticalSection(&swapchain->worker_cs);
    ID3D12CommandQueue_Release(swapchain->command_queue);
    ID3D12Device_Release(swapchain->device);
    free(swapchain);
}

static ULONG STDMETHODCALLTYPE dxvk_swapchain_Release(IDXGIVkSwapChain *iface)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);
    ULONG refcount = InterlockedDecrement(&swapchain->refcount);

    TRACE("%p decreasing refcount to %lu.\n", swapchain, refcount);

    if (!refcount)
        dxvk_swapchain_destroy(swapchain);
    return refcount;
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_GetDesc(IDXGIVkSwapChain *iface, DXGI_SWAP_CHAIN_DESC1 *desc)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);

    TRACE("iface %p, desc %p.\n", iface, desc);

    *desc = swapchain->desc;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_GetAdapter(IDXGIVkSwapChain *iface, REFIID iid, void **adapter)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);

    TRACE("iface %p, iid %s, adapter %p.\n", iface, debugstr_guid(iid), adapter);

    return IUnknown_QueryInterface(vkd3d_get_device_parent(swapchain->device), iid, adapter);
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_GetDevice(IDXGIVkSwapChain *iface, REFIID iid, void **device)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return ID3D12Device_QueryInterface(swapchain->device, iid, device);
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_GetImage(IDXGIVkSwapChain *iface,
        UINT idx, REFIID iid, void **image)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);

    TRACE("iface %p, idx %u, iid %s, image %p.\n", iface, idx, debugstr_guid(iid), image);

    if (idx >= swapchain->desc.BufferCount || !swapchain->buffers[idx])
    {
        WARN("Invalid buffer index %u.\n", idx);
        return DXGI_ERROR_INVALID_CALL;
    }

    return ID3D12Resource_QueryInterface(swapchain->buffers[idx], iid, image);
}

static UINT STDMETHODCALLTYPE dxvk_swapchain_GetImageIndex(IDXGIVkSwapChain *iface)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);

    TRACE("iface %p.\n", iface);

    return swapchain->current_buffer_index;
}

static UINT STDMETHODCALLTYPE dxvk_swapchain_GetFrameLatency(IDXGIVkSwapChain *iface)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);

    TRACE("iface %p.\n", iface);

    return swapchain->frame_latency;
}

static HANDLE STDMETHODCALLTYPE dxvk_swapchain_GetFrameLatencyEvent(IDXGIVkSwapChain *iface)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);
    HANDLE handle;

    TRACE("iface %p.\n", iface);

    /* The client is supposed to close the handle. */
    if (!swapchain->frame_latency_event || !DuplicateHandle(GetCurrentProcess(), swapchain->frame_latency_event,
            GetCurrentProcess(), &handle, SYNCHRONIZE, FALSE, 0))
        return NULL;

    return handle;
}

static HRESULT validate_desc(const DXGI_SWAP_CHAIN_DESC1 *desc)
{
    if (!desc->Width || !desc->Height || desc->BufferCount < 2 || desc->BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS)
    {
        WARN("Invalid size %ux%u or buffer count %u.\n", desc->Width, desc->Height, desc->BufferCount);
        return DXGI_ERROR_INVALID_CALL;
    }

    if (desc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL && desc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD)
    {
        WARN("Invalid swap effect %#x.\n", desc->SwapEffect);
        return DXGI_ERROR_INVALID_CALL;
    }

    if (desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality)
    {
        WARN("Invalid sample desc %u, %u.\n", desc->SampleDesc.Count, desc->SampleDesc.Quality);
        return DXGI_ERROR_INVALID_CALL;
    }

    switch (desc->Format)
    {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return S_OK;
        default:
            WARN("Invalid format %#x.\n", desc->Format);
            return DXGI_ERROR_INVALID_CALL;
    }
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_ChangeProperties(IDXGIVkSwapChain *iface,
        const DXGI_SWAP_CHAIN_DESC1 *desc, const UINT *node_masks, IUnknown *const *present_queues)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);
    unsigned int i;
    ULONG refcount;
    HRESULT hr;

    TRACE("iface %p, desc %p, node_masks %p, present_queues %p.\n", iface, desc, node_masks, present_queues);

    if (FAILED(hr = validate_desc(desc)))
        return hr;

    if (present_queues)
    {
        for (i = 0; i < desc->BufferCount; ++i)
        {
            if (present_queues[i] != (IUnknown *)swapchain->command_queue)
            {
                FIXME("Ignoring present queue %p for buffer %u.\n", present_queues[i], i);
                break;
            }
        }
    }

    for (i = 0; i < swapchain->desc.BufferCount; ++i)
    {
        if (!swapchain->buffers[i])
            continue;
        ID3D12Resource_AddRef(swapchain->buffers[i]);
        if ((refcount = ID3D12Resource_Release(swapchain->buffers[i])))
        {
            WARN("Buffer %p has %lu references left.\n", swapchain->buffers[i], refcount);
            return DXGI_ERROR_INVALID_CALL;
        }
    }

    dxvk_swapchain_wait_pending(swapchain, 0);

    if (swapchain->desc.Width == desc->Width && swapchain->desc.Height == desc->Height
            && swapchain->desc.Format == desc->Format && swapchain->desc.BufferCount == desc->BufferCount
            && swapchain->buffers[0])
    {
        swapchain->desc = *desc;
        swapchain->current_buffer_index = 0;
        return S_OK;
    }

    dxvk_swapchain_wait_queue_idle(swapchain);
    dxvk_swapchain_destroy_buffers(swapchain);
    swapchain->desc = *desc;
    swapchain->recreate = true;
    return dxvk_swapchain_create_buffers(swapchain);
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_SetPresentRegion(IDXGIVkSwapChain *iface, const RECT *region)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);

    TRACE("iface %p, region %s.\n", iface, wine_dbgstr_rect(region));

    if ((swapchain->has_region = !!region))
        swapchain->region = *region;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_SetGammaControl(IDXGIVkSwapChain *iface,
        UINT control_point_count, const DXGI_RGB *control_points)
{
    TRACE("iface %p, control_point_count %u, control_points %p.\n", iface, control_point_count, control_points);

    if (control_point_count)
        FIXME("Ignoring gamma ramp.\n");
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_SetFrameLatency(IDXGIVkSwapChain *iface, UINT max_latency)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);

    TRACE("iface %p, max_latency %u.\n", iface, max_latency);

    if (!max_latency || max_latency > DXGI_MAX_SWAP_CHAIN_BUFFERS)
        return DXGI_ERROR_INVALID_CALL;

    swapchain->frame_latency = max_latency;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_Present(IDXGIVkSwapChain *iface,
        UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS *parameters)
{
    struct dxvk_swapchain *swapchain = impl_from_IDXGIVkSwapChain(iface);
    struct present_op *op;
    UINT64 frame_number;
    HRESULT hr;

    TRACE("iface %p, sync_interval %u, flags %#x, parameters %p.\n", iface, sync_interval, flags, parameters);

    if (flags & DXGI_PRESENT_TEST)
        return S_OK;
    if (flags & ~(DXGI_PRESENT_ALLOW_TEARING | DXGI_PRESENT_RESTART | DXGI_PRESENT_DO_NOT_WAIT))
        FIXME("Unimplemented flags %#x.\n", flags);
    if (sync_interval > 1)
        FIXME("Unsupported sync interval %u.\n", sync_interval);

    if (!swapchain->buffers[0])
        return DXGI_ERROR_INVALID_CALL;

    /* The client is free to render to the next buffer when this returns, so
     * its previous contents must be on their way to the screen by then. */
    dxvk_swapchain_wait_pending(swapchain, swapchain->desc.BufferCount - 2);

    frame_number = swapchain->frame_number;
    op = &swapchain->ops[frame_number % ARRAY_SIZE(swapchain->ops)];
    op->vk_image = swapchain->vk_images[swapchain->current_buffer_index];
    op->sync_interval = sync_interval;
    if (swapchain->has_region)
        op->region = swapchain->region;
    else
        SetRect(&op->region, 0, 0, swapchain->desc.Width, swapchain->desc.Height);

    if (FAILED(hr = ID3D12CommandQueue_Signal(swapchain->command_queue, swapchain->present_fence, frame_number + 1)))
    {
        ERR("Failed to signal present fence, hr %#lx.\n", hr);
        return hr;
    }

    EnterCriticalSection(&swapchain->worker_cs);
    ++swapchain->frame_number;
    WakeAllConditionVariable(&swapchain->worker_cv);
    LeaveCriticalSection(&swapchain->worker_cs);

    swapchain->current_buffer_index = (swapchain->current_buffer_index + 1) % swapchain->desc.BufferCount;

    if (swapchain->frame_latency_event && FAILED(hr = ID3D12Fence_SetEventOnCompletion(swapchain->frame_latency_fence,
            frame_number + 1 + FRAME_LATENCY_BIAS - swapchain->frame_latency, swapchain->frame_latency_event)))
    {
        ERR("Failed to enqueue frame latency event, hr %#lx.\n", hr);
        return hr;
    }

    return S_OK;
}

static UINT STDMETHODCALLTYPE dxvk_swapchain_CheckColorSpaceSupport(IDXGIVkSwapChain *iface,
        DXGI_COLOR_SPACE_TYPE color_space)
{
    TRACE("iface %p, color_space %#x.\n", iface, color_space);

    return color_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
            ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0;
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_SetColorSpace(IDXGIVkSwapChain *iface,
        DXGI_COLOR_SPACE_TYPE color_space)
{
    TRACE("iface %p, color_space %#x.\n", iface, color_space);

    return color_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_SetHDRMetaData(IDXGIVkSwapChain *iface, const void *metadata)
{
    TRACE("iface %p, metadata %p.\n", iface, metadata);

    /* We never report support for HDR color spaces. */
    return S_OK;
}

static const struct IDXGIVkSwapChainVtbl dxvk_swapchain_vtbl =
{
    dxvk_swapchain_QueryInterface,
    dxvk_swapchain_AddRef,
    dxvk_swapchain_Release,
    dxvk_swapchain_GetDesc,
    dxvk_swapchain_GetAdapter,
    dxvk_swapchain_GetDevice,
    dxvk_swapchain_GetImage,
    dxvk_swapchain_GetImageIndex,
    dxvk_swapchain_GetFrameLatency,
    dxvk_swapchain_GetFrameLatencyEvent,
    dxvk_swapchain_ChangeProperties,
    dxvk_swapchain_SetPresentRegion,
    dxvk_swapchain_SetGammaControl,
    dxvk_swapchain_SetFrameLatency,
    dxvk_swapchain_Present,
    dxvk_swapchain_CheckColorSpaceSupport,
    dxvk_swapchain_SetColorSpace,
    dxvk_swapchain_SetHDRMetaData,
};

static HRESULT dxvk_swapchain_init(struct dxvk_swapchain *swapchain, IDXGIVkSurfaceFactory *surface_factory)
{
    VkFenceCreateInfo fence_info = {0};
    VkBool32 supported = VK_FALSE;
    VkResult vr;
    HRESULT hr;

    if ((vr = IDXGIVkSurfaceFactory_CreateSurface(surface_factory, swapchain->vk_instance,
            swapchain->vk_physical_device, (UINT64 *)&swapchain->vk_surface)) < 0)
    {
        WARN("Failed to create surface, vr %d.\n", vr);
        swapchain->vk_surface = VK_NULL_HANDLE;
        return hresult_from_vk_result(vr);
    }

    if ((vr = swapchain->vk_funcs.p_vkGetPhysicalDeviceSurfaceSupportKHR(swapchain->vk_physical_device,
            vkd3d_get_vk_queue_family_index(swapchain->command_queue), swapchain->vk_surface, &supported)) < 0
            || !supported)
    {
        FIXME("Queue family does not support presentation, vr %d.\n", vr);
        return DXGI_ERROR_UNSUPPORTED;
    }

    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if ((vr = swapchain->vk_funcs.p_vkCreateFence(swapchain->vk_device, &fence_info,
            NULL, &swapchain->vk_acquire_fence)) < 0)
    {
        WARN("Failed to create fence, vr %d.\n", vr);
        swapchain->vk_acquire_fence = VK_NULL_HANDLE;
        return hresult_from_vk_result(vr);
    }

    if (FAILED(hr = ID3D12Device_CreateFence(swapchain->device, 0, 0,
            &IID_ID3D12Fence, (void **)&swapchain->present_fence)))
    {
        WARN("Failed to create present fence, hr %#lx.\n", hr);
        return hr;
    }

    if (swapchain->desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
    {
        if (FAILED(hr = ID3D12Device_CreateFence(swapchain->device, FRAME_LATENCY_BIAS, 0,
                &IID_ID3D12Fence, (void **)&swapchain->frame_latency_fence)))
        {
            WARN("Failed to create frame latency fence, hr %#lx.\n", hr);
            return hr;
        }

        if (!(swapchain->frame_latency_event = CreateEventW(NULL, FALSE, TRUE, NULL)))
            return HRESULT_FROM_WIN32(GetLastError());
    }

    if (FAILED(hr = dxvk_swapchain_create_buffers(swapchain)))
        return hr;

    swapchain->worker_running = true;
    if (!(swapchain->worker_thread = CreateThread(NULL, 0, dxvk_swapchain_worker, swapchain, 0, NULL)))
        return HRESULT_FROM_WIN32(GetLastError());

    return S_OK;
}

static HRESULT dxvk_swapchain_create(ID3D12CommandQueue *queue, IDXGIVkSurfaceFactory *surface_factory,
        const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGIVkSwapChain **swapchain)
{
    struct dxvk_swapchain *object;
    HRESULT hr;

    if (FAILED(hr = validate_desc(desc)))
        return hr;

    if (desc->BufferUsage & DXGI_USAGE_UNORDERED_ACCESS)
        FIXME("Ignoring buffer usage %#x.\n", desc->BufferUsage);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = ID3D12CommandQueue_GetDevice(queue, &IID_ID3D12Device, (void **)&object->device)))
    {
        free(object);
        return hr;
    }

    object->vk_instance = vkd3d_instance_get_vk_instance(vkd3d_instance_from_device(object->device));
    object->vk_physical_device = vkd3d_get_vk_physical_device(object->device);
    object->vk_device = vkd3d_get_vk_device(object->device);

    if (!init_vk_funcs(&object->vk_funcs, load_vulkan(), object->vk_instance, object->vk_device))
    {
        ID3D12Device_Release(object->device);
        free(object);
        return E_FAIL;
    }

    object->IDXGIVkSwapChain_iface.lpVtbl = &dxvk_swapchain_vtbl;
    object->refcount = 1;
    object->desc = *desc;
    object->frame_latency = desc->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT ? 1 : 3;
    object->vk_image_index = INVALID_VK_IMAGE_INDEX;
    InitializeCriticalSection(&object->worker_cs);
    InitializeConditionVariable(&object->worker_cv);
    ID3D12CommandQueue_AddRef(object->command_queue = queue);

    if (FAILED(hr = dxvk_swapchain_init(object, surface_factory)))
    {
        dxvk_swapchain_destroy(object);
        return hr;
    }

    TRACE("Created swapchain %p.\n", object);
    *swapchain = &object->IDXGIVkSwapChain_iface;
    return S_OK;
}

/* IDXGIVkSwapChainFactory methods */

struct dxvk_swapchain_factory
{
    IDXGIVkSwapChainFactory IDXGIVkSwapChainFactory_iface;
    LONG refcount;
    ID3D12CommandQueue *command_queue;
};

static inline struct dxvk_swapchain_factory *impl_from_IDXGIVkSwapChainFactory(IDXGIVkSwapChainFactory *iface)
{
    return CONTAINING_RECORD(iface, struct dxvk_swapchain_factory, IDXGIVkSwapChainFactory_iface);
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_factory_QueryInterface(IDXGIVkSwapChainFactory *iface,
        REFIID iid, void **object)
{
    struct dxvk_swapchain_factory *factory = impl_from_IDXGIVkSwapChainFactory(iface);

    TRACE("iface %p, iid %s, object %p.\n", iface, debugstr_guid(iid), object);

    if (IsEqualGUID(iid, &IID_IDXGIVkSwapChainFactory))
    {
        IDXGIVkSwapChainFactory_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    return ID3D12CommandQueue_QueryInterface(factory->command_queue, iid, object);
}

static ULONG STDMETHODCALLTYPE dxvk_swapchain_factory_AddRef(IDXGIVkSwapChainFactory *iface)
{
    struct dxvk_swapchain_factory *factory = impl_from_IDXGIVkSwapChainFactory(iface);
    ULONG refcount = InterlockedIncrement(&factory->refcount);

    TRACE("%p increasing refcount to %lu.\n", factory, refcount);
    return refcount;
}

static ULONG STDMETHODCALLTYPE dxvk_swapchain_factory_Release(IDXGIVkSwapChainFactory *iface)
{
    struct dxvk_swapchain_factory *factory = impl_from_IDXGIVkSwapChainFactory(iface);
    ULONG refcount = InterlockedDecrement(&factory->refcount);

    TRACE("%p decreasing refcount to %lu.\n", factory, refcount);

    if (!refcount)
    {
        ID3D12CommandQueue_Release(factory->command_queue);
        free(factory);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE dxvk_swapchain_factory_CreateSwapChain(IDXGIVkSwapChainFactory *iface,
        IDXGIVkSurfaceFactory *surface_factory, const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGIVkSwapChain **swapchain)
{
    struct dxvk_swapchain_factory *factory = impl_from_IDXGIVkSwapChainFactory(iface);

    TRACE("iface %p, surface_factory %p, desc %p, swapchain %p.\n", iface, surface_factory, desc, swapchain);

    if (ID3D12CommandQueue_GetDesc(factory->command_queue).Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        WARN("Swapchains need a direct command queue.\n");
        return DXGI_ERROR_INVALID_CALL;
    }

    return dxvk_swapchain_create(factory->command_queue, surface_factory, desc, swapchain);
}

static const struct IDXGIVkSwapChainFactoryVtbl dxvk_swapchain_factory_vtbl =
{
    dxvk_swapchain_factory_QueryInterface,
    dxvk_swapchain_factory_AddRef,
    dxvk_swapchain_factory_Release,
    dxvk_swapchain_factory_CreateSwapChain,
};

HRESULT d3d12_command_queue_query_interface(ID3D12CommandQueue *queue, REFIID iid, void **object)
{
    struct dxvk_swapchain_factory *factory;

    if (!IsEqualGUID(iid, &IID_IDXGIVkSwapChainFactory))
        return E_NOINTERFACE;

    if (!(factory = calloc(1, sizeof(*factory))))
        return E_OUTOFMEMORY;

    factory->IDXGIVkSwapChainFactory_iface.lpVtbl = &dxvk_swapchain_factory_vtbl;
    factory->refcount = 1;
    ID3D12CommandQueue_AddRef(factory->command_queue = queue);

    *object = &factory->IDXGIVkSwapChainFactory_iface;
    return S_OK;
}
