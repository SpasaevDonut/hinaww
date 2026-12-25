#include "hook/vulkan_streams.h"
#include "hook/campath_drawer.h"
#include "hook/mirv_camio.h"
#include "hook/mirv_campath.h"
#include "hook/mirv_time.h"
#include "hook/rec_settings.h"
#include "hook/scene_filter.h"
#include "hook/wav_redirect.h"
#include "common/config.h"
#include "common/string_tools.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace hinaww {

// ===========================================================================
// Depth Linearization — exact 1-to-1 port of shaders/afx_depth_ps_5_0.fxc
// ===========================================================================
void linearize_depth_buffer(const float* raw_depth, int width, int height,
                            float near_z, float far_z,
                            const StreamSettings& stream,
                            ImageBuffer& out_img) {
    const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
    const bool exr_out = stream.is_exr_depth();
    out_img.allocate(exr_out ? ImageFormat::ZFloat : ImageFormat::BGRA, width, height, ImageOrigin::TopLeft);

    const double z_near = (near_z > 0.01f) ? near_z : 7.0;
    const double z_far = (far_z > z_near + 1.0) ? far_z : 28000.0;
    const double d_min = std::max(0.001, static_cast<double>(stream.depth_val));
    const double d_max = std::max(d_min + 0.001, static_cast<double>(stream.depth_val_max));
    const double log_min = std::log(d_min);
    const double log_max = std::log(d_max);
    const double inv_log_span = 1.0 / std::max(1e-9, log_max - log_min);
    const double inv_lin_span = 1.0 / (d_max - d_min);

    // Spherical correction factors for Linear / LogE modes
    const double fov_rad = g_last_camera.fov * (M_PI / 180.0);
    const double aspect = height > 0 ? static_cast<double>(width) / static_cast<double>(height) : (16.0 / 9.0);
    const double tan_half_h = (aspect / (4.0 / 3.0)) * std::tan(0.5 * fov_rad);
    const double tan_half_v = tan_half_h / aspect;

    // 4x4 Bayer matrix for dithered depthChannels
    static constexpr float kBayer4[4][4] = {
        { 0.0f/16.0f,  8.0f/16.0f,  2.0f/16.0f, 10.0f/16.0f},
        {12.0f/16.0f,  4.0f/16.0f, 14.0f/16.0f,  6.0f/16.0f},
        { 3.0f/16.0f, 11.0f/16.0f,  1.0f/16.0f,  9.0f/16.0f},
        {15.0f/16.0f,  7.0f/16.0f, 13.0f/16.0f,  5.0f/16.0f},
    };

    float* f_dst = exr_out ? reinterpret_cast<float*>(out_img.data.data()) : nullptr;
    uint8_t* b_dst = exr_out ? nullptr : out_img.data.data();

    for (int y = 0; y < height; ++y) {
        double ndc_y = (1.0 - 2.0 * ((y + 0.5) / static_cast<double>(height))) * tan_half_v;
        for (int x = 0; x < width; ++x) {
            size_t idx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
            double d = static_cast<double>(raw_depth[idx]);

            // CS2 Source 2 uses reversed-Z depth buffer (1.0 at near plane, 0.0 at far/infinity).
            // Linear view-space Z: z = near / max(d, eps) for infinite far, or (near*far)/(far*d + near*(1-d))
            double z_view = (d > 1e-7) ? ((z_near * z_far) / (z_near + d * (z_far - z_near))) : z_far;

            double out_val = 0.0;
            switch (stream.depth_mode) {
                case StreamDepthMode::Inverse: {
                    double n_min = z_near / d_min;
                    double n_max = z_near / d_max;
                    double cur = z_near / std::max(z_near, z_view);
                    out_val = (cur - n_max) / std::max(1e-9, n_min - n_max);
                    break;
                }
                case StreamDepthMode::PyramidalLinear: {
                    out_val = (z_view - d_min) * inv_lin_span;
                    break;
                }
                case StreamDepthMode::Linear: {
                    double ndc_x = (2.0 * ((x + 0.5) / static_cast<double>(width)) - 1.0) * tan_half_h;
                    double dist = z_view * std::sqrt(1.0 + ndc_x * ndc_x + ndc_y * ndc_y);
                    out_val = (dist - d_min) * inv_lin_span;
                    break;
                }
                case StreamDepthMode::PyramidalLogE: {
                    out_val = (std::log(std::max(1e-4, z_view)) - log_min) * inv_log_span;
                    break;
                }
                case StreamDepthMode::LogE: {
                    double ndc_x = (2.0 * ((x + 0.5) / static_cast<double>(width)) - 1.0) * tan_half_h;
                    double dist = z_view * std::sqrt(1.0 + ndc_x * ndc_x + ndc_y * ndc_y);
                    out_val = (std::log(std::max(1e-4, dist)) - log_min) * inv_log_span;
                    break;
                }
            }

            if (exr_out) {
                if (stream.capture_type == StreamCaptureType::DepthF ||
                    stream.capture_type == StreamCaptureType::DepthFZIP) {
                    f_dst[idx] = static_cast<float>(z_view);
                } else {
                    f_dst[idx] = static_cast<float>(std::clamp(out_val, 0.0, 1.0));
                }
            } else {
                double c = std::clamp(out_val, 0.0, 1.0);
                uint8_t r = 0, g = 0, b = 0;
                if (stream.depth_channels == StreamDepthChannels::Rgb) {
                    // 24-bit split RGB encoding (exact HLAE DepthChannels_Rgb)
                    uint32_t v24 = static_cast<uint32_t>(std::lround(c * 16777215.0));
                    r = static_cast<uint8_t>((v24 >> 16) & 0xFF);
                    g = static_cast<uint8_t>((v24 >> 8) & 0xFF);
                    b = static_cast<uint8_t>(v24 & 0xFF);
                } else if (stream.depth_channels == StreamDepthChannels::Dithered) {
                    double v = c * 255.0 + static_cast<double>(kBayer4[y & 3][x & 3]) - 0.5;
                    uint8_t u = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
                    r = g = b = u;
                } else {
                    uint8_t u = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(c * 255.0)), 0, 255));
                    r = g = b = u;
                }
                b_dst[idx * 4 + 0] = b;
                b_dst[idx * 4 + 1] = g;
                b_dst[idx * 4 + 2] = r;
                b_dst[idx * 4 + 3] = 255;
            }
        }
    }
    (void)count;
}

// ===========================================================================
// Vulkan Dispatch State & Hooks
// ===========================================================================
namespace vk_hook {

struct DeviceState {
    VkPhysicalDevice phys_dev = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t graphics_family = 0;
    VkQueue graphics_queue = VK_NULL_HANDLE;

    // Resolved real device dispatch pointers
    PFN_vkGetDeviceProcAddr get_device_proc_addr = nullptr;
    PFN_vkGetDeviceQueue get_device_queue = nullptr;
    PFN_vkCreateSwapchainKHR create_swapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroy_swapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = nullptr;
    PFN_vkQueuePresentKHR queue_present = nullptr;
    PFN_vkCreateImage create_image = nullptr;
    PFN_vkDestroyImage destroy_image = nullptr;
    PFN_vkCmdBeginRenderPass cmd_begin_render_pass = nullptr;
    PFN_vkCmdBeginRenderPass2 cmd_begin_render_pass2 = nullptr;
    PFN_vkCmdBeginRendering cmd_begin_rendering = nullptr;
    PFN_vkCmdDraw cmd_draw = nullptr;
    PFN_vkCmdDrawIndexed cmd_draw_indexed = nullptr;
    PFN_vkCmdDrawIndirect cmd_draw_indirect = nullptr;
    PFN_vkCmdDrawIndexedIndirect cmd_draw_indexed_indirect = nullptr;

    // Helpers for readback
    PFN_vkCreateCommandPool create_cmd_pool = nullptr;
    PFN_vkDestroyCommandPool destroy_cmd_pool = nullptr;
    PFN_vkAllocateCommandBuffers alloc_cmd_bufs = nullptr;
    PFN_vkBeginCommandBuffer begin_cmd_buf = nullptr;
    PFN_vkEndCommandBuffer end_cmd_buf = nullptr;
    PFN_vkResetCommandBuffer reset_cmd_buf = nullptr;
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = nullptr;
    PFN_vkCmdCopyImageToBuffer cmd_copy_image_to_buffer = nullptr;
    PFN_vkCmdCopyBufferToImage cmd_copy_buffer_to_image = nullptr;
    PFN_vkQueueSubmit queue_submit = nullptr;
    PFN_vkQueueWaitIdle queue_wait_idle = nullptr;
    PFN_vkCreateFence create_fence = nullptr;
    PFN_vkDestroyFence destroy_fence = nullptr;
    PFN_vkWaitForFences wait_for_fences = nullptr;
    PFN_vkResetFences reset_fences = nullptr;
    PFN_vkCreateBuffer create_buffer = nullptr;
    PFN_vkDestroyBuffer destroy_buffer = nullptr;
    PFN_vkGetBufferMemoryRequirements get_buffer_mem_req = nullptr;
    PFN_vkAllocateMemory alloc_memory = nullptr;
    PFN_vkFreeMemory free_memory = nullptr;
    PFN_vkBindBufferMemory bind_buffer_mem = nullptr;
    PFN_vkMapMemory map_memory = nullptr;
    PFN_vkUnmapMemory unmap_memory = nullptr;
    PFN_vkInvalidateMappedMemoryRanges invalidate_mem = nullptr;
    PFN_vkFlushMappedMemoryRanges flush_mem = nullptr;
};

struct SwapchainInfo {
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<VkImage> images;
};

struct DepthImageInfo {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
};

std::mutex g_vk_mutex;
VkInstance g_last_instance = VK_NULL_HANDLE;
PFN_vkGetInstanceProcAddr g_real_gipa = nullptr;
PFN_vkGetDeviceProcAddr g_real_gdpa = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties g_real_get_phys_mem_props = nullptr;
PFN_vkCreateDevice g_real_create_device = nullptr;

PFN_vkVoidFunction VKAPI_CALL my_vkGetDeviceProcAddr(VkDevice device, const char* name) {
    return hook_vkGetDeviceProcAddr(device, name, g_real_gdpa);
}

std::unordered_map<VkDevice, DeviceState> g_devices;
std::unordered_map<VkQueue, VkDevice> g_queue_to_device;
std::unordered_map<VkSwapchainKHR, SwapchainInfo> g_swapchains;
std::unordered_map<VkImage, DepthImageInfo> g_depth_images;
VkImage g_last_main_depth = VK_NULL_HANDLE;
VkFormat g_last_main_depth_format = VK_FORMAT_UNDEFINED;

DeviceState* find_device(VkDevice dev) {
    auto it = g_devices.find(dev);
    return it != g_devices.end() ? &it->second : nullptr;
}

bool is_depth_format(VkFormat fmt) {
    return fmt == VK_FORMAT_D32_SFLOAT ||
           fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           fmt == VK_FORMAT_D24_UNORM_S8_UINT ||
           fmt == VK_FORMAT_D16_UNORM;
}

VkResult VKAPI_CALL my_vkCreateDevice(VkPhysicalDevice physicalDevice,
                                      const VkDeviceCreateInfo* pCreateInfo,
                                      const VkAllocationCallbacks* pAllocator,
                                      VkDevice* pDevice) {
    VkResult res = g_real_create_device(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (res == VK_SUCCESS && pDevice && *pDevice) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        DeviceState ds;
        ds.phys_dev = physicalDevice;
        ds.device = *pDevice;
        if (pCreateInfo && pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos) {
            ds.graphics_family = pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex;
        }
        auto gdpa = g_real_gdpa;
        if (!gdpa && g_last_instance != VK_NULL_HANDLE) {
            gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_real_gipa(g_last_instance, "vkGetDeviceProcAddr"));
        }
        if (!gdpa) {
            gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_real_gipa(VK_NULL_HANDLE, "vkGetDeviceProcAddr"));
        }
        if (gdpa && !g_real_gdpa) g_real_gdpa = gdpa;
        ds.get_device_proc_addr = gdpa;
        auto load = [&](const char* name) {
            PFN_vkVoidFunction fn = gdpa ? gdpa(*pDevice, name) : nullptr;
            if (!fn && g_last_instance != VK_NULL_HANDLE) fn = g_real_gipa(g_last_instance, name);
            if (!fn) fn = g_real_gipa(VK_NULL_HANDLE, name);
            return fn;
        };
        ds.get_device_queue = reinterpret_cast<PFN_vkGetDeviceQueue>(load("vkGetDeviceQueue"));
        ds.create_swapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(load("vkCreateSwapchainKHR"));
        ds.destroy_swapchain = reinterpret_cast<PFN_vkDestroySwapchainKHR>(load("vkDestroySwapchainKHR"));
        ds.get_swapchain_images = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(load("vkGetSwapchainImagesKHR"));
        ds.queue_present = reinterpret_cast<PFN_vkQueuePresentKHR>(load("vkQueuePresentKHR"));
        ds.create_image = reinterpret_cast<PFN_vkCreateImage>(load("vkCreateImage"));
        ds.destroy_image = reinterpret_cast<PFN_vkDestroyImage>(load("vkDestroyImage"));
        ds.cmd_begin_render_pass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(load("vkCmdBeginRenderPass"));
        ds.cmd_begin_render_pass2 = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(load("vkCmdBeginRenderPass2"));
        if (!ds.cmd_begin_render_pass2)
            ds.cmd_begin_render_pass2 = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(load("vkCmdBeginRenderPass2KHR"));
        ds.cmd_begin_rendering = reinterpret_cast<PFN_vkCmdBeginRendering>(load("vkCmdBeginRendering"));
        if (!ds.cmd_begin_rendering)
            ds.cmd_begin_rendering = reinterpret_cast<PFN_vkCmdBeginRendering>(load("vkCmdBeginRenderingKHR"));
        ds.cmd_draw = reinterpret_cast<PFN_vkCmdDraw>(load("vkCmdDraw"));
        ds.cmd_draw_indexed = reinterpret_cast<PFN_vkCmdDrawIndexed>(load("vkCmdDrawIndexed"));
        ds.cmd_draw_indirect = reinterpret_cast<PFN_vkCmdDrawIndirect>(load("vkCmdDrawIndirect"));
        ds.cmd_draw_indexed_indirect = reinterpret_cast<PFN_vkCmdDrawIndexedIndirect>(load("vkCmdDrawIndexedIndirect"));

        ds.create_cmd_pool = reinterpret_cast<PFN_vkCreateCommandPool>(load("vkCreateCommandPool"));
        ds.destroy_cmd_pool = reinterpret_cast<PFN_vkDestroyCommandPool>(load("vkDestroyCommandPool"));
        ds.alloc_cmd_bufs = reinterpret_cast<PFN_vkAllocateCommandBuffers>(load("vkAllocateCommandBuffers"));
        ds.begin_cmd_buf = reinterpret_cast<PFN_vkBeginCommandBuffer>(load("vkBeginCommandBuffer"));
        ds.end_cmd_buf = reinterpret_cast<PFN_vkEndCommandBuffer>(load("vkEndCommandBuffer"));
        ds.reset_cmd_buf = reinterpret_cast<PFN_vkResetCommandBuffer>(load("vkResetCommandBuffer"));
        ds.cmd_pipeline_barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(load("vkCmdPipelineBarrier"));
        ds.cmd_copy_image_to_buffer = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(load("vkCmdCopyImageToBuffer"));
        ds.cmd_copy_buffer_to_image = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(load("vkCmdCopyBufferToImage"));
        ds.queue_submit = reinterpret_cast<PFN_vkQueueSubmit>(load("vkQueueSubmit"));
        ds.queue_wait_idle = reinterpret_cast<PFN_vkQueueWaitIdle>(load("vkQueueWaitIdle"));
        ds.create_fence = reinterpret_cast<PFN_vkCreateFence>(load("vkCreateFence"));
        ds.destroy_fence = reinterpret_cast<PFN_vkDestroyFence>(load("vkDestroyFence"));
        ds.wait_for_fences = reinterpret_cast<PFN_vkWaitForFences>(load("vkWaitForFences"));
        ds.reset_fences = reinterpret_cast<PFN_vkResetFences>(load("vkResetFences"));
        ds.create_buffer = reinterpret_cast<PFN_vkCreateBuffer>(load("vkCreateBuffer"));
        ds.destroy_buffer = reinterpret_cast<PFN_vkDestroyBuffer>(load("vkDestroyBuffer"));
        ds.get_buffer_mem_req = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(load("vkGetBufferMemoryRequirements"));
        ds.alloc_memory = reinterpret_cast<PFN_vkAllocateMemory>(load("vkAllocateMemory"));
        ds.free_memory = reinterpret_cast<PFN_vkFreeMemory>(load("vkFreeMemory"));
        ds.bind_buffer_mem = reinterpret_cast<PFN_vkBindBufferMemory>(load("vkBindBufferMemory"));
        ds.map_memory = reinterpret_cast<PFN_vkMapMemory>(load("vkMapMemory"));
        ds.unmap_memory = reinterpret_cast<PFN_vkUnmapMemory>(load("vkUnmapMemory"));
        ds.invalidate_mem = reinterpret_cast<PFN_vkInvalidateMappedMemoryRanges>(load("vkInvalidateMappedMemoryRanges"));
        ds.flush_mem = reinterpret_cast<PFN_vkFlushMappedMemoryRanges>(load("vkFlushMappedMemoryRanges"));

        g_devices[*pDevice] = ds;
        console::log_info("Vulkan device created & hooked (device=%p, family=%u)\n",
                          reinterpret_cast<void*>(*pDevice), ds.graphics_family);
    }
    return res;
}

void VKAPI_CALL my_vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue* pQueue) {
    PFN_vkGetDeviceQueue real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->get_device_queue;
    }
    if (real_fn) real_fn(device, queueFamilyIndex, queueIndex, pQueue);
    if (pQueue && *pQueue) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        g_queue_to_device[*pQueue] = device;
        if (auto* ds = find_device(device)) {
            if (ds->graphics_queue == VK_NULL_HANDLE) {
                ds->graphics_queue = *pQueue;
                ds->graphics_family = queueFamilyIndex;
            }
        }
    }
}

VkResult VKAPI_CALL my_vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                            const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain) {
    PFN_vkCreateSwapchainKHR real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->create_swapchain;
    }
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;

    // Ensure TRANSFER_SRC and TRANSFER_DST are enabled on swapchain images for capture & overlay
    VkSwapchainCreateInfoKHR mod_ci = *pCreateInfo;
    mod_ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkResult res = real_fn(device, &mod_ci, pAllocator, pSwapchain);
    if (res != VK_SUCCESS) {
        // Retry with original usage flags if surface rejects TRANSFER_DST
        mod_ci.imageUsage = pCreateInfo->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        res = real_fn(device, &mod_ci, pAllocator, pSwapchain);
    }
    if (res != VK_SUCCESS) {
        res = real_fn(device, pCreateInfo, pAllocator, pSwapchain);
    }
    if (res == VK_SUCCESS && pSwapchain && *pSwapchain) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        SwapchainInfo info;
        info.device = device;
        info.format = pCreateInfo->imageFormat;
        info.width = pCreateInfo->imageExtent.width;
        info.height = pCreateInfo->imageExtent.height;
        if (auto* ds = find_device(device)) {
            if (ds->get_swapchain_images) {
                uint32_t cnt = 0;
                ds->get_swapchain_images(device, *pSwapchain, &cnt, nullptr);
                if (cnt > 0) {
                    info.images.resize(cnt);
                    ds->get_swapchain_images(device, *pSwapchain, &cnt, info.images.data());
                }
            }
        }
        g_swapchains[*pSwapchain] = std::move(info);
        console::log_info("Swapchain created: %ux%u fmt=%d images=%zu\n",
                          pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
                          static_cast<int>(pCreateInfo->imageFormat), g_swapchains[*pSwapchain].images.size());
    }
    return res;
}

void VKAPI_CALL my_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                         const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroySwapchainKHR real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->destroy_swapchain;
        g_swapchains.erase(swapchain);
    }
    if (real_fn) real_fn(device, swapchain, pAllocator);
}

VkResult VKAPI_CALL my_vkCreateImage(VkDevice device, const VkImageCreateInfo* pCreateInfo,
                                     const VkAllocationCallbacks* pAllocator, VkImage* pImage) {
    PFN_vkCreateImage real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->create_image;
    }
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;

    bool depth = pCreateInfo && is_depth_format(pCreateInfo->format) &&
                 pCreateInfo->samples == VK_SAMPLE_COUNT_1_BIT &&
                 pCreateInfo->extent.width >= 320 && pCreateInfo->extent.height >= 240;

    VkResult res;
    if (depth) {
        VkImageCreateInfo mod = *pCreateInfo;
        mod.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        res = real_fn(device, &mod, pAllocator, pImage);
        if (res != VK_SUCCESS) res = real_fn(device, pCreateInfo, pAllocator, pImage);
    } else {
        res = real_fn(device, pCreateInfo, pAllocator, pImage);
    }

    if (res == VK_SUCCESS && depth && pImage && *pImage) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        g_depth_images[*pImage] = {*pImage, pCreateInfo->format,
                                   pCreateInfo->extent.width, pCreateInfo->extent.height};
        // Track main full-res depth target
        if (pCreateInfo->extent.width >= static_cast<uint32_t>(std::max(640, g_last_camera.width - 16))) {
            g_last_main_depth = *pImage;
            g_last_main_depth_format = pCreateInfo->format;
        }
    }
    return res;
}

void VKAPI_CALL my_vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyImage real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->destroy_image;
        g_depth_images.erase(image);
        if (g_last_main_depth == image) g_last_main_depth = VK_NULL_HANDLE;
    }
    if (real_fn) real_fn(device, image, pAllocator);
}

void VKAPI_CALL my_vkCmdBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* pBegin, VkSubpassContents contents) {
    PFN_vkCmdBeginRenderPass real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (!g_devices.empty()) real_fn = g_devices.begin()->second.cmd_begin_render_pass;
    }
    if (!real_fn) return;
    if (const auto* pass = scene_filter_get_pass_settings()) {
        if (pass->clear.enabled && pBegin && pBegin->clearValueCount > 0 && pBegin->pClearValues) {
            std::vector<VkClearValue> cvs(pBegin->pClearValues, pBegin->pClearValues + pBegin->clearValueCount);
            std::memcpy(cvs[0].color.float32, pass->clear.rgba, sizeof(float) * 4);
            VkRenderPassBeginInfo mod = *pBegin;
            mod.pClearValues = cvs.data();
            real_fn(cmd, &mod, contents);
            return;
        }
    }
    real_fn(cmd, pBegin, contents);
}

void VKAPI_CALL my_vkCmdBeginRenderPass2(VkCommandBuffer cmd, const VkRenderPassBeginInfo* pBegin,
                                          const VkSubpassBeginInfo* pSubpassBegin) {
    PFN_vkCmdBeginRenderPass2 real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (!g_devices.empty()) real_fn = g_devices.begin()->second.cmd_begin_render_pass2;
    }
    if (!real_fn) return;
    if (const auto* pass = scene_filter_get_pass_settings()) {
        if (pass->clear.enabled && pBegin && pBegin->clearValueCount > 0 && pBegin->pClearValues) {
            std::vector<VkClearValue> cvs(pBegin->pClearValues, pBegin->pClearValues + pBegin->clearValueCount);
            std::memcpy(cvs[0].color.float32, pass->clear.rgba, sizeof(float) * 4);
            VkRenderPassBeginInfo mod = *pBegin;
            mod.pClearValues = cvs.data();
            real_fn(cmd, &mod, pSubpassBegin);
            return;
        }
    }
    real_fn(cmd, pBegin, pSubpassBegin);
}

void VKAPI_CALL my_vkCmdBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* pInfo) {
    PFN_vkCmdBeginRendering real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (!g_devices.empty()) real_fn = g_devices.begin()->second.cmd_begin_rendering;
    }
    if (!real_fn) return;
    if (const auto* pass = scene_filter_get_pass_settings()) {
        if (pass->clear.enabled && pInfo && pInfo->colorAttachmentCount > 0 && pInfo->pColorAttachments) {
            std::vector<VkRenderingAttachmentInfo> atts(
                pInfo->pColorAttachments, pInfo->pColorAttachments + pInfo->colorAttachmentCount);
            if (atts[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
                std::memcpy(atts[0].clearValue.color.float32, pass->clear.rgba, sizeof(float) * 4);
                VkRenderingInfo mod = *pInfo;
                mod.pColorAttachments = atts.data();
                real_fn(cmd, &mod);
                return;
            }
        }
    }
    real_fn(cmd, pInfo);
}

void VKAPI_CALL my_vkCmdDraw(VkCommandBuffer cmd, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    if (g_tls_draw_block.block_color && g_tls_draw_block.block_depth) return;
    PFN_vkCmdDraw real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (!g_devices.empty()) real_fn = g_devices.begin()->second.cmd_draw;
    }
    if (real_fn) real_fn(cmd, vc, ic, fv, fi);
}

void VKAPI_CALL my_vkCmdDrawIndexed(VkCommandBuffer cmd, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo, uint32_t finst) {
    if (g_tls_draw_block.block_color && g_tls_draw_block.block_depth) return;
    PFN_vkCmdDrawIndexed real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (!g_devices.empty()) real_fn = g_devices.begin()->second.cmd_draw_indexed;
    }
    if (real_fn) real_fn(cmd, ic, inst, fi, vo, finst);
}

VkResult VKAPI_CALL my_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    VkDevice dev = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t family = 0;
    PFN_vkQueuePresentKHR real_present = nullptr;
    VkImage sc_img = VK_NULL_HANDLE;
    VkFormat sc_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t w = 0, h = 0;
    VkImage depth_img = VK_NULL_HANDLE;
    VkFormat depth_fmt = VK_FORMAT_UNDEFINED;

    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        auto qit = g_queue_to_device.find(queue);
        if (qit != g_queue_to_device.end()) dev = qit->second;
        else if (!g_devices.empty()) dev = g_devices.begin()->first;

        if (auto* ds = find_device(dev)) {
            phys = ds->phys_dev;
            family = ds->graphics_family;
            real_present = ds->queue_present;
        }

        if (pPresentInfo && pPresentInfo->swapchainCount > 0 && pPresentInfo->pSwapchains && pPresentInfo->pImageIndices) {
            auto sit = g_swapchains.find(pPresentInfo->pSwapchains[0]);
            if (sit != g_swapchains.end()) {
                uint32_t idx = pPresentInfo->pImageIndices[0];
                if (idx < sit->second.images.size()) {
                    sc_img = sit->second.images[idx];
                    sc_fmt = sit->second.format;
                    w = sit->second.width;
                    h = sit->second.height;
                }
            }
        }
        // Match main depth image to swapchain resolution
        depth_img = g_last_main_depth;
        depth_fmt = g_last_main_depth_format;
        for (const auto& kv : g_depth_images) {
            if (kv.second.width == w && kv.second.height == h) {
                depth_img = kv.second.image;
                depth_fmt = kv.second.format;
                break;
            }
        }
    }

    bool should_present = true;
    if (dev != VK_NULL_HANDLE && sc_img != VK_NULL_HANDLE && w > 0 && h > 0) {
        should_present = StreamsManager::instance().on_vulkan_present(
            dev, phys, queue, family, sc_img, sc_fmt, w, h, depth_img, depth_fmt);
    }

    if (!should_present) return VK_SUCCESS;
    return real_present ? real_present(queue, pPresentInfo) : VK_SUCCESS;
}

} // namespace vk_hook

PFN_vkVoidFunction hook_vkGetInstanceProcAddr(VkInstance instance, const char* name,
                                              PFN_vkGetInstanceProcAddr real_fn) {
    if (!real_fn || !name) return nullptr;
    if (!vk_hook::g_real_gipa) vk_hook::g_real_gipa = real_fn;
    if (instance != VK_NULL_HANDLE) {
        vk_hook::g_last_instance = instance;
        if (!vk_hook::g_real_get_phys_mem_props) {
            vk_hook::g_real_get_phys_mem_props = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
                real_fn(instance, "vkGetPhysicalDeviceMemoryProperties"));
        }
        if (!vk_hook::g_real_gdpa) {
            vk_hook::g_real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                real_fn(instance, "vkGetDeviceProcAddr"));
        }
    }

    PFN_vkVoidFunction real = real_fn(instance, name);
    if (!real) return nullptr;

    if (std::strcmp(name, "vkCreateDevice") == 0) {
        vk_hook::g_real_create_device = reinterpret_cast<PFN_vkCreateDevice>(real);
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateDevice);
    }
    if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
        vk_hook::g_real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(real);
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkGetDeviceProcAddr);
    }
    if (instance != VK_NULL_HANDLE) {
        if (std::strcmp(name, "vkGetDeviceQueue") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkGetDeviceQueue);
        if (std::strcmp(name, "vkCreateSwapchainKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateSwapchainKHR);
        if (std::strcmp(name, "vkDestroySwapchainKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroySwapchainKHR);
        if (std::strcmp(name, "vkQueuePresentKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkQueuePresentKHR);
        if (std::strcmp(name, "vkCreateImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateImage);
        if (std::strcmp(name, "vkDestroyImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroyImage);
        if (std::strcmp(name, "vkCmdBeginRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRenderPass);
        if (std::strcmp(name, "vkCmdBeginRenderPass2") == 0 || std::strcmp(name, "vkCmdBeginRenderPass2KHR") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRenderPass2);
        if (std::strcmp(name, "vkCmdBeginRendering") == 0 || std::strcmp(name, "vkCmdBeginRenderingKHR") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRendering);
        if (std::strcmp(name, "vkCmdDraw") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdDraw);
        if (std::strcmp(name, "vkCmdDrawIndexed") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdDrawIndexed);
    }
    return real;
}

PFN_vkVoidFunction hook_vkGetDeviceProcAddr(VkDevice device, const char* name,
                                            PFN_vkGetDeviceProcAddr real_fn) {
    if (!real_fn || !name) return nullptr;
    if (!vk_hook::g_real_gdpa) vk_hook::g_real_gdpa = real_fn;
    PFN_vkVoidFunction real = real_fn(device, name);
    if (!real) return nullptr;

    if (std::strcmp(name, "vkGetDeviceQueue") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkGetDeviceQueue);
    if (std::strcmp(name, "vkCreateSwapchainKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateSwapchainKHR);
    if (std::strcmp(name, "vkDestroySwapchainKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroySwapchainKHR);
    if (std::strcmp(name, "vkQueuePresentKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkQueuePresentKHR);
    if (std::strcmp(name, "vkCreateImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateImage);
    if (std::strcmp(name, "vkDestroyImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroyImage);
    if (std::strcmp(name, "vkCmdBeginRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRenderPass);
    if (std::strcmp(name, "vkCmdBeginRenderPass2") == 0 || std::strcmp(name, "vkCmdBeginRenderPass2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRenderPass2);
    if (std::strcmp(name, "vkCmdBeginRendering") == 0 || std::strcmp(name, "vkCmdBeginRenderingKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRendering);
    if (std::strcmp(name, "vkCmdDraw") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdDraw);
    if (std::strcmp(name, "vkCmdDrawIndexed") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdDrawIndexed);
    return real;
}

VulkanHookStatus vulkan_streams_get_status() {
    VulkanHookStatus st;
    std::lock_guard<std::mutex> lk(vk_hook::g_vk_mutex);
    st.device_hooked = !vk_hook::g_devices.empty();
    if (!vk_hook::g_swapchains.empty()) {
        st.swapchain_hooked = true;
        st.swapchain_width = vk_hook::g_swapchains.begin()->second.width;
        st.swapchain_height = vk_hook::g_swapchains.begin()->second.height;
    }
    st.depth_tracked = (vk_hook::g_last_main_depth != VK_NULL_HANDLE);
    return st;
}

// ===========================================================================
// StreamsManager Implementation
// ===========================================================================
namespace {

constexpr unsigned kRecordPathAllowed =
    OPV_RecordPath | OPV_Take | OPV_TakeNumber | OPV_Tick | OPV_Time;

uint32_t find_memory_type(VkPhysicalDevice phys, uint32_t type_filter, VkMemoryPropertyFlags props) {
    if (!vk_hook::g_real_get_phys_mem_props) return UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mp{};
    vk_hook::g_real_get_phys_mem_props(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((type_filter & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

const char* action_to_str(StreamObjectAction a) {
    switch (a) {
        case StreamObjectAction::Draw: return "draw";
        case StreamObjectAction::NoDraw: return "noDraw";
        case StreamObjectAction::ZOnly: return "zOnly";
    }
    return "draw";
}

bool parse_action(const char* s, StreamObjectAction& out) {
    if (iequals(s, "draw") || iequals(s, "1")) { out = StreamObjectAction::Draw; return true; }
    if (iequals(s, "noDraw") || iequals(s, "0")) { out = StreamObjectAction::NoDraw; return true; }
    if (iequals(s, "zOnly")) { out = StreamObjectAction::ZOnly; return true; }
    return false;
}

void edit_action_subcmd(StreamObjectAction& target, const CommandArgs& args) {
    if (args.argc() >= 2) {
        if (parse_action(args.argv(1), target)) return;
        console::warning("AFXERROR: Expected draw|noDraw|zOnly (or 1|0).\n");
        return;
    }
    console::message("%s draw|noDraw|zOnly\nCurrent value: %s\n", args.argv(0), action_to_str(target));
}

void edit_commands_subcmd(std::vector<std::string>& cmds, const CommandArgs& args) {
    const char* arg0 = args.argv(0);
    if (args.argc() >= 2) {
        const char* cmd1 = args.argv(1);
        if (iequals(cmd1, "add") && args.argc() >= 3) {
            std::string s;
            for (int i = 2; i < args.argc(); ++i) {
                if (!s.empty()) s.push_back(' ');
                s += args.argv(i);
            }
            cmds.push_back(std::move(s));
            return;
        } else if (iequals(cmd1, "clear")) {
            cmds.clear();
            return;
        } else if (iequals(cmd1, "print")) {
            for (size_t i = 0; i < cmds.size(); ++i) {
                console::message("%zu: %s\n", i, cmds[i].c_str());
            }
            return;
        }
    }
    console::message("%s add <cmd> | clear | print\n", arg0);
}

std::string default_record_directory() {
    if (const char* env = std::getenv(kEnvRecordDir)) {
        if (*env) return env;
    }
    if (const char* home = std::getenv("HOME")) {
        if (*home) return std::string(home) + "/Videos/hinaww";
    }
    return "./hinaww_captures";
}

} // namespace

bool StreamsManager::CI_Less::operator()(const std::string& a, const std::string& b) const {
    return stricmp_ascii(a.c_str(), b.c_str()) < 0;
}

StreamsManager& StreamsManager::instance() {
    static StreamsManager inst;
    return inst;
}

StreamsManager::StreamsManager()
    : record_name_(default_record_directory()),
      wav_path_("{RECORD_PATH}/{TAKE}{TAKE_NUMBER:4}/audio.wav", kRecordPathAllowed),
      campath_path_("{RECORD_PATH}/{TAKE}{TAKE_NUMBER:4}/campath.xml", kRecordPathAllowed),
      cam_path_("{RECORD_PATH}/{TAKE}{TAKE_NUMBER:4}/cam.cam", kRecordPathAllowed) {
    screen_stream_.name = "";
    screen_stream_.record = false;
    screen_stream_.recording_settings = RecordingSettingsManager::instance().default_setting();
}

void StreamsManager::ensure_vk_helpers(VkDevice device, VkPhysicalDevice phys_dev, uint32_t queue_family, size_t min_bytes) {
    if (vk_device_ != device) release_vk_helpers();
    auto* ds = vk_hook::find_device(device);
    if (!ds) return;

    if (vk_cmd_pool_ == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = queue_family;
        if (ds->create_cmd_pool(device, &cpci, nullptr, &vk_cmd_pool_) != VK_SUCCESS) return;

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = vk_cmd_pool_;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        ds->alloc_cmd_bufs(device, &cbai, &vk_cmd_buf_);

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        ds->create_fence(device, &fci, nullptr, &vk_fence_);
        vk_device_ = device;
    }

    if (vk_staging_size_ < min_bytes) {
        if (vk_staging_mapped_) { ds->unmap_memory(device, vk_staging_mem_); vk_staging_mapped_ = nullptr; }
        if (vk_staging_buf_) { ds->destroy_buffer(device, vk_staging_buf_, nullptr); vk_staging_buf_ = VK_NULL_HANDLE; }
        if (vk_staging_mem_) { ds->free_memory(device, vk_staging_mem_, nullptr); vk_staging_mem_ = VK_NULL_HANDLE; }
        vk_staging_size_ = 0;

        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = min_bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (ds->create_buffer(device, &bci, nullptr, &vk_staging_buf_) != VK_SUCCESS) return;

        VkMemoryRequirements mr{};
        ds->get_buffer_mem_req(device, vk_staging_buf_, &mr);

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_memory_type(
            phys_dev, mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mai.memoryTypeIndex == UINT32_MAX) {
            mai.memoryTypeIndex = find_memory_type(
                phys_dev, mr.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        if (mai.memoryTypeIndex == UINT32_MAX) {
            mai.memoryTypeIndex = find_memory_type(phys_dev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        }
        if (mai.memoryTypeIndex == UINT32_MAX) return;
        if (ds->alloc_memory(device, &mai, nullptr, &vk_staging_mem_) != VK_SUCCESS) return;
        ds->bind_buffer_mem(device, vk_staging_buf_, vk_staging_mem_, 0);
        ds->map_memory(device, vk_staging_mem_, 0, min_bytes, 0, &vk_staging_mapped_);
        vk_staging_size_ = min_bytes;
    }
}

void StreamsManager::release_vk_helpers() {
    if (vk_device_ == VK_NULL_HANDLE) return;
    if (auto* ds = vk_hook::find_device(vk_device_)) {
        if (vk_staging_mapped_) ds->unmap_memory(vk_device_, vk_staging_mem_);
        if (vk_staging_buf_) ds->destroy_buffer(vk_device_, vk_staging_buf_, nullptr);
        if (vk_staging_mem_) ds->free_memory(vk_device_, vk_staging_mem_, nullptr);
        if (vk_fence_) ds->destroy_fence(vk_device_, vk_fence_, nullptr);
        if (vk_cmd_pool_) ds->destroy_cmd_pool(vk_device_, vk_cmd_pool_, nullptr);
    }
    vk_device_ = VK_NULL_HANDLE;
    vk_cmd_pool_ = VK_NULL_HANDLE;
    vk_cmd_buf_ = VK_NULL_HANDLE;
    vk_fence_ = VK_NULL_HANDLE;
    vk_staging_buf_ = VK_NULL_HANDLE;
    vk_staging_mem_ = VK_NULL_HANDLE;
    vk_staging_mapped_ = nullptr;
    vk_staging_size_ = 0;
}

bool StreamsManager::readback_vk_image(VkDevice device, VkPhysicalDevice phys_dev,
                                       VkQueue queue, uint32_t queue_family,
                                       VkImage image, VkImageAspectFlags aspect,
                                       VkImageLayout initial_layout,
                                       uint32_t width, uint32_t height, size_t bpp,
                                       std::vector<uint8_t>& out_data) {
    auto* ds = vk_hook::find_device(device);
    if (!ds || !image || width == 0 || height == 0) return false;

    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * bpp;
    ensure_vk_helpers(device, phys_dev, queue_family, bytes);
    if (!vk_staging_mapped_ || !vk_cmd_buf_ || !vk_fence_) return false;

    if (ds->queue_wait_idle) ds->queue_wait_idle(queue);

    // Combined depth+stencil formats require both DEPTH|STENCIL in image barriers
    // while VkBufferImageCopy uses only the requested single aspect (DEPTH).
    VkImageAspectFlags barrier_aspect = aspect;
    if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
        auto it = vk_hook::g_depth_images.find(image);
        if (it != vk_hook::g_depth_images.end() &&
            (it->second.format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
             it->second.format == VK_FORMAT_D24_UNORM_S8_UINT)) {
            barrier_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        }
    }

    ds->reset_cmd_buf(vk_cmd_buf_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    ds->begin_cmd_buf(vk_cmd_buf_, &bi);

    VkImageMemoryBarrier to_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_src.oldLayout = initial_layout;
    to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.image = image;
    to_src.subresourceRange = {barrier_aspect, 0, 1, 0, 1};
    to_src.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    ds->cmd_pipeline_barrier(vk_cmd_buf_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &to_src);

    VkBufferImageCopy region{};
    region.imageSubresource = {aspect, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    ds->cmd_copy_image_to_buffer(vk_cmd_buf_, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 vk_staging_buf_, 1, &region);

    VkImageMemoryBarrier back = to_src;
    back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    back.newLayout = initial_layout;
    back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    back.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ds->cmd_pipeline_barrier(vk_cmd_buf_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &back);

    ds->end_cmd_buf(vk_cmd_buf_);
    ds->reset_fences(device, 1, &vk_fence_);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &vk_cmd_buf_;
    if (ds->queue_submit(queue, 1, &si, vk_fence_) != VK_SUCCESS) return false;
    ds->wait_for_fences(device, 1, &vk_fence_, VK_TRUE, 5000000000ULL);

    out_data.resize(bytes);
    std::memcpy(out_data.data(), vk_staging_mapped_, bytes);
    return true;
}

bool StreamsManager::upload_vk_image(VkDevice device, VkPhysicalDevice phys_dev,
                                     VkQueue queue, uint32_t queue_family,
                                     VkImage image, VkImageLayout layout,
                                     uint32_t width, uint32_t height,
                                     const uint8_t* data, size_t byte_size) {
    auto* ds = vk_hook::find_device(device);
    if (!ds || !image || !data || byte_size == 0) return false;
    ensure_vk_helpers(device, phys_dev, queue_family, byte_size);
    if (!vk_staging_mapped_ || !vk_cmd_buf_ || !vk_fence_) return false;

    std::memcpy(vk_staging_mapped_, data, byte_size);
    ds->reset_cmd_buf(vk_cmd_buf_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    ds->begin_cmd_buf(vk_cmd_buf_, &bi);

    VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_dst.oldLayout = layout;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = image;
    to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_dst.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

    ds->cmd_pipeline_barrier(vk_cmd_buf_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &to_dst);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    ds->cmd_copy_buffer_to_image(vk_cmd_buf_, vk_staging_buf_, image,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier back = to_dst;
    back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    back.newLayout = layout;
    back.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    back.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    ds->cmd_pipeline_barrier(vk_cmd_buf_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &back);

    ds->end_cmd_buf(vk_cmd_buf_);
    ds->reset_fences(device, 1, &vk_fence_);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &vk_cmd_buf_;
    if (ds->queue_submit(queue, 1, &si, vk_fence_) != VK_SUCCESS) return false;
    ds->wait_for_fences(device, 1, &vk_fence_, VK_TRUE, 5000000000ULL);
    return true;
}

size_t StreamsManager::prepare_frame_passes() {
    std::lock_guard<std::mutex> lk(mutex_);
    current_pass_idx_ = 0;
    return std::max<size_t>(1, frame_passes_.size());
}

void StreamsManager::begin_render_pass(size_t pass_index) {
    std::lock_guard<std::mutex> lk(mutex_);
    current_pass_idx_ = pass_index;
    if (pass_index < frame_passes_.size()) {
        auto& pass = frame_passes_[pass_index];
        for (const auto& st : pass.streams) {
            for (const auto& cmd : st.before_commands) console::exec_engine_cmd(cmd.c_str());
        }
        scene_filter_set_pass_settings(&pass.pass_settings);
    } else {
        scene_filter_set_pass_settings(nullptr);
    }
}

void StreamsManager::end_render_pass(size_t pass_index) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (pass_index < frame_passes_.size()) {
        for (const auto& st : frame_passes_[pass_index].streams) {
            for (const auto& cmd : st.after_commands) console::exec_engine_cmd(cmd.c_str());
        }
    }
    scene_filter_set_pass_settings(nullptr);
}

void StreamsManager::finish_frame() {
    // .cam export is written once per frame directly in CViewRender::MakeMatrices (main.cpp)
    // after all camera overrides (mirv_input, mirv_campath, mirv_camio, mirv_fov).
}

bool StreamsManager::on_vulkan_present(VkDevice device, VkPhysicalDevice phys_dev,
                                       VkQueue queue, uint32_t queue_family,
                                       VkImage swapchain_image, VkFormat swapchain_format,
                                       uint32_t width, uint32_t height,
                                       VkImage main_depth_image, VkFormat main_depth_format) {
    std::lock_guard<std::mutex> lk(mutex_);

    const bool is_bgra = (swapchain_format == VK_FORMAT_B8G8R8A8_UNORM ||
                          swapchain_format == VK_FORMAT_B8G8R8A8_SRGB);

    // 1. If campath drawing is enabled (and not recording), render 3D campath overlay onto swapchain
    if (!recording_.load(std::memory_order_acquire) && g_campath_draw.enabled && frame_passes_.empty()) {
        std::vector<uint8_t> raw;
        if (readback_vk_image(device, phys_dev, queue, queue_family,
                              swapchain_image, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, width, height, 4, raw)) {
            g_campath_drawer.draw_overlay(raw.data(), static_cast<int>(width), static_cast<int>(height),
                                          static_cast<size_t>(width) * 4, is_bgra,
                                          g_last_camera, g_mirv_time.get_time());
            upload_vk_image(device, phys_dev, queue, queue_family,
                            swapchain_image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                            width, height, raw.data(), raw.size());
        }
        return true;
    }

    if (frame_passes_.empty() || current_pass_idx_ >= frame_passes_.size()) {
        return true;
    }

    auto& pass = frame_passes_[current_pass_idx_];
    const bool is_last_pass = (current_pass_idx_ + 1 >= frame_passes_.size());

    // Capture color buffer if any stream in this pass needs color
    std::shared_ptr<ImageBuffer> color_frame;
    bool need_color = false;
    bool need_depth = false;
    for (const auto& s : pass.streams) {
        if (s.is_depth()) need_depth = true;
        else need_color = true;
    }

    // Log first captured frame diagnostics once per recording session
    static std::atomic<bool> s_logged_first_frame{false};
    bool log_this = !s_logged_first_frame.exchange(true);
    if (log_this) {
        console::log_info("First capture frame: %ux%u fmt=%d need_color=%d need_depth=%d depth_img=%p depth_fmt=%d\n",
                          width, height, static_cast<int>(swapchain_format),
                          need_color ? 1 : 0, need_depth ? 1 : 0,
                          reinterpret_cast<void*>(main_depth_image), static_cast<int>(main_depth_format));
    }

    if (need_color) {
        std::vector<uint8_t> raw;
        if (readback_vk_image(device, phys_dev, queue, queue_family,
                              swapchain_image, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, width, height, 4, raw)) {
            if (log_this) console::log_info("Color readback OK (%zu bytes)\n", raw.size());
            color_frame = std::make_shared<ImageBuffer>();
            color_frame->allocate(is_bgra ? ImageFormat::BGRA : ImageFormat::RGBA,
                                  static_cast<int>(width), static_cast<int>(height), ImageOrigin::TopLeft);
            color_frame->data = std::move(raw);
            if (pass.pass_settings.do_campath_draw && g_campath_draw.enabled) {
                g_campath_drawer.draw_overlay(color_frame->data.data(), static_cast<int>(width),
                                              static_cast<int>(height), color_frame->desc.pitch, is_bgra,
                                              g_last_camera, g_mirv_time.get_time());
            }
        } else if (log_this) {
            console::log_info("Color readback FAILED\n");
        }
    }

    // Capture depth buffer if any stream in this pass needs depth
    std::vector<float> raw_depth;
    if (need_depth && main_depth_image != VK_NULL_HANDLE) {
        std::vector<uint8_t> dbytes;
        size_t dbpp = (main_depth_format == VK_FORMAT_D16_UNORM) ? 2 : 4;
        if (readback_vk_image(device, phys_dev, queue, queue_family,
                              main_depth_image, VK_IMAGE_ASPECT_DEPTH_BIT,
                              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                              width, height, dbpp, dbytes)) {
            if (log_this) console::log_info("Depth readback OK (%zu bytes)\n", dbytes.size());
            size_t px = static_cast<size_t>(width) * static_cast<size_t>(height);
            raw_depth.resize(px);
            if (main_depth_format == VK_FORMAT_D16_UNORM) {
                const auto* u16 = reinterpret_cast<const uint16_t*>(dbytes.data());
                for (size_t i = 0; i < px; ++i) raw_depth[i] = u16[i] / 65535.0f;
            } else if (main_depth_format == VK_FORMAT_D24_UNORM_S8_UINT) {
                const auto* u32 = reinterpret_cast<const uint32_t*>(dbytes.data());
                for (size_t i = 0; i < px; ++i) raw_depth[i] = (u32[i] & 0x00FFFFFFu) / 16777215.0f;
            } else {
                std::memcpy(raw_depth.data(), dbytes.data(), px * sizeof(float));
            }
        }
    }

    // Feed outputs & handle live preview visualization
    for (size_t i = 0; i < pass.streams.size(); ++i) {
        const auto& st = pass.streams[i];
        std::shared_ptr<ImageBuffer> frame;
        if (st.is_depth() && !raw_depth.empty()) {
            frame = std::make_shared<ImageBuffer>();
            linearize_depth_buffer(raw_depth.data(), static_cast<int>(width), static_cast<int>(height),
                                   g_last_camera.near_z, g_last_camera.far_z, st, *frame);
            // If previewing a depth stream, blit depth visualization onto screen
            if (pass.is_preview && !st.is_exr_depth()) {
                upload_vk_image(device, phys_dev, queue, queue_family,
                                swapchain_image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                width, height, frame->data.data(), frame->data.size());
            }
        } else if (st.capture_type == StreamCaptureType::Alpha && color_frame) {
            frame = std::make_shared<ImageBuffer>();
            frame->allocate(ImageFormat::A, static_cast<int>(width), static_cast<int>(height), ImageOrigin::TopLeft);
            for (size_t p = 0; p < frame->data.size(); ++p) {
                frame->data[p] = color_frame->data[p * 4 + 3];
            }
        } else {
            frame = color_frame;
        }

        if (frame && i < pass.outputs.size() && pass.outputs[i]) {
            pass.outputs[i]->supply_frame(frame);
        }
    }

    return is_last_pass;
}

bool StreamsManager::init_output_path_values() {
    std::string rec_path = normalize_path(record_name_);
    while (rec_path.size() > 1 && rec_path.back() == '/') rec_path.pop_back();
    if (rec_path.empty()) rec_path = ".";

    path_values_ = OutputPathValues();
    path_values_.set_string(OPV_RecordPath, rec_path);
    path_values_.set_string(OPV_Take, take_name_);

    int tick = 0;
    if (!g_mirv_time.get_current_demo_tick(tick)) {
        tick = static_cast<int>(g_mirv_time.curtime_get() / g_mirv_time.interval_per_tick_get());
    }
    path_values_.set_number(OPV_Tick, tick);

    char tbuf[64];
    std::snprintf(tbuf, sizeof(tbuf), "%.3f", g_mirv_time.curtime_get());
    path_values_.set_string(OPV_Time, tbuf);

    std::string take_tmpl = path_values_.expand("{RECORD_PATH}/{TAKE}{TAKE_NUMBER:4}", OPV_TakeNumber);
    long long max_take = output_path_find_max_take_number(take_tmpl);
    path_values_.set_number(OPV_TakeNumber, max_take + 1);
    take_dir_ = path_values_.expand("{RECORD_PATH}/{TAKE}{TAKE_NUMBER:4}");
    return ensure_directories(take_dir_);
}

std::string StreamsManager::expand_record_path(const OutputPathSetting& setting) const {
    return path_values_.expand(setting.get());
}

bool StreamsManager::record_start(bool preview_only) {
    record_end(preview_only);
    std::lock_guard<std::mutex> lk(mutex_);

    if (!preview_only) {
        float host_fps = override_fps_ ? override_fps_val_ : console::get_convar_float("host_framerate", 0.0f);
        double fps = 0.0;
        if (host_fps >= 1.0f) fps = host_fps;
        else if (host_fps > 0.0f) fps = 1.0 / host_fps;

        if (fps <= 0.0) {
            console::warning("You probably forgot to set mirv_streams record fps or host_framerate to the FPS you want to record.\n");
            console::warning("Recording has failed.\n");
            return false;
        }
        start_fps_ = static_cast<float>(fps);

        if (!init_output_path_values()) {
            console::warning("Error: Failed to create output directory \"%s\".\n", record_name_.c_str());
            return false;
        }

        console::message("Starting recording ...\n");
        if (!worker_pool_) worker_pool_ = std::make_shared<WorkerPool>();
        recording_.store(true, std::memory_order_release);

        // Save and override engine ConVars for deterministic frame capture (1-to-1 with HLAE)
        if (override_fps_) {
            old_host_framerate_ = console::get_convar_float("host_framerate", 0.0f);
            saved_host_framerate_ = true;
            console::set_convar_float("host_framerate", override_fps_val_);
        }
        old_no_focus_sleep_ = console::get_convar_int("engine_no_focus_sleep", 50);
        console::set_convar_int("engine_no_focus_sleep", 0);
        old_always_render_ = console::get_convar_bool("r_always_render_all_windows", false);
        console::set_convar_bool("r_always_render_all_windows", true);
        old_wait_on_present_ = console::get_convar_bool("r_wait_on_present", false);
        console::set_convar_bool("r_wait_on_present", true);

        // 1-to-1 campath autosave
        if (campath_autosave_ && g_campath.size() > 0) {
            std::string cp_file = expand_record_path(campath_path_);
            if (!campath_save_copy(cp_file)) {
                console::warning("Error: Failed saving campath to \"%s\".\n", cp_file.c_str());
            } else {
                console::message("Saved campath to \"%s\".\n", cp_file.c_str());
            }
        }

        // 1-to-1 per-frame .cam export
        if (cam_export_) {
            std::string c_file = expand_record_path(cam_path_);
            g_mirv_camio.set_export(new CamExport(c_file));
            cam_export_used_ = true;
        }

        // Build active recording passes
        auto add_recording_stream = [&](const StreamSettings& st, const std::string& folder_name) {
            OutputPathValues pv = path_values_;
            pv.set_string(OPV_StreamName, folder_name);
            std::string stream_dir = take_dir_ + (folder_name.empty() ? "" : ("/" + folder_name));
            ensure_directories(stream_dir);
            pv.set_string(OPV_StreamPath, stream_dir);

            auto setting = st.recording_settings
                ? st.recording_settings
                : RecordingSettingsManager::instance().default_setting();
            auto out_stream = setting ? setting->create_stream(pv, start_fps_, worker_pool_) : nullptr;

            // Group identical default passes together into pass 0; separate customized passes
            bool merged = false;
            if (st.pass.is_default_pass() && !frame_passes_.empty() && frame_passes_[0].pass_settings.is_default_pass()) {
                frame_passes_[0].streams.push_back(st);
                frame_passes_[0].outputs.push_back(std::move(out_stream));
                frame_passes_[0].has_depth = frame_passes_[0].has_depth || st.is_depth();
                merged = true;
            }
            if (!merged) {
                ActivePass ap;
                ap.pass_settings = st.pass;
                ap.has_depth = st.is_depth();
                ap.is_preview = (!preview_name_.empty() && iequals(st.name, preview_name_.c_str()));
                ap.streams.push_back(st);
                ap.outputs.push_back(std::move(out_stream));
                frame_passes_.push_back(std::move(ap));
            }
        };

        if (screen_enabled_) {
            add_recording_stream(screen_stream_, "screen");
        }
        for (const auto& kv : streams_) {
            if (!kv.second.record) continue;
            add_recording_stream(kv.second, kv.second.name);
        }

        // If no explicit streams exist, auto-capture screen via default setting so recording always works!
        if (frame_passes_.empty()) {
            add_recording_stream(screen_stream_, "screen");
        }

        console::message("Recording to \"%s\" (%zu pass(es), %.2f fps).\n",
                         take_dir_.c_str(), frame_passes_.size(), start_fps_);

        // 1-to-1 WAV audio recording via startmovie + wav_redirect
        start_movie_wav_used_ = start_movie_wav_;
        if (start_movie_wav_used_) {
            std::string wav_dest = expand_record_path(wav_path_);
            wav_redirect_set_target(wav_dest);
            console::exec_engine_cmd("startmovie __afx_wav__ wav");
        }
    } else if (!preview_name_.empty()) {
        auto it = streams_.find(preview_name_);
        if (it != streams_.end()) {
            ActivePass ap;
            ap.pass_settings = it->second.pass;
            ap.is_preview = true;
            ap.has_depth = it->second.is_depth();
            ap.streams.push_back(it->second);
            frame_passes_.push_back(std::move(ap));
        }
    }
    return true;
}

void StreamsManager::record_end(bool preview_only) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!preview_only && recording_.load(std::memory_order_acquire)) {
        console::message("Finishing recording ...\n");
        if (start_movie_wav_used_) {
            console::exec_engine_cmd("endmovie");
            wav_redirect_clear();
            start_movie_wav_used_ = false;
        }
        if (cam_export_used_) {
            g_mirv_camio.set_export(nullptr);
            cam_export_used_ = false;
        }
        if (saved_host_framerate_) {
            console::set_convar_float("host_framerate", old_host_framerate_);
            saved_host_framerate_ = false;
        }
        console::set_convar_int("engine_no_focus_sleep", old_no_focus_sleep_);
        console::set_convar_bool("r_always_render_all_windows", old_always_render_);
        console::set_convar_bool("r_wait_on_present", old_wait_on_present_);
        recording_.store(false, std::memory_order_release);
    }

    for (auto& ap : frame_passes_) {
        for (auto& out : ap.outputs) {
            if (out) out->close();
        }
    }
    frame_passes_.clear();
    if (worker_pool_) worker_pool_->wait_idle();
    scene_filter_set_pass_settings(nullptr);
    if (!preview_only) console::message("done.\n");
}

void StreamsManager::shutdown() {
    record_end(false);
    release_vk_helpers();
    worker_pool_.reset();
}

// ===========================================================================
// mirv_streams Console Command Handlers (100% 1-to-1 with HLAE)
// ===========================================================================
void StreamsManager::console_add(const CommandArgs& args) {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 3) {
        const char* type = args.argv(1);
        const char* name = args.argv(2);
        if (!name || !*name) {
            console::warning("AFXERROR: Stream name must not be empty.\n");
            return;
        }
        std::lock_guard<std::mutex> lk(mutex_);
        if (streams_.count(name)) {
            console::warning("AFXERROR: There is already a stream named \"%s\".\n", name);
            return;
        }

        StreamSettings st;
        st.name = name;
        st.recording_settings = RecordingSettingsManager::instance().default_setting();

        if (iequals(type, "normal") || iequals(type, "baseFx")) {
            // Default settings
        } else if (iequals(type, "depth")) {
            st.capture_type = StreamCaptureType::DepthRgb;
            st.capture_point = StreamCapturePoint::BeforeUi;
        } else if (iequals(type, "depthWorld")) {
            st.capture_type = StreamCaptureType::DepthRgb;
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.particles_action = StreamObjectAction::NoDraw;
            st.pass.shells_action = StreamObjectAction::NoDraw;
            st.pass.first_person_legs_action = StreamObjectAction::NoDraw;
        } else if (iequals(type, "matteEntity")) {
            st.pass.world_action = StreamObjectAction::ZOnly;
            st.pass.sky_action = StreamObjectAction::NoDraw;
            st.pass.clear = {true, {0.0f, 1.0f, 0.0f, 1.0f}};
        } else if (iequals(type, "matteWorld")) {
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.first_person_legs_action = StreamObjectAction::NoDraw;
        } else if (iequals(type, "alphaEntity")) {
            st.capture_type = StreamCaptureType::Alpha;
            st.pass.world_action = StreamObjectAction::ZOnly;
            st.pass.sky_action = StreamObjectAction::NoDraw;
            st.pass.clear = {true, {0.0f, 0.0f, 0.0f, 0.0f}};
        } else if (iequals(type, "alphaWorld")) {
            st.capture_type = StreamCaptureType::Alpha;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
        } else if (iequals(type, "hudWhite")) {
            st.pass.world_action = StreamObjectAction::NoDraw;
            st.pass.sky_action = StreamObjectAction::NoDraw;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.clear_before_ui = {true, {1.0f, 1.0f, 1.0f, 1.0f}};
        } else if (iequals(type, "hudBlack")) {
            st.pass.world_action = StreamObjectAction::NoDraw;
            st.pass.sky_action = StreamObjectAction::NoDraw;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.clear_before_ui = {true, {0.0f, 0.0f, 0.0f, 1.0f}};
        } else {
            console::warning("AFXERROR: Unknown stream template \"%s\".\n", type);
            return;
        }

        st.pass.sync_flags_from_actions();
        streams_[name] = std::move(st);
        return;
    }

    console::message(
        "%s normal <name> - Add a normal game stream.\n"
        "%s baseFx <name> - Add a customizable baseFx stream.\n"
        "%s depth <name> - Add a depth stream.\n"
        "%s depthWorld <name> - Add a world-only depth stream.\n"
        "%s matteEntity <name> - Add a greenscreen entity matte stream.\n"
        "%s matteWorld <name> - Add a world-only stream.\n"
        "%s alphaEntity <name> - Add an entity alpha mask stream.\n"
        "%s alphaWorld <name> - Add a world alpha mask stream.\n"
        "%s hudWhite <name> - Add HUD over white background stream.\n"
        "%s hudBlack <name> - Add HUD over black background stream.\n",
        arg0, arg0, arg0, arg0, arg0, arg0, arg0, arg0, arg0, arg0);
}

void StreamsManager::console_edit(const CommandArgs& args) {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc < 2) {
        console::message("%s <sUniqueStreamName> [...] - Edit stream with given name.\n", arg0);
        return;
    }

    const char* name = args.argv(1);
    auto it = streams_.find(name);
    if (it == streams_.end()) {
        console::warning("AFXERROR: No stream named \"%s\" exists.\n", name);
        return;
    }

    StreamSettings& st = it->second;
    bool update_preview = (!recording_.load() && iequals(preview_name_, name));

    if (argc >= 3) {
        const char* opt = args.argv(2);
        if (iequals(opt, "record")) {
            if (argc >= 4) { st.record = std::atoi(args.argv(3)) != 0; return; }
            console::message("%s %s record 0|1\nCurrent value: %d\n", arg0, name, st.record ? 1 : 0);
            return;
        } else if (iequals(opt, "settings")) {
            if (argc >= 4) {
                auto s = RecordingSettingsManager::instance().get_by_name(args.argv(3));
                if (!s) { console::warning("AFXERROR: No recording setting named %s.\n", args.argv(3)); return; }
                st.recording_settings = std::move(s);
                return;
            }
            console::message("%s %s settings <name>\nCurrent value: %s\n", arg0, name,
                             st.recording_settings ? st.recording_settings->name().c_str() : "(none)");
            return;
        } else if (iequals(opt, "capture")) {
            if (argc >= 4) {
                if (iequals(args.argv(3), "normal")) st.capture_point = StreamCapturePoint::Normal;
                else if (iequals(args.argv(3), "beforeUi")) st.capture_point = StreamCapturePoint::BeforeUi;
                else { console::warning("AFXERROR: Expected normal|beforeUi.\n"); return; }
                if (update_preview) record_start(true);
                return;
            }
            console::message("%s %s capture normal|beforeUi\nCurrent value: %s\n", arg0, name,
                             st.capture_point == StreamCapturePoint::BeforeUi ? "beforeUi" : "normal");
            return;
        } else if (iequals(opt, "captureType")) {
            if (argc >= 4) {
                const char* v = args.argv(3);
                if (iequals(v, "normal")) st.capture_type = StreamCaptureType::Normal;
                else if (iequals(v, "depth24")) st.capture_type = StreamCaptureType::Depth24;
                else if (iequals(v, "depth24ZIP")) st.capture_type = StreamCaptureType::Depth24ZIP;
                else if (iequals(v, "depthF")) st.capture_type = StreamCaptureType::DepthF;
                else if (iequals(v, "depthFZIP")) st.capture_type = StreamCaptureType::DepthFZIP;
                else if (iequals(v, "depthRgb")) st.capture_type = StreamCaptureType::DepthRgb;
                else if (iequals(v, "alpha")) st.capture_type = StreamCaptureType::Alpha;
                else { console::warning("AFXERROR: Invalid captureType %s.\n", v); return; }
                if (update_preview) record_start(true);
                return;
            }
            console::message("%s %s captureType normal|depth24|depth24ZIP|depthF|depthFZIP|depthRgb|alpha\n", arg0, name);
            return;
        } else if (iequals(opt, "depthMode")) {
            if (argc >= 4) {
                const char* v = args.argv(3);
                if (iequals(v, "inverse")) st.depth_mode = StreamDepthMode::Inverse;
                else if (iequals(v, "linear")) st.depth_mode = StreamDepthMode::Linear;
                else if (iequals(v, "logE") || iequals(v, "log")) st.depth_mode = StreamDepthMode::LogE;
                else if (iequals(v, "pyramidalLinear")) st.depth_mode = StreamDepthMode::PyramidalLinear;
                else if (iequals(v, "pyramidalLogE") || iequals(v, "pyramidalLog")) st.depth_mode = StreamDepthMode::PyramidalLogE;
                else { console::warning("AFXERROR: Invalid depthMode %s.\n", v); return; }
                if (update_preview) record_start(true);
                return;
            }
            console::message("%s %s depthMode inverse|linear|logE|pyramidalLinear|pyramidalLogE\n", arg0, name);
            return;
        } else if (iequals(opt, "depthChannels")) {
            if (argc >= 4) {
                const char* v = args.argv(3);
                if (iequals(v, "gray")) st.depth_channels = StreamDepthChannels::Gray;
                else if (iequals(v, "rgb")) st.depth_channels = StreamDepthChannels::Rgb;
                else if (iequals(v, "dithered")) st.depth_channels = StreamDepthChannels::Dithered;
                else { console::warning("AFXERROR: Invalid depthChannels %s.\n", v); return; }
                if (update_preview) record_start(true);
                return;
            }
            console::message("%s %s depthChannels gray|rgb|dithered\n", arg0, name);
            return;
        } else if (iequals(opt, "depthVal")) {
            if (argc >= 4) { st.depth_val = static_cast<float>(std::atof(args.argv(3))); if (update_preview) record_start(true); return; }
            console::message("%s %s depthVal <f>\nCurrent value: %f\n", arg0, name, st.depth_val);
            return;
        } else if (iequals(opt, "depthValMax")) {
            if (argc >= 4) { st.depth_val_max = static_cast<float>(std::atof(args.argv(3))); if (update_preview) record_start(true); return; }
            console::message("%s %s depthValMax <f>\nCurrent value: %f\n", arg0, name, st.depth_val_max);
            return;
        } else if (iequals(opt, "depthCompositeSmoke")) {
            if (argc >= 4) { st.depth_composite_smoke = std::atoi(args.argv(3)) != 0; return; }
            console::message("%s %s depthCompositeSmoke 0|1\nCurrent value: %d\n", arg0, name, st.depth_composite_smoke ? 1 : 0);
            return;
        } else if (iequals(opt, "autoForceFullResSmoke")) {
            if (argc >= 4) { st.auto_force_full_res_smoke = std::atoi(args.argv(3)) != 0; return; }
            console::message("%s %s autoForceFullResSmoke 0|1\nCurrent value: %d\n", arg0, name, st.auto_force_full_res_smoke ? 1 : 0);
            return;
        } else if (iequals(opt, "clear")) {
            if (argc == 4 && iequals(args.argv(3), "default")) {
                st.pass.clear.enabled = false;
                if (update_preview) record_start(true);
                return;
            } else if (argc >= 7) {
                st.pass.clear.enabled = true;
                st.pass.clear.rgba[0] = static_cast<float>(std::atof(args.argv(3)));
                st.pass.clear.rgba[1] = static_cast<float>(std::atof(args.argv(4)));
                st.pass.clear.rgba[2] = static_cast<float>(std::atof(args.argv(5)));
                st.pass.clear.rgba[3] = static_cast<float>(std::atof(args.argv(6)));
                if (update_preview) record_start(true);
                return;
            }
            console::message("%s %s clear default|(<fRed> <fGreen> <fBlue> <fAlpha>)\n", arg0, name);
            return;
        } else if (iequals(opt, "clearBeforeUI")) {
            if (argc == 4 && iequals(args.argv(3), "none")) {
                st.pass.clear_before_ui.enabled = false;
                if (update_preview) record_start(true);
                return;
            } else if (argc >= 7) {
                st.pass.clear_before_ui.enabled = true;
                st.pass.clear_before_ui.rgba[0] = static_cast<float>(std::atof(args.argv(3)));
                st.pass.clear_before_ui.rgba[1] = static_cast<float>(std::atof(args.argv(4)));
                st.pass.clear_before_ui.rgba[2] = static_cast<float>(std::atof(args.argv(5)));
                st.pass.clear_before_ui.rgba[3] = static_cast<float>(std::atof(args.argv(6)));
                if (update_preview) record_start(true);
                return;
            }
            console::message("%s %s clearBeforeUI none|(<fRed> <fGreen> <fBlue> <fAlpha>)\n", arg0, name);
            return;
        } else if (iequals(opt, "beforeCommands")) {
            SubCommandArgs sub(args, 3);
            edit_commands_subcmd(st.before_commands, sub);
            return;
        } else if (iequals(opt, "afterCommands")) {
            SubCommandArgs sub(args, 3);
            edit_commands_subcmd(st.after_commands, sub);
            return;
        } else if (iequals(opt, "actionFilter")) {
            SubCommandArgs sub(args, 3);
            auto copy = st.pass.action_filter
                ? std::make_shared<SceneActionFilterList>(*st.pass.action_filter)
                : std::make_shared<SceneActionFilterList>();
            if (copy->console(sub)) {
                st.pass.action_filter = std::move(copy);
                if (update_preview) record_start(true);
            }
            return;
        } else if (iequals(opt, "viewModelAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.view_model_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "particlesAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.particles_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "firstPersonLegsAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.first_person_legs_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "shellsAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.shells_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "weaponsAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.weapons_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "playersAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.players_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "worldAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.world_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "skyAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.sky_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "smokeAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.smoke_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "overlaysAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.overlays_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "scopeAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.scope_action, sub); st.pass.sync_flags_from_actions(); return; }
        else if (iequals(opt, "drawCampath")) {
            if (argc >= 4) { st.pass.do_campath_draw = std::atoi(args.argv(3)) != 0; return; }
            console::message("%s %s drawCampath 0|1\nCurrent value: %d\n", arg0, name, st.pass.do_campath_draw ? 1 : 0);
            return;
        }
    }

    console::message(
        "%s %s record | capture | settings | captureType | depthCompositeSmoke | depthVal | depthValMax | depthChannels | depthMode | clear | clearBeforeUI | autoForceFullResSmoke | beforeCommands | afterCommands | actionFilter | viewModelAction | particlesAction | firstPersonLegsAction | shellsAction | weaponsAction | playersAction | worldAction | skyAction | smokeAction | overlaysAction | scopeAction | drawCampath\n",
        arg0, name);
}

void StreamsManager::console_remove(const CommandArgs& args) {
    if (args.argc() < 2) {
        console::message("%s <sUniqueStreamName> - Remove stream with given name.\n", args.argv(0));
        return;
    }
    const char* name = args.argv(1);
    if (iequals(preview_name_, name)) console_preview_end();
    std::lock_guard<std::mutex> lk(mutex_);
    if (streams_.erase(name) == 0) {
        console::warning("AFXERROR: No stream named \"%s\" exists.\n", name);
    }
}

void StreamsManager::console_print() {
    std::lock_guard<std::mutex> lk(mutex_);
    console::message("============================================================\nname (recording preset)\n");
    if (!preview_name_.empty()) {
        auto it = streams_.find(preview_name_);
        if (it != streams_.end()) {
            console::message("\n[*] PREVIEWING\n%s (%s)\n", it->first.c_str(),
                             it->second.recording_settings ? it->second.recording_settings->name().c_str() : "");
        }
    }
    bool any_on = false;
    for (const auto& kv : streams_) {
        if (!kv.second.record) continue;
        if (!any_on) { console::message("\n[R] RECORD ON\n"); any_on = true; }
        console::message("%s (%s)\n", kv.first.c_str(),
                         kv.second.recording_settings ? kv.second.recording_settings->name().c_str() : "");
    }
    bool any_off = false;
    for (const auto& kv : streams_) {
        if (kv.second.record) continue;
        if (!any_off) { console::message("\n[-] RECORD OFF\n"); any_off = true; }
        console::message("%s (%s)\n", kv.first.c_str(),
                         kv.second.recording_settings ? kv.second.recording_settings->name().c_str() : "");
    }
    console::message("\n==== Total streams: %zu ====\n", streams_.size());
}

void StreamsManager::console_preview(const CommandArgs& args) {
    if (args.argc() < 2) {
        console::message("%s <sUniqueStreamName> - Preview stream or \"\" to end preview.\n", args.argv(0));
        return;
    }
    const char* name = args.argv(1);
    if (!*name) { console_preview_end(); return; }
    if (recording_.load()) {
        console::warning("AFXERROR: can not be changed during recording.\n");
        return;
    }
    if (!streams_.count(name)) {
        console::warning("AFXERROR: No stream named \"%s\" exists.\n", name);
        return;
    }
    preview_name_ = name;
    record_start(true);
}

void StreamsManager::console_preview_end() {
    if (recording_.load()) {
        console::warning("AFXERROR: can not be changed during recording.\n");
        return;
    }
    if (!preview_name_.empty()) {
        preview_name_.clear();
        record_end(true);
    }
}

void StreamsManager::console_record_screen(const CommandArgs& args) {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        const char* opt = args.argv(1);
        if (iequals(opt, "enabled")) {
            if (argc >= 3) { screen_enabled_ = std::atoi(args.argv(2)) != 0; return; }
            console::message("%s enabled 0|1\nCurrent value: %d\n", arg0, screen_enabled_ ? 1 : 0);
            return;
        } else if (iequals(opt, "settings")) {
            if (argc >= 3) {
                auto s = RecordingSettingsManager::instance().get_by_name(args.argv(2));
                if (!s) { console::warning("AFXERROR: No setting named %s.\n", args.argv(2)); return; }
                screen_stream_.recording_settings = std::move(s);
                return;
            }
            console::message("%s settings <name>\nCurrent value: %s\n", arg0,
                             screen_stream_.recording_settings ? screen_stream_.recording_settings->name().c_str() : "(none)");
            return;
        }
    }
    console::message("%s enabled 0|1\n%s settings <name>\n", arg0, arg0);
}

void StreamsManager::console_picker(const CommandArgs& args) {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        const char* cmd1 = args.argv(1);
        if (iequals(cmd1, "pickEntity")) { g_ent_mat_picker.pick(true, true); return; }
        if (iequals(cmd1, "pickMaterial")) { g_ent_mat_picker.pick(false, true); return; }
        if (iequals(cmd1, "visible") || iequals(cmd1, "yes")) { g_ent_mat_picker.pick(true, true); return; }
        if (iequals(cmd1, "hidden") || iequals(cmd1, "no")) { g_ent_mat_picker.pick(true, false); return; }
        if (iequals(cmd1, "print")) { g_ent_mat_picker.print(); return; }
        if (iequals(cmd1, "stop")) { g_ent_mat_picker.stop(); return; }
    }
    console::message(
        "%s pickEntity - Pick visible entity (binary search).\n"
        "%s pickMaterial - Pick visible material (binary search).\n"
        "%s visible|hidden - Narrow selection based on visibility.\n"
        "%s print - Print remaining candidates.\n"
        "%s stop - Stop picker.\n",
        arg0, arg0, arg0, arg0, arg0);
}

// ===========================================================================
// mirv_streams CON_COMMAND — 100% 1-to-1 with AfxHookSource2
// ===========================================================================
HINAWW_CON_COMMAND(mirv_streams, "Access to streams system.") {
    const int argc = args.argc();
    auto& mgr = StreamsManager::instance();

    if (argc >= 2) {
        const char* cmd1 = args.argv(1);
        if (iequals(cmd1, "add")) { SubCommandArgs sub(args, 2); mgr.console_add(sub); return; }
        if (iequals(cmd1, "edit")) { SubCommandArgs sub(args, 2); mgr.console_edit(sub); return; }
        if (iequals(cmd1, "remove")) { SubCommandArgs sub(args, 2); mgr.console_remove(sub); return; }
        if (iequals(cmd1, "print")) { mgr.console_print(); return; }
        if (iequals(cmd1, "preview")) { SubCommandArgs sub(args, 2); mgr.console_preview(sub); return; }
        if (iequals(cmd1, "previewEnd")) { mgr.console_preview_end(); return; }
        if (iequals(cmd1, "picker")) { SubCommandArgs sub(args, 2); mgr.console_picker(sub); return; }
        if (iequals(cmd1, "settings")) { SubCommandArgs sub(args, 2); RecordingSettingsManager::instance().console(sub); return; }
        if (iequals(cmd1, "record")) {
            if (argc >= 3) {
                const char* cmd2 = args.argv(2);
                if (iequals(cmd2, "name")) {
                    if (argc >= 4) { mgr.set_record_name(args.argv(3)); return; }
                    console::message("mirv_streams record name <name> - Set record path ({RECORD_PATH}).\nCurrent value: %s.\n",
                                     mgr.record_name().c_str());
                    return;
                } else if (iequals(cmd2, "take")) {
                    if (argc >= 4) { mgr.set_take(args.argv(3)); return; }
                    console::message("mirv_streams record take <name> - Set take name ({TAKE}).\nCurrent value: %s.\n",
                                     mgr.take().c_str());
                    return;
                } else if (iequals(cmd2, "start")) {
                    mgr.record_start(false);
                    return;
                } else if (iequals(cmd2, "end")) {
                    mgr.record_end(false);
                    if (mgr.has_preview()) mgr.record_start(true);
                    return;
                } else if (iequals(cmd2, "format")) {
                    if (argc >= 4) {
                        if (iequals(args.argv(3), "bmp")) mgr.set_format_bmp(true);
                        else if (iequals(args.argv(3), "tga")) mgr.set_format_bmp(false);
                        else console::warning("Error: Invalid format %s.\n", args.argv(3));
                        return;
                    }
                    console::message("mirv_streams record format tga|bmp\nCurrent value: %s.\n",
                                     mgr.format_bmp() ? "bmp" : "tga");
                    return;
                } else if (iequals(cmd2, "screen")) {
                    SubCommandArgs sub(args, 3);
                    mgr.console_record_screen(sub);
                    return;
                } else if (iequals(cmd2, "startMovieWav")) {
                    if (argc >= 4) { mgr.set_start_movie_wav(std::atoi(args.argv(3)) != 0); return; }
                    console::message("mirv_streams record startMovieWav 0|1\nCurrent value: %d.\n",
                                     mgr.start_movie_wav() ? 1 : 0);
                    return;
                } else if (iequals(cmd2, "startMovieWavPath")) {
                    SubCommandArgs sub(args, 3);
                    mgr.wav_path().console(sub, "WAV audio output file.");
                    return;
                } else if (iequals(cmd2, "fps")) {
                    if (argc >= 4) {
                        if (iequals(args.argv(3), "default")) { mgr.set_override_fps(false); return; }
                        if (!string_is_alphas(args.argv(3))) {
                            mgr.set_override_fps(true, static_cast<float>(std::atof(args.argv(3))));
                            return;
                        }
                    }
                    console::message("mirv_streams record fps default|<fValue>\nCurrent value: %s\n",
                                     mgr.override_fps() ? std::to_string(mgr.override_fps_val()).c_str() : "default");
                    return;
                } else if (iequals(cmd2, "campath")) {
                    if (argc >= 4) {
                        const char* cmd3 = args.argv(3);
                        if (iequals(cmd3, "enabled")) {
                            if (argc >= 5) { mgr.set_campath_autosave(std::atoi(args.argv(4)) != 0); return; }
                            console::message("mirv_streams record campath enabled 0|1\nCurrent value: %i\n",
                                             mgr.campath_autosave() ? 1 : 0);
                            return;
                        } else if (iequals(cmd3, "path")) {
                            SubCommandArgs sub(args, 4);
                            mgr.campath_path().console(sub, "Campath output file.");
                            return;
                        }
                    }
                    console::message("mirv_streams record campath enabled [...]\nmirv_streams record campath path [...]\n");
                    return;
                } else if (iequals(cmd2, "cam")) {
                    if (argc >= 4) {
                        const char* cmd3 = args.argv(3);
                        if (iequals(cmd3, "enabled")) {
                            if (argc >= 5) { mgr.set_cam_export(std::atoi(args.argv(4)) != 0); return; }
                            console::message("mirv_streams record cam enabled 0|1\nCurrent value: %i\n",
                                             mgr.cam_export() ? 1 : 0);
                            return;
                        } else if (iequals(cmd3, "path")) {
                            SubCommandArgs sub(args, 4);
                            mgr.cam_path().console(sub, "Camera motion data output file.");
                            return;
                        }
                    }
                    console::message("mirv_streams record cam enabled [...]\nmirv_streams record cam path [...]\n");
                    return;
                }
            }
            console::message(
                "mirv_streams record name [...] - Set/get record name.\n"
                "mirv_streams record take [...] - Set/get take name.\n"
                "mirv_streams record start - Begin recording.\n"
                "mirv_streams record end - End recording.\n"
                "mirv_streams record format [...] - Set/get file format.\n"
                "mirv_streams record fps [...] - Override recording FPS.\n"
                "mirv_streams record screen [...] - Screen stream capture.\n"
                "mirv_streams record startMovieWav [...] - WAV audio recording.\n"
                "mirv_streams record startMovieWavPath [...] - WAV audio output path.\n"
                "mirv_streams record cam [...] - Camera motion data (.cam) capture.\n"
                "mirv_streams record campath [...] - Save current campath XML.\n");
            return;
        }
    }

    console::message(
        "mirv_streams add [...] - Add a stream.\n"
        "mirv_streams edit [...] - Edit a stream.\n"
        "mirv_streams remove [...] - Remove a stream.\n"
        "mirv_streams print - Print current streams.\n"
        "mirv_streams preview [...] - Preview a stream.\n"
        "mirv_streams previewEnd - End stream preview.\n"
        "mirv_streams picker [...] - Pick a visible material / entity.\n"
        "mirv_streams record [...] - Recording control.\n"
        "mirv_streams settings [...] - Recording settings (including system ffmpeg presets).\n");
}

} // namespace hinaww
