#include "hook/vulkan_streams.h"
#include "hook/campath_drawer.h"
#include "hook/campath_shader_spv.h"
#include "hook/depth_shader_spv.h"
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
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>

namespace hinaww {

#ifndef HINAWW_UNIT_TEST
extern bool is_console_visible();
#else
inline bool is_console_visible() { return false; }
#endif

// ===========================================================================
// Depth Linearization — exact 1-to-1 port of shaders/afx_depth_ps_5_0.fxc
// ===========================================================================
void linearize_depth_buffer(const float* raw_depth, int width, int height,
                            float near_z, float far_z,
                            const StreamSettings& stream,
                            ImageBuffer& out_img,
                            float normal_near,
                            float normal_far) {
    const bool exr_out = stream.is_exr_depth();
    out_img.allocate(exr_out ? ImageFormat::ZFloat : ImageFormat::BGRA, width, height, ImageOrigin::TopLeft);

    const double c_z_near = (near_z > 0.01f) ? static_cast<double>(near_z) : 4.0;
    const double c_z_far = (far_z > c_z_near + 1.0) ? static_cast<double>(far_z) : 10000.0;
    const double c_normal_near = (normal_near >= 0.0f && normal_near < 0.99f)
                                     ? static_cast<double>(normal_near)
                                     : 0.0;
    const double c_normal_far = (normal_far > c_normal_near + 0.01 && normal_far <= 1.0f)
                                    ? static_cast<double>(normal_far)
                                    : 1.0;
    constexpr double kSkyBoxScale = 16.0;
    constexpr double c_sky_near = 2.0 * kSkyBoxScale;
    constexpr double c_sky_far = 1.732050807569 * 2.0 * 16384.0 * kSkyBoxScale;

    double c_out_near = static_cast<double>(stream.depth_val);
    double c_out_far = static_cast<double>(stream.depth_val_max);
    // Exact HLAE RenderSystemDX11Hooks.cpp:1560: (0, 0) defaults to [cZNear, cZFar]
    if (c_out_near == 0.0 && c_out_far == 0.0) {
        c_out_near = c_z_near;
        c_out_far = c_z_far;
    }
    const double out_span = c_out_far - c_out_near;
    const double inv_out_span = (std::abs(out_span) > 1e-9) ? (1.0 / out_span) : 0.0;

    // Precompute Inverse mode endpoints (exact afx_depth_ps_5_0.fxc:106-112)
    const double z_f1 = -c_z_far * c_z_near;
    const double z_xd = c_z_far - c_z_near;
    const double inv_out_near_z = std::max(1e-4, c_out_near);
    const double inv_out_far_z = std::max(1e-4, c_out_far);
    const double inv_out_near_d = (z_f1 / inv_out_near_z + c_z_far) / z_xd;
    const double inv_out_far_d = (z_f1 / inv_out_far_z + c_z_far) / z_xd;
    const double inv_out_d_span = inv_out_far_d - inv_out_near_d;

    // Precompute LogE denominator
    const double log_denom = (c_out_far >= c_out_near)
                                 ? std::log(std::max(1.0 + 1e-9, 1.0 + (c_out_far - c_out_near)))
                                 : std::log(std::max(1.0 + 1e-9, 1.0 + (c_out_near - c_out_far)));

    // Spherical correction factors for Linear / LogE modes (use exact CS2 ProjectionMatrix when available)
    double tan_half_h = 1.0;
    double tan_half_v = 1.0;
    if (g_last_camera.has_proj &&
        std::abs(g_last_camera.proj[0][0]) > 1e-4 &&
        std::abs(g_last_camera.proj[1][1]) > 1e-4) {
        tan_half_h = 1.0 / std::abs(g_last_camera.proj[0][0]);
        tan_half_v = 1.0 / std::abs(g_last_camera.proj[1][1]);
    } else {
        const double fov_rad = g_last_camera.fov * (M_PI / 180.0);
        const double aspect = (g_last_camera.aspect_ratio > 0.01)
                                  ? g_last_camera.aspect_ratio
                                  : (height > 0 ? static_cast<double>(width) / static_cast<double>(height)
                                                : (16.0 / 9.0));
        tan_half_h = (aspect / (4.0 / 3.0)) * std::tan(0.5 * fov_rad);
        tan_half_v = tan_half_h / aspect;
    }

    float* f_dst = exr_out ? reinterpret_cast<float*>(out_img.data.data()) : nullptr;
    uint8_t* b_dst = exr_out ? nullptr : out_img.data.data();

    auto frac = [](double v) { return v - std::floor(v); };

    for (int y = 0; y < height; ++y) {
        const double ndc_y = (1.0 - 2.0 * ((y + 0.5) / static_cast<double>(height))) * tan_half_v;
        for (int x = 0; x < width; ++x) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
            const double raw_d = static_cast<double>(raw_depth[idx]);

            // CS2 Source 2 uses normal-Z (0.0 = near, 1.0 = far) with optional
            // viewport depth split [cNormalNear, cNormalFar] for world and (cNormalFar, 1.0] for 3D skybox.
            double depth = 0.0;
            double z_view = c_z_far;
            if (c_normal_far < 0.999999 && c_normal_far < raw_d) {
                const double sky_d = (raw_d - c_normal_far) / (1.0 - c_normal_far);
                const double sky_denom = sky_d * (c_sky_far - c_sky_near) - c_sky_far;
                z_view = (sky_denom < -1e-9) ? ((-c_sky_far * c_sky_near) / sky_denom) : c_sky_far;
                depth = (z_f1 / std::max(1e-6, z_view) + c_z_far) / z_xd;
            } else {
                depth = (raw_d - c_normal_near) / (c_normal_far - c_normal_near);
                const double denom = depth * z_xd - c_z_far;
                z_view = (denom < -1e-9) ? (z_f1 / denom) : c_z_far;
            }

            double out_val = 0.0;
            switch (stream.depth_mode) {
                case StreamDepthMode::Inverse: {
                    out_val = (std::abs(inv_out_d_span) > 1e-12)
                                  ? ((depth - inv_out_near_d) / inv_out_d_span)
                                  : 0.0;
                    break;
                }
                case StreamDepthMode::PyramidalLinear: {
                    out_val = (z_view - c_out_near) * inv_out_span;
                    break;
                }
                case StreamDepthMode::Linear: {
                    const double ndc_x = (2.0 * ((x + 0.5) / static_cast<double>(width)) - 1.0) * tan_half_h;
                    const double dist = z_view * std::sqrt(1.0 + ndc_x * ndc_x + ndc_y * ndc_y);
                    out_val = (dist - c_out_near) * inv_out_span;
                    break;
                }
                case StreamDepthMode::PyramidalLogE: {
                    if (c_out_far >= c_out_near) {
                        out_val = std::log(std::max(1e-6, 1.0 + z_view - c_out_near)) / log_denom;
                    } else {
                        out_val = 1.0 - std::log(std::max(1e-6, 1.0 + z_view - c_out_far)) / log_denom;
                    }
                    break;
                }
                case StreamDepthMode::LogE: {
                    const double ndc_x = (2.0 * ((x + 0.5) / static_cast<double>(width)) - 1.0) * tan_half_h;
                    const double dist = z_view * std::sqrt(1.0 + ndc_x * ndc_x + ndc_y * ndc_y);
                    if (c_out_far >= c_out_near) {
                        out_val = std::log(std::max(1e-6, 1.0 + dist - c_out_near)) / log_denom;
                    } else {
                        out_val = 1.0 - std::log(std::max(1e-6, 1.0 + dist - c_out_far)) / log_denom;
                    }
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
                const double c = std::clamp(out_val, 0.0, 1.0);
                uint8_t r = 0, g = 0, b = 0;
                if (stream.depth_channels == StreamDepthChannels::Rgb) {
                    // Exact 24-bit split RGB encoding from afx_depth_ps_5_0.fxc:154-160
                    constexpr double maxint24 = 16777215.0;
                    double cr = frac(c * (maxint24 / 256.0));
                    double cg = frac(c * (maxint24 / 65536.0));
                    double cb = frac(c * (maxint24 / 16777216.0));
                    cb -= cg / 256.0;
                    cg -= cr / 256.0;
                    cr *= 256.0 / 255.0;
                    cg *= 256.0 / 255.0;
                    cb *= 256.0 / 255.0;
                    r = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(cr * 255.0)), 0, 255));
                    g = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(cg * 255.0)), 0, 255));
                    b = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(cb * 255.0)), 0, 255));
                } else if (stream.depth_channels == StreamDepthChannels::Dithered) {
                    // Exact ReShade dither pattern from afx_depth_ps_5_0.fxc:177-181
                    const double grid_pos = frac(
                        (static_cast<double>(x) / static_cast<double>(width)) *
                            (static_cast<double>(width) * (1.0 / 16.0) + 0.25) +
                        (static_cast<double>(y) / static_cast<double>(height)) *
                            (static_cast<double>(height) * (10.0 / 36.0) + 0.25));
                    const double ds = 0.5 / 255.0;
                    const double shift = ds * (1.0 - 2.0 * grid_pos);
                    r = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround((c + shift) * 255.0)), 0, 255));
                    g = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround((c + shift) * 255.0)), 0, 255));
                    b = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround((c + shift) * 255.0)), 0, 255));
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
    PFN_vkCreateImageView create_image_view = nullptr;
    PFN_vkDestroyImageView destroy_image_view = nullptr;
    PFN_vkCreateRenderPass create_render_pass = nullptr;
    PFN_vkCreateRenderPass2 create_render_pass2 = nullptr;
    PFN_vkDestroyRenderPass destroy_render_pass = nullptr;
    PFN_vkCreateFramebuffer create_framebuffer = nullptr;
    PFN_vkDestroyFramebuffer destroy_framebuffer = nullptr;
    PFN_vkCmdBeginRenderPass cmd_begin_render_pass = nullptr;
    PFN_vkCmdBeginRenderPass2 cmd_begin_render_pass2 = nullptr;
    PFN_vkCmdEndRenderPass cmd_end_render_pass = nullptr;
    PFN_vkCmdEndRenderPass2 cmd_end_render_pass2 = nullptr;
    PFN_vkCmdBeginRendering cmd_begin_rendering = nullptr;
    PFN_vkCmdEndRendering cmd_end_rendering = nullptr;
    PFN_vkCmdSetViewport cmd_set_viewport = nullptr;
    PFN_vkCmdSetViewportWithCount cmd_set_viewport_with_count = nullptr;
    PFN_vkCmdClearColorImage cmd_clear_color_image = nullptr;
    PFN_vkCmdClearAttachments cmd_clear_attachments = nullptr;
    PFN_vkCmdClearDepthStencilImage cmd_clear_depth_stencil_image = nullptr;
    PFN_vkCmdResolveImage cmd_resolve_image = nullptr;
    PFN_vkCmdResolveImage2 cmd_resolve_image2 = nullptr;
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
    PFN_vkCmdPipelineBarrier2 cmd_pipeline_barrier2 = nullptr;
    PFN_vkCmdCopyImage cmd_copy_image = nullptr;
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
    PFN_vkGetImageMemoryRequirements get_image_mem_req = nullptr;
    PFN_vkAllocateMemory alloc_memory = nullptr;
    PFN_vkFreeMemory free_memory = nullptr;
    PFN_vkBindBufferMemory bind_buffer_mem = nullptr;
    PFN_vkBindImageMemory bind_image_mem = nullptr;
    PFN_vkMapMemory map_memory = nullptr;
    PFN_vkUnmapMemory unmap_memory = nullptr;
    PFN_vkInvalidateMappedMemoryRanges invalidate_mem = nullptr;
    PFN_vkFlushMappedMemoryRanges flush_mem = nullptr;

    // Zero-latency GPU depth preview pipeline functions
    PFN_vkCreateShaderModule create_shader_module = nullptr;
    PFN_vkDestroyShaderModule destroy_shader_module = nullptr;
    PFN_vkCreateSampler create_sampler = nullptr;
    PFN_vkDestroySampler destroy_sampler = nullptr;
    PFN_vkCreateDescriptorSetLayout create_desc_set_layout = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroy_desc_set_layout = nullptr;
    PFN_vkCreateDescriptorPool create_desc_pool = nullptr;
    PFN_vkDestroyDescriptorPool destroy_desc_pool = nullptr;
    PFN_vkAllocateDescriptorSets alloc_desc_sets = nullptr;
    PFN_vkFreeDescriptorSets free_desc_sets = nullptr;
    PFN_vkUpdateDescriptorSets update_desc_sets = nullptr;
    PFN_vkCreatePipelineLayout create_pipeline_layout = nullptr;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout = nullptr;
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines = nullptr;
    PFN_vkDestroyPipeline destroy_pipeline = nullptr;
    PFN_vkCmdBindPipeline cmd_bind_pipeline = nullptr;
    PFN_vkCmdBindDescriptorSets cmd_bind_desc_sets = nullptr;
    PFN_vkCmdBindVertexBuffers cmd_bind_vertex_buffers = nullptr;
    PFN_vkCmdPushConstants cmd_push_constants = nullptr;
    PFN_vkCmdSetScissor cmd_set_scissor = nullptr;

    // Cached GPU resources for fullscreen depth preview (rendered before Panorama UI)
    struct DepthSampleBinding {
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
    };
    struct DepthGpuState {
        bool init_attempted = false;
        bool ready = false;
        VkShaderModule vert_mod = VK_NULL_HANDLE;
        VkShaderModule frag_mod = VK_NULL_HANDLE;
        VkShaderModule frag_ms_mod = VK_NULL_HANDLE;
        VkShaderModule frag_resolve_ms_mod = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout desc_layout = VK_NULL_HANDLE;
        VkDescriptorPool desc_pool = VK_NULL_HANDLE;
        VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
        std::unordered_map<uint64_t, VkPipeline> pipelines;
        std::unordered_map<VkImage, DepthSampleBinding> depth_bindings;
    } depth_gpu;

    // Cached GPU resources for zero-latency campath overlay (rendered before Panorama UI)
    struct CampathGpuState {
        static constexpr size_t kRingSlots = 4;
        static constexpr size_t kMaxVertsPerSlot = 16384; // 384 KB/slot
        bool init_attempted = false;
        bool ready = false;
        VkShaderModule vert_mod = VK_NULL_HANDLE;
        VkShaderModule frag_mod = VK_NULL_HANDLE;
        VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
        std::unordered_map<uint64_t, VkPipeline> pipelines;
        VkBuffer vbuf[kRingSlots]{};
        VkDeviceMemory vmem[kRingSlots]{};
        CampathVertex* vmapped[kRingSlots]{};
        size_t ring_idx = 0;
    } campath_gpu;
};

enum class DepthShaderKind : uint32_t {
    Sample1x = 0,
    SampleMs = 1,
    ResolveMinMs = 2,
};

struct DepthPreviewPushConstants {
    float near_z;
    float far_z;
    float normal_near;
    float normal_far;
    float out_near;
    float out_far;
    float tan_half_h;
    float tan_half_v;
    float width;
    float height;
    int32_t depth_mode;
    int32_t depth_channels;
    int32_t is_srgb;
    int32_t sample_count;
    int32_t pad1;
    int32_t pad2;
};
static_assert(sizeof(DepthPreviewPushConstants) == 64, "DepthPreviewPushConstants must be 64 bytes");

struct SwapchainInfo {
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<VkImage> images;
};

struct ImageInfo {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageUsageFlags usage = 0;
    bool is_depth = false;
};

struct ImageViewInfo {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = 0;
};

struct RenderPassAttInfo {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkAttachmentLoadOp load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkImageLayout initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout final_layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct RenderPassInfo {
    std::vector<RenderPassAttInfo> attachments;
    int depth_att_idx = -1;
};

struct FramebufferInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<VkImageView> views;
};

bool is_vk_debug_enabled() {
    static int cached = -1;
    if (cached < 0) {
        const char* e = std::getenv(kEnvDebug);
        cached = (e && std::strcmp(e, "1") == 0) ? 1 : 0;
    }
    return cached == 1;
}

std::mutex g_vk_mutex;
VkInstance g_last_instance = VK_NULL_HANDLE;
PFN_vkGetInstanceProcAddr g_real_gipa = nullptr;
PFN_vkGetDeviceProcAddr g_real_gdpa = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties g_real_get_phys_mem_props = nullptr;
PFN_vkCreateDevice g_real_create_device = nullptr;

// Lock-free cached device dispatch pointers for high-frequency Vulkan draw/state hooks
std::atomic<PFN_vkCmdDraw> g_pfn_cmd_draw{nullptr};
std::atomic<PFN_vkCmdDrawIndexed> g_pfn_cmd_draw_indexed{nullptr};
std::atomic<PFN_vkCmdSetViewport> g_pfn_cmd_set_viewport{nullptr};
std::atomic<PFN_vkCmdSetViewportWithCount> g_pfn_cmd_set_viewport_with_count{nullptr};
std::atomic<PFN_vkCmdClearColorImage> g_pfn_cmd_clear_color_image{nullptr};
std::atomic<PFN_vkCmdClearAttachments> g_pfn_cmd_clear_attachments{nullptr};
std::atomic<PFN_vkCmdResolveImage> g_pfn_cmd_resolve_image{nullptr};
std::atomic<PFN_vkCmdBeginRenderPass> g_pfn_cmd_begin_render_pass{nullptr};
std::atomic<PFN_vkCmdBeginRenderPass2> g_pfn_cmd_begin_render_pass2{nullptr};
std::atomic<PFN_vkCmdPipelineBarrier> g_pfn_cmd_pipeline_barrier{nullptr};
std::atomic<PFN_vkCmdPipelineBarrier2> g_pfn_cmd_pipeline_barrier2{nullptr};

// Lock-free layout & aspect tracking for active 3D scene depth images (updated on vkCmdPipelineBarrier/2)
std::atomic<uint64_t> g_tracked_msaa_handle{0};
std::atomic<int> g_tracked_msaa_layout{static_cast<int>(VK_IMAGE_LAYOUT_UNDEFINED)};
std::atomic<uint32_t> g_tracked_msaa_aspect{0};
std::atomic<uint64_t> g_tracked_1x_handle{0};
std::atomic<int> g_tracked_1x_layout{static_cast<int>(VK_IMAGE_LAYOUT_UNDEFINED)};
std::atomic<uint32_t> g_tracked_1x_aspect{0};

PFN_vkVoidFunction VKAPI_CALL my_vkGetDeviceProcAddr(VkDevice device, const char* name) {
    return hook_vkGetDeviceProcAddr(device, name, g_real_gdpa);
}

struct TrackedDepth {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    int priority = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageAspectFlags aspect = 0;
};

struct SnapshotImage {
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
    VkImageUsageFlags usage = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};

struct PassConfig {
    RenderPassSettings pass_settings;
    bool need_before_ui = false;
    bool need_after_ui = false;
    bool need_depth = false;
    bool preview_depth_gpu = false;
    StreamDepthMode preview_depth_mode = StreamDepthMode::PyramidalLinear;
    StreamDepthChannels preview_depth_channels = StreamDepthChannels::Dithered;
    float preview_depth_val = 4096.0f;
    float preview_depth_val_max = 0.0f;
};

struct PassSnapshots {
    SnapshotImage before_ui;
    SnapshotImage after_ui;
    SnapshotImage depth;
    bool captured_before_ui = false;
    bool before_ui_ready = false;
    bool after_ui_ready = false;
    bool captured_depth = false;
    bool depth_ready = false;
    bool cleared_before_ui = false;
    bool gpu_depth_preview_done = false;
};

struct EndSdrSnapJob {
    int pass_idx = -1;
    VkImage src_img = VK_NULL_HANDLE;
    uint32_t w = 0;
    uint32_t h = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkImage dst_img = VK_NULL_HANDLE;
    bool is_before_ui = false;
};

struct EndDepthPreviewJob {
    bool valid = false;
    bool is_resolve_snapshot = false;
    int pass_idx = -1;
    VkImage target_img = VK_NULL_HANDLE;
    VkImageView target_view = VK_NULL_HANDLE;
    VkImageLayout target_old_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkImageLayout target_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkImageLayout target_final_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t target_w = 0;
    uint32_t target_h = 0;
    VkImage depth_img = VK_NULL_HANDLE;
    VkFormat depth_fmt = VK_FORMAT_UNDEFINED;
    VkImageLayout depth_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    VkImageAspectFlags depth_aspect = 0;
    VkSampleCountFlagBits depth_samples = VK_SAMPLE_COUNT_1_BIT;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkDescriptorSet desc_set = VK_NULL_HANDLE;
    DepthPreviewPushConstants pc{};
};

struct EndCampathJob {
    bool valid = false;
    VkImage target_img = VK_NULL_HANDLE;
    VkImageView target_view = VK_NULL_HANDLE;
    VkImageLayout target_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t target_w = 0;
    uint32_t target_h = 0;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkBuffer vbuf = VK_NULL_HANDLE;
    uint32_t vert_count = 0;
    int32_t is_srgb = 0;
};

std::unordered_map<VkDevice, DeviceState> g_devices;
std::unordered_map<VkQueue, VkDevice> g_queue_to_device;
std::unordered_map<VkSwapchainKHR, SwapchainInfo> g_swapchains;
std::unordered_map<VkImage, ImageInfo> g_images;
std::unordered_map<VkImage, ImageInfo> g_depth_images;
std::unordered_map<VkImageView, ImageViewInfo> g_image_views;
std::unordered_map<VkRenderPass, RenderPassInfo> g_render_passes;
std::unordered_map<VkFramebuffer, FramebufferInfo> g_framebuffers;
std::unordered_map<VkCommandBuffer, bool> g_cmd_in_main_hdr;
std::unordered_map<VkCommandBuffer, EndSdrSnapJob> g_cmd_end_sdr;
std::unordered_map<VkCommandBuffer, EndDepthPreviewJob> g_cmd_end_depth_preview;
std::unordered_map<VkCommandBuffer, EndCampathJob> g_cmd_end_campath;
bool g_gpu_depth_preview_logged = false;
bool g_gpu_depth_resolve_logged = false;
bool g_gpu_campath_logged = false;
bool g_gpu_campath_drawn_since_present = false;
VkImage g_last_main_depth = VK_NULL_HANDLE;
VkFormat g_last_main_depth_format = VK_FORMAT_UNDEFINED;
TrackedDepth g_tracked_depth;
TrackedDepth g_tracked_msaa_depth;
bool g_frame_used_msaa_depth = false;
bool g_last_frame_used_msaa_depth = false;
std::vector<PassConfig> g_pass_configs;
std::vector<PassSnapshots> g_pass_snaps;
std::vector<SnapshotImage> g_retired_snaps;
float g_main_viewport_min_depth = 0.0f;
float g_main_viewport_max_depth = 1.0f;
bool g_has_split_viewport = false;
bool g_main_viewport_logged = false;
std::atomic<int> g_debug_frame_budget{0};
std::atomic<int> g_level_init_gen{0};
std::atomic<int> g_engine_active_pass_idx{-1};
thread_local FrameCameraTag g_tls_vk_frame_tag{};
std::mutex g_stream_tag_mutex;
struct TaggedStreamEntry {
    FrameCameraTag tag{};
};
CameraState g_engine_cam_snap{};
double g_engine_cam_time = 0.0;
bool g_engine_has_cam = false;
uint64_t g_engine_cam_frame_id = 0;
CameraState g_render_last_cam{};
double g_render_last_time = 0.0;
bool g_render_has_cam = false;
uint64_t g_last_gpu_campath_frame_id = 0;
std::unordered_map<void*, TaggedStreamEntry> g_stream_to_tag;

DeviceState* find_device(VkDevice dev) {
    auto it = g_devices.find(dev);
    return it != g_devices.end() ? &it->second : nullptr;
}

uint32_t find_memory_type(VkPhysicalDevice phys, uint32_t type_filter, VkMemoryPropertyFlags props) {
    if (!g_real_get_phys_mem_props) return UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mp{};
    g_real_get_phys_mem_props(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((type_filter & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

void remove_depth_binding_locked(DeviceState& ds, VkImage image) {
    auto bit = ds.depth_gpu.depth_bindings.find(image);
    if (bit == ds.depth_gpu.depth_bindings.end()) return;
    if (bit->second.set && ds.free_desc_sets && ds.depth_gpu.desc_pool) {
        ds.free_desc_sets(ds.device, ds.depth_gpu.desc_pool, 1, &bit->second.set);
    }
    if (bit->second.view && ds.destroy_image_view) {
        ds.destroy_image_view(ds.device, bit->second.view, nullptr);
    }
    ds.depth_gpu.depth_bindings.erase(bit);
}

bool is_depth_format(VkFormat fmt);

bool ensure_snapshot_image_locked(DeviceState& ds, SnapshotImage& snap,
                                  VkFormat fmt, uint32_t w, uint32_t h,
                                  VkImageUsageFlags extra_usage = 0,
                                  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT) {
    if (w == 0 || h == 0 || fmt == VK_FORMAT_UNDEFINED) return false;
    if (snap.image != VK_NULL_HANDLE && snap.device == ds.device &&
        snap.format == fmt && snap.width == w && snap.height == h &&
        snap.samples == samples &&
        (extra_usage == 0 || (snap.usage & extra_usage) == extra_usage)) {
        return true;
    }
    if (snap.image != VK_NULL_HANDLE) {
        g_retired_snaps.push_back(snap);
        snap = SnapshotImage{};
    }
    if (!ds.create_image || !ds.get_image_mem_req || !ds.alloc_memory || !ds.bind_image_mem) {
        return false;
    }
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    const VkImageUsageFlags base_usage =
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        ((samples != VK_SAMPLE_COUNT_1_BIT && is_depth_format(fmt))
             ? static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
             : static_cast<VkImageUsageFlags>(0));
    ici.usage = base_usage | extra_usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage img = VK_NULL_HANDLE;
    if (ds.create_image(ds.device, &ici, nullptr, &img) != VK_SUCCESS || img == VK_NULL_HANDLE) {
        if (extra_usage == 0) return false;
        ici.usage = base_usage;
        if (ds.create_image(ds.device, &ici, nullptr, &img) != VK_SUCCESS || img == VK_NULL_HANDLE) {
            return false;
        }
    }
    VkMemoryRequirements mr{};
    ds.get_image_mem_req(ds.device, img, &mr);
    uint32_t mem_idx = find_memory_type(ds.phys_dev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_idx == UINT32_MAX) {
        mem_idx = find_memory_type(ds.phys_dev, mr.memoryTypeBits, 0);
    }
    if (mem_idx == UINT32_MAX) {
        if (ds.destroy_image) ds.destroy_image(ds.device, img, nullptr);
        return false;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_idx;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (ds.alloc_memory(ds.device, &mai, nullptr, &mem) != VK_SUCCESS || mem == VK_NULL_HANDLE) {
        if (ds.destroy_image) ds.destroy_image(ds.device, img, nullptr);
        return false;
    }
    if (ds.bind_image_mem(ds.device, img, mem, 0) != VK_SUCCESS) {
        if (ds.free_memory) ds.free_memory(ds.device, mem, nullptr);
        if (ds.destroy_image) ds.destroy_image(ds.device, img, nullptr);
        return false;
    }
    VkImageView view = VK_NULL_HANDLE;
    if ((ici.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0 && ds.create_image_view) {
        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (ds.create_image_view(ds.device, &ivci, nullptr, &view) != VK_SUCCESS) {
            view = VK_NULL_HANDLE;
        }
    }
    snap = {ds.device, img, mem, view, fmt, w, h, ici.usage, samples};
    return true;
}

void destroy_snapshot_images_locked(VkDevice dev) {
    auto free_one = [&](SnapshotImage& s) {
        if (s.image == VK_NULL_HANDLE && s.mem == VK_NULL_HANDLE && s.view == VK_NULL_HANDLE) return;
        if (dev != VK_NULL_HANDLE && s.device != dev) return;
        if (auto* ds = find_device(s.device)) {
            if (s.image) remove_depth_binding_locked(*ds, s.image);
            if (s.view && ds->destroy_image_view) ds->destroy_image_view(s.device, s.view, nullptr);
            if (s.image && ds->destroy_image) ds->destroy_image(s.device, s.image, nullptr);
            if (s.mem && ds->free_memory) ds->free_memory(s.device, s.mem, nullptr);
        }
        s = SnapshotImage{};
    };
    for (auto& ps : g_pass_snaps) {
        free_one(ps.before_ui);
        free_one(ps.after_ui);
        free_one(ps.depth);
        ps.captured_before_ui = false;
        ps.before_ui_ready = false;
        ps.after_ui_ready = false;
        ps.captured_depth = false;
        ps.depth_ready = false;
        ps.cleared_before_ui = false;
        ps.gpu_depth_preview_done = false;
    }
    for (auto& r : g_retired_snaps) free_one(r);
    g_retired_snaps.clear();
}

void reset_pass_frame_flags_locked() {
    for (auto& ps : g_pass_snaps) {
        ps.captured_before_ui = false;
        ps.before_ui_ready = false;
        ps.after_ui_ready = false;
        ps.captured_depth = false;
        ps.depth_ready = false;
        ps.cleared_before_ui = false;
        ps.gpu_depth_preview_done = false;
    }
}

bool ensure_depth_gpu_ready_locked(DeviceState& ds) {
    auto& g = ds.depth_gpu;
    if (g.ready) return true;
    if (g.init_attempted) return false;
    g.init_attempted = true;

    if (!ds.create_shader_module || !ds.create_sampler || !ds.create_desc_set_layout ||
        !ds.create_desc_pool || !ds.alloc_desc_sets || !ds.update_desc_sets ||
        !ds.create_pipeline_layout || !ds.create_graphics_pipelines ||
        !ds.cmd_begin_rendering || !ds.cmd_end_rendering || !ds.cmd_pipeline_barrier ||
        !ds.cmd_bind_pipeline || !ds.cmd_bind_desc_sets || !ds.cmd_push_constants ||
        !ds.cmd_set_viewport || !ds.cmd_set_scissor || !ds.cmd_draw || !ds.create_image_view) {
        console::log_info("GPU depth preview unavailable: missing Vulkan device function pointers\n");
        return false;
    }

    VkShaderModuleCreateInfo vci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    vci.codeSize = sizeof(vk_spv::kDepthPreviewVert);
    vci.pCode = vk_spv::kDepthPreviewVert;
    if (VkResult r = ds.create_shader_module(ds.device, &vci, nullptr, &g.vert_mod); r != VK_SUCCESS) {
        console::log_info("GPU depth preview init failed: create_shader_module(vert) err=%d\n", static_cast<int>(r));
        return false;
    }

    VkShaderModuleCreateInfo fci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fci.codeSize = sizeof(vk_spv::kDepthPreviewFrag);
    fci.pCode = vk_spv::kDepthPreviewFrag;
    if (VkResult r = ds.create_shader_module(ds.device, &fci, nullptr, &g.frag_mod); r != VK_SUCCESS) {
        console::log_info("GPU depth preview init failed: create_shader_module(frag) err=%d\n", static_cast<int>(r));
        return false;
    }

    VkShaderModuleCreateInfo fmci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fmci.codeSize = sizeof(vk_spv::kDepthPreviewMsFrag);
    fmci.pCode = vk_spv::kDepthPreviewMsFrag;
    if (VkResult r = ds.create_shader_module(ds.device, &fmci, nullptr, &g.frag_ms_mod); r != VK_SUCCESS) {
        console::log_info("GPU depth preview init warning: create_shader_module(frag_ms) err=%d\n", static_cast<int>(r));
        g.frag_ms_mod = VK_NULL_HANDLE;
    }

    VkShaderModuleCreateInfo frci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    frci.codeSize = sizeof(vk_spv::kDepthResolveMinMsFrag);
    frci.pCode = vk_spv::kDepthResolveMinMsFrag;
    if (VkResult r = ds.create_shader_module(ds.device, &frci, nullptr, &g.frag_resolve_ms_mod); r != VK_SUCCESS) {
        console::log_info("GPU depth preview init warning: create_shader_module(frag_resolve_ms) err=%d\n", static_cast<int>(r));
        g.frag_resolve_ms_mod = VK_NULL_HANDLE;
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (VkResult r = ds.create_sampler(ds.device, &sci, nullptr, &g.sampler); r != VK_SUCCESS) {
        console::log_info("GPU depth preview init failed: create_sampler err=%d\n", static_cast<int>(r));
        return false;
    }

    VkDescriptorSetLayoutBinding bind{};
    bind.binding = 0;
    bind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bind.descriptorCount = 1;
    bind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 1;
    dslci.pBindings = &bind;
    if (VkResult r = ds.create_desc_set_layout(ds.device, &dslci, nullptr, &g.desc_layout); r != VK_SUCCESS) {
        console::log_info("GPU depth preview init failed: create_desc_set_layout err=%d\n", static_cast<int>(r));
        return false;
    }

    VkDescriptorPoolSize pool_sz{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpci.maxSets = 64;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &pool_sz;
    if (VkResult r = ds.create_desc_pool(ds.device, &dpci, nullptr, &g.desc_pool); r != VK_SUCCESS) {
        console::log_info("GPU depth preview init failed: create_desc_pool err=%d\n", static_cast<int>(r));
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(DepthPreviewPushConstants);
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &g.desc_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (VkResult r = ds.create_pipeline_layout(ds.device, &plci, nullptr, &g.pipe_layout); r != VK_SUCCESS) {
        console::log_info("GPU depth preview init failed: create_pipeline_layout err=%d\n", static_cast<int>(r));
        return false;
    }

    g.ready = true;
    console::log_info("GPU depth preview pipeline resources initialized OK\n");
    return true;
}

VkPipeline get_or_create_depth_pipeline_locked(DeviceState& ds, VkFormat color_fmt,
                                               VkSampleCountFlagBits samples,
                                               DepthShaderKind kind = DepthShaderKind::Sample1x) {
    if (!ensure_depth_gpu_ready_locked(ds)) return VK_NULL_HANDLE;
    auto& g = ds.depth_gpu;
    VkShaderModule fmod = g.frag_mod;
    if (kind == DepthShaderKind::SampleMs) fmod = g.frag_ms_mod;
    else if (kind == DepthShaderKind::ResolveMinMs) fmod = g.frag_resolve_ms_mod;
    if (fmod == VK_NULL_HANDLE) return VK_NULL_HANDLE;

    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(color_fmt)) << 32) |
                         (static_cast<uint64_t>(samples) << 4) |
                         static_cast<uint64_t>(kind);
    if (auto it = g.pipelines.find(key); it != g.pipelines.end()) return it->second;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = g.vert_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fmod;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = samples;

    VkPipelineColorBlendAttachmentState cb_att{};
    cb_att.colorWriteMask = (kind == DepthShaderKind::ResolveMinMs)
                                ? VK_COLOR_COMPONENT_R_BIT
                                : (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                   VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT);
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cb_att;

    const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkPipelineRenderingCreateInfo rend{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rend.colorAttachmentCount = 1;
    rend.pColorAttachmentFormats = &color_fmt;

    VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pci.pNext = &rend;
    pci.stageCount = 2;
    pci.pStages = stages;
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vp;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = &dyn;
    pci.layout = g.pipe_layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (VkResult r = ds.create_graphics_pipelines(ds.device, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe); r != VK_SUCCESS) {
        console::log_info("GPU depth preview: create_graphics_pipelines(fmt=%d samples=%d) err=%d\n",
                          static_cast<int>(color_fmt), static_cast<int>(samples), static_cast<int>(r));
        return VK_NULL_HANDLE;
    }
    g.pipelines[key] = pipe;
    return pipe;
}

VkDescriptorSet get_or_create_depth_binding_locked(DeviceState& ds, VkImage depth_img, VkFormat depth_fmt) {
    if (!ensure_depth_gpu_ready_locked(ds) || depth_img == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    auto& g = ds.depth_gpu;
    if (auto it = g.depth_bindings.find(depth_img); it != g.depth_bindings.end()) {
        return it->second.set;
    }

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = depth_img;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = depth_fmt;
    const VkImageAspectFlags view_aspect = is_depth_format(depth_fmt)
                                               ? VK_IMAGE_ASPECT_DEPTH_BIT
                                               : VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange = {view_aspect, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (ds.create_image_view(ds.device, &ivci, nullptr, &view) != VK_SUCCESS || view == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = g.desc_pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &g.desc_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (ds.alloc_desc_sets(ds.device, &dsai, &set) != VK_SUCCESS || set == VK_NULL_HANDLE) {
        if (ds.destroy_image_view) ds.destroy_image_view(ds.device, view, nullptr);
        return VK_NULL_HANDLE;
    }

    VkDescriptorImageInfo dii{};
    dii.sampler = g.sampler;
    dii.imageView = view;
    dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wds.dstSet = set;
    wds.dstBinding = 0;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo = &dii;
    ds.update_desc_sets(ds.device, 1, &wds, 0, nullptr);

    g.depth_bindings[depth_img] = {view, set, depth_fmt};
    return set;
}

bool is_srgb_format(VkFormat fmt) {
    return fmt == VK_FORMAT_B8G8R8A8_SRGB || fmt == VK_FORMAT_R8G8B8A8_SRGB;
}

bool ensure_campath_gpu_ready_locked(DeviceState& ds) {
    auto& g = ds.campath_gpu;
    if (g.ready) return true;
    if (g.init_attempted) return false;
    g.init_attempted = true;

    if (!ds.create_shader_module || !ds.create_pipeline_layout || !ds.create_graphics_pipelines ||
        !ds.create_buffer || !ds.get_buffer_mem_req || !ds.alloc_memory ||
        !ds.bind_buffer_mem || !ds.map_memory ||
        !ds.cmd_begin_rendering || !ds.cmd_end_rendering || !ds.cmd_pipeline_barrier ||
        !ds.cmd_bind_pipeline || !ds.cmd_bind_vertex_buffers || !ds.cmd_push_constants ||
        !ds.cmd_set_viewport || !ds.cmd_set_scissor || !ds.cmd_draw) {
        console::log_info("GPU campath overlay unavailable: missing Vulkan device function pointers\n");
        return false;
    }

    VkShaderModuleCreateInfo vci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    vci.codeSize = sizeof(kCampathOverlayVertSpv);
    vci.pCode = kCampathOverlayVertSpv;
    if (VkResult r = ds.create_shader_module(ds.device, &vci, nullptr, &g.vert_mod); r != VK_SUCCESS) {
        console::log_info("GPU campath overlay init failed: vert shader err=%d\n", static_cast<int>(r));
        return false;
    }

    VkShaderModuleCreateInfo fci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fci.codeSize = sizeof(kCampathOverlayFragSpv);
    fci.pCode = kCampathOverlayFragSpv;
    if (VkResult r = ds.create_shader_module(ds.device, &fci, nullptr, &g.frag_mod); r != VK_SUCCESS) {
        console::log_info("GPU campath overlay init failed: frag shader err=%d\n", static_cast<int>(r));
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(int32_t);
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (VkResult r = ds.create_pipeline_layout(ds.device, &plci, nullptr, &g.pipe_layout); r != VK_SUCCESS) {
        console::log_info("GPU campath overlay init failed: pipe_layout err=%d\n", static_cast<int>(r));
        return false;
    }

    const VkDeviceSize slot_bytes = DeviceState::CampathGpuState::kMaxVertsPerSlot * sizeof(CampathVertex);
    for (size_t i = 0; i < DeviceState::CampathGpuState::kRingSlots; ++i) {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = slot_bytes;
        bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (ds.create_buffer(ds.device, &bci, nullptr, &g.vbuf[i]) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr{};
        ds.get_buffer_mem_req(ds.device, g.vbuf[i], &mr);
        uint32_t mem_idx = find_memory_type(
            ds.phys_dev, mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mem_idx == UINT32_MAX) {
            mem_idx = find_memory_type(ds.phys_dev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        }
        if (mem_idx == UINT32_MAX) return false;

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_idx;
        if (ds.alloc_memory(ds.device, &mai, nullptr, &g.vmem[i]) != VK_SUCCESS) return false;
        if (ds.bind_buffer_mem(ds.device, g.vbuf[i], g.vmem[i], 0) != VK_SUCCESS) return false;
        void* ptr = nullptr;
        if (ds.map_memory(ds.device, g.vmem[i], 0, slot_bytes, 0, &ptr) != VK_SUCCESS || !ptr) return false;
        g.vmapped[i] = reinterpret_cast<CampathVertex*>(ptr);
    }

    g.ready = true;
    console::log_info("GPU campath overlay pipeline resources initialized OK\n");
    return true;
}

VkPipeline get_or_create_campath_pipeline_locked(DeviceState& ds, VkFormat color_fmt,
                                                 VkSampleCountFlagBits samples) {
    if (!ensure_campath_gpu_ready_locked(ds)) return VK_NULL_HANDLE;
    auto& g = ds.campath_gpu;
    const uint64_t key = (static_cast<uint64_t>(color_fmt) << 32) | static_cast<uint64_t>(samples);
    if (auto it = g.pipelines.find(key); it != g.pipelines.end()) return it->second;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = g.vert_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = g.frag_mod;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vbind{};
    vbind.binding = 0;
    vbind.stride = sizeof(CampathVertex);
    vbind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription vattrs[2]{};
    vattrs[0].location = 0;
    vattrs[0].binding = 0;
    vattrs[0].format = VK_FORMAT_R32G32_SFLOAT;
    vattrs[0].offset = 0;
    vattrs[1].location = 1;
    vattrs[1].binding = 0;
    vattrs[1].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    vattrs[1].offset = 8;

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vbind;
    vi.vertexAttributeDescriptionCount = 2;
    vi.pVertexAttributeDescriptions = vattrs;

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = samples;

    VkPipelineColorBlendAttachmentState cb_att{};
    cb_att.blendEnable = VK_TRUE;
    cb_att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cb_att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cb_att.colorBlendOp = VK_BLEND_OP_ADD;
    cb_att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cb_att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cb_att.alphaBlendOp = VK_BLEND_OP_ADD;
    cb_att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cb_att;

    const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkPipelineRenderingCreateInfo rend{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rend.colorAttachmentCount = 1;
    rend.pColorAttachmentFormats = &color_fmt;

    VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pci.pNext = &rend;
    pci.stageCount = 2;
    pci.pStages = stages;
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vp;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = &dyn;
    pci.layout = g.pipe_layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (VkResult r = ds.create_graphics_pipelines(ds.device, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe); r != VK_SUCCESS) {
        console::log_info("GPU campath overlay: create_graphics_pipelines(fmt=%d samples=%d) err=%d\n",
                          static_cast<int>(color_fmt), static_cast<int>(samples), static_cast<int>(r));
        return VK_NULL_HANDLE;
    }
    g.pipelines[key] = pipe;
    return pipe;
}

CameraState get_active_render_camera(double& out_cur_time) {
    if (g_tls_vk_frame_tag.has_cam) {
        out_cur_time = g_tls_vk_frame_tag.cur_time;
        return g_tls_vk_frame_tag.cam;
    }
    std::lock_guard<std::mutex> lk(g_stream_tag_mutex);
    if (g_render_has_cam) {
        out_cur_time = g_render_last_time;
        return g_render_last_cam;
    }
    if (g_engine_has_cam) {
        out_cur_time = g_engine_cam_time;
        return g_engine_cam_snap;
    }
    out_cur_time = g_mirv_time.get_time();
    return g_last_camera;
}

void set_pass_configs_locked(std::vector<PassConfig>&& cfgs) {
    g_pass_configs = std::move(cfgs);
    if (g_pass_snaps.size() < g_pass_configs.size()) {
        g_pass_snaps.resize(g_pass_configs.size());
    }
    reset_pass_frame_flags_locked();
}

bool is_depth_stencil_format(VkFormat fmt) {
    return fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

bool is_bgra_format(VkFormat fmt) {
    return fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
}

bool is_hdr_scene_format(VkFormat fmt) {
    return fmt == VK_FORMAT_R16G16B16A16_SFLOAT ||
           fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
           fmt == VK_FORMAT_R16G16B16A16_UNORM ||
           fmt == VK_FORMAT_R32G32B32A32_SFLOAT;
}

bool is_sdr_ui_target_format(VkFormat fmt) {
    return fmt == VK_FORMAT_B8G8R8A8_SRGB ||
           fmt == VK_FORMAT_B8G8R8A8_UNORM ||
           fmt == VK_FORMAT_R8G8B8A8_SRGB ||
           fmt == VK_FORMAT_R8G8B8A8_UNORM;
}

bool is_same_sdr_family(VkFormat a, VkFormat b) {
    if (!is_sdr_ui_target_format(a) || !is_sdr_ui_target_format(b)) return false;
    return is_bgra_format(a) == is_bgra_format(b);
}

bool is_depth_format(VkFormat fmt) {
    return fmt == VK_FORMAT_D32_SFLOAT ||
           fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           fmt == VK_FORMAT_D24_UNORM_S8_UINT ||
           fmt == VK_FORMAT_D16_UNORM;
}

VkImageAspectFlags depth_barrier_aspect(VkFormat fmt, VkImageLayout lay,
                                        VkImageAspectFlags tracked_aspect = 0) {
    if (!is_depth_format(fmt)) return VK_IMAGE_ASPECT_COLOR_BIT;
    if (!is_depth_stencil_format(fmt)) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (lay == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL ||
        lay == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL) {
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    if (lay == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
        lay == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
        lay == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ||
        lay == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL) {
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    if (tracked_aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
}

TrackedDepth select_1x_depth_locked(VkImageUsageFlags* out_usage = nullptr) {
    TrackedDepth td = g_tracked_depth;
    if (td.image != VK_NULL_HANDLE) {
        const auto live_lay = static_cast<VkImageLayout>(g_tracked_1x_layout.load(std::memory_order_acquire));
        if (live_lay != VK_IMAGE_LAYOUT_UNDEFINED) {
            td.layout = live_lay;
        }
        td.aspect = static_cast<VkImageAspectFlags>(g_tracked_1x_aspect.load(std::memory_order_acquire));
        if (out_usage) {
            auto it = g_images.find(td.image);
            *out_usage = (it != g_images.end()) ? it->second.usage : 0;
        }
    } else {
        for (const auto& kv : g_depth_images) {
            if (kv.second.samples == VK_SAMPLE_COUNT_1_BIT &&
                kv.second.width >= 320 && kv.second.height >= 240) {
                td = {kv.second.image, kv.second.format, kv.second.width, kv.second.height,
                      VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, 1, VK_SAMPLE_COUNT_1_BIT, 0};
                if (out_usage) *out_usage = kv.second.usage;
                break;
            }
        }
    }
    if (td.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        td.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    }
    return td;
}

TrackedDepth select_active_depth_locked(VkImageUsageFlags* out_usage = nullptr) {
    if (g_tracked_msaa_depth.image != VK_NULL_HANDLE &&
        (g_frame_used_msaa_depth || g_last_frame_used_msaa_depth)) {
        auto it = g_images.find(g_tracked_msaa_depth.image);
        if (it != g_images.end() && (it->second.usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0) {
            TrackedDepth td = g_tracked_msaa_depth;
            const auto live_lay = static_cast<VkImageLayout>(g_tracked_msaa_layout.load(std::memory_order_acquire));
            if (live_lay != VK_IMAGE_LAYOUT_UNDEFINED) {
                td.layout = live_lay;
            }
            td.aspect = static_cast<VkImageAspectFlags>(g_tracked_msaa_aspect.load(std::memory_order_acquire));
            if (td.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
                td.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            }
            if (out_usage) *out_usage = it->second.usage;
            return td;
        }
    }
    return select_1x_depth_locked(out_usage);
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
        ds.create_image_view = reinterpret_cast<PFN_vkCreateImageView>(load("vkCreateImageView"));
        ds.destroy_image_view = reinterpret_cast<PFN_vkDestroyImageView>(load("vkDestroyImageView"));
        ds.create_render_pass = reinterpret_cast<PFN_vkCreateRenderPass>(load("vkCreateRenderPass"));
        ds.create_render_pass2 = reinterpret_cast<PFN_vkCreateRenderPass2>(load("vkCreateRenderPass2"));
        if (!ds.create_render_pass2)
            ds.create_render_pass2 = reinterpret_cast<PFN_vkCreateRenderPass2>(load("vkCreateRenderPass2KHR"));
        ds.destroy_render_pass = reinterpret_cast<PFN_vkDestroyRenderPass>(load("vkDestroyRenderPass"));
        ds.create_framebuffer = reinterpret_cast<PFN_vkCreateFramebuffer>(load("vkCreateFramebuffer"));
        ds.destroy_framebuffer = reinterpret_cast<PFN_vkDestroyFramebuffer>(load("vkDestroyFramebuffer"));
        ds.cmd_begin_render_pass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(load("vkCmdBeginRenderPass"));
        ds.cmd_begin_render_pass2 = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(load("vkCmdBeginRenderPass2"));
        if (!ds.cmd_begin_render_pass2)
            ds.cmd_begin_render_pass2 = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(load("vkCmdBeginRenderPass2KHR"));
        ds.cmd_end_render_pass = reinterpret_cast<PFN_vkCmdEndRenderPass>(load("vkCmdEndRenderPass"));
        ds.cmd_end_render_pass2 = reinterpret_cast<PFN_vkCmdEndRenderPass2>(load("vkCmdEndRenderPass2"));
        if (!ds.cmd_end_render_pass2)
            ds.cmd_end_render_pass2 = reinterpret_cast<PFN_vkCmdEndRenderPass2>(load("vkCmdEndRenderPass2KHR"));
        ds.cmd_begin_rendering = reinterpret_cast<PFN_vkCmdBeginRendering>(load("vkCmdBeginRendering"));
        if (!ds.cmd_begin_rendering)
            ds.cmd_begin_rendering = reinterpret_cast<PFN_vkCmdBeginRendering>(load("vkCmdBeginRenderingKHR"));
        ds.cmd_end_rendering = reinterpret_cast<PFN_vkCmdEndRendering>(load("vkCmdEndRendering"));
        if (!ds.cmd_end_rendering)
            ds.cmd_end_rendering = reinterpret_cast<PFN_vkCmdEndRendering>(load("vkCmdEndRenderingKHR"));
        ds.cmd_set_viewport = reinterpret_cast<PFN_vkCmdSetViewport>(load("vkCmdSetViewport"));
        ds.cmd_set_viewport_with_count = reinterpret_cast<PFN_vkCmdSetViewportWithCount>(load("vkCmdSetViewportWithCount"));
        if (!ds.cmd_set_viewport_with_count)
            ds.cmd_set_viewport_with_count = reinterpret_cast<PFN_vkCmdSetViewportWithCount>(load("vkCmdSetViewportWithCountEXT"));
        ds.cmd_clear_color_image = reinterpret_cast<PFN_vkCmdClearColorImage>(load("vkCmdClearColorImage"));
        ds.cmd_clear_attachments = reinterpret_cast<PFN_vkCmdClearAttachments>(load("vkCmdClearAttachments"));
        ds.cmd_clear_depth_stencil_image = reinterpret_cast<PFN_vkCmdClearDepthStencilImage>(load("vkCmdClearDepthStencilImage"));
        ds.cmd_resolve_image = reinterpret_cast<PFN_vkCmdResolveImage>(load("vkCmdResolveImage"));
        ds.cmd_resolve_image2 = reinterpret_cast<PFN_vkCmdResolveImage2>(load("vkCmdResolveImage2"));
        if (!ds.cmd_resolve_image2)
            ds.cmd_resolve_image2 = reinterpret_cast<PFN_vkCmdResolveImage2>(load("vkCmdResolveImage2KHR"));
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
        ds.cmd_pipeline_barrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(load("vkCmdPipelineBarrier2"));
        if (!ds.cmd_pipeline_barrier2)
            ds.cmd_pipeline_barrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(load("vkCmdPipelineBarrier2KHR"));
        ds.cmd_copy_image = reinterpret_cast<PFN_vkCmdCopyImage>(load("vkCmdCopyImage"));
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
        ds.get_image_mem_req = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(load("vkGetImageMemoryRequirements"));
        ds.alloc_memory = reinterpret_cast<PFN_vkAllocateMemory>(load("vkAllocateMemory"));
        ds.free_memory = reinterpret_cast<PFN_vkFreeMemory>(load("vkFreeMemory"));
        ds.bind_buffer_mem = reinterpret_cast<PFN_vkBindBufferMemory>(load("vkBindBufferMemory"));
        ds.bind_image_mem = reinterpret_cast<PFN_vkBindImageMemory>(load("vkBindImageMemory"));
        ds.map_memory = reinterpret_cast<PFN_vkMapMemory>(load("vkMapMemory"));
        ds.unmap_memory = reinterpret_cast<PFN_vkUnmapMemory>(load("vkUnmapMemory"));
        ds.invalidate_mem = reinterpret_cast<PFN_vkInvalidateMappedMemoryRanges>(load("vkInvalidateMappedMemoryRanges"));
        ds.flush_mem = reinterpret_cast<PFN_vkFlushMappedMemoryRanges>(load("vkFlushMappedMemoryRanges"));

        ds.create_shader_module = reinterpret_cast<PFN_vkCreateShaderModule>(load("vkCreateShaderModule"));
        ds.destroy_shader_module = reinterpret_cast<PFN_vkDestroyShaderModule>(load("vkDestroyShaderModule"));
        ds.create_sampler = reinterpret_cast<PFN_vkCreateSampler>(load("vkCreateSampler"));
        ds.destroy_sampler = reinterpret_cast<PFN_vkDestroySampler>(load("vkDestroySampler"));
        ds.create_desc_set_layout = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(load("vkCreateDescriptorSetLayout"));
        ds.destroy_desc_set_layout = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(load("vkDestroyDescriptorSetLayout"));
        ds.create_desc_pool = reinterpret_cast<PFN_vkCreateDescriptorPool>(load("vkCreateDescriptorPool"));
        ds.destroy_desc_pool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(load("vkDestroyDescriptorPool"));
        ds.alloc_desc_sets = reinterpret_cast<PFN_vkAllocateDescriptorSets>(load("vkAllocateDescriptorSets"));
        ds.free_desc_sets = reinterpret_cast<PFN_vkFreeDescriptorSets>(load("vkFreeDescriptorSets"));
        ds.update_desc_sets = reinterpret_cast<PFN_vkUpdateDescriptorSets>(load("vkUpdateDescriptorSets"));
        ds.create_pipeline_layout = reinterpret_cast<PFN_vkCreatePipelineLayout>(load("vkCreatePipelineLayout"));
        ds.destroy_pipeline_layout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(load("vkDestroyPipelineLayout"));
        ds.create_graphics_pipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(load("vkCreateGraphicsPipelines"));
        ds.destroy_pipeline = reinterpret_cast<PFN_vkDestroyPipeline>(load("vkDestroyPipeline"));
        ds.cmd_bind_pipeline = reinterpret_cast<PFN_vkCmdBindPipeline>(load("vkCmdBindPipeline"));
        ds.cmd_bind_desc_sets = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(load("vkCmdBindDescriptorSets"));
        ds.cmd_bind_vertex_buffers = reinterpret_cast<PFN_vkCmdBindVertexBuffers>(load("vkCmdBindVertexBuffers"));
        ds.cmd_push_constants = reinterpret_cast<PFN_vkCmdPushConstants>(load("vkCmdPushConstants"));
        ds.cmd_set_scissor = reinterpret_cast<PFN_vkCmdSetScissor>(load("vkCmdSetScissor"));

        g_pfn_cmd_draw.store(ds.cmd_draw, std::memory_order_release);
        g_pfn_cmd_draw_indexed.store(ds.cmd_draw_indexed, std::memory_order_release);
        g_pfn_cmd_set_viewport.store(ds.cmd_set_viewport, std::memory_order_release);
        g_pfn_cmd_set_viewport_with_count.store(ds.cmd_set_viewport_with_count, std::memory_order_release);
        g_pfn_cmd_clear_color_image.store(ds.cmd_clear_color_image, std::memory_order_release);
        g_pfn_cmd_clear_attachments.store(ds.cmd_clear_attachments, std::memory_order_release);
        g_pfn_cmd_resolve_image.store(ds.cmd_resolve_image, std::memory_order_release);
        g_pfn_cmd_begin_render_pass.store(ds.cmd_begin_render_pass, std::memory_order_release);
        g_pfn_cmd_begin_render_pass2.store(ds.cmd_begin_render_pass2, std::memory_order_release);
        g_pfn_cmd_pipeline_barrier.store(ds.cmd_pipeline_barrier, std::memory_order_release);
        g_pfn_cmd_pipeline_barrier2.store(ds.cmd_pipeline_barrier2, std::memory_order_release);

        g_devices[*pDevice] = std::move(ds);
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
        const VkImageUsageFlags sc_usage = mod_ci.imageUsage;
        for (VkImage img : info.images) {
            g_images[img] = ImageInfo{img, info.format, info.width, info.height,
                                      VK_SAMPLE_COUNT_1_BIT, sc_usage, false};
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
        auto sit = g_swapchains.find(swapchain);
        if (sit != g_swapchains.end()) {
            for (VkImage img : sit->second.images) {
                g_images.erase(img);
            }
            g_swapchains.erase(sit);
        }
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
                 pCreateInfo->extent.width >= 320 && pCreateInfo->extent.height >= 240;
    bool fullres_r32f = pCreateInfo && pCreateInfo->format == VK_FORMAT_R32_SFLOAT &&
                        pCreateInfo->samples == VK_SAMPLE_COUNT_1_BIT &&
                        pCreateInfo->extent.width >= 320 && pCreateInfo->extent.height >= 240;
    bool fullres_sdr = pCreateInfo && is_sdr_ui_target_format(pCreateInfo->format) &&
                       pCreateInfo->extent.width >= 320 && pCreateInfo->extent.height >= 240;

    VkImageUsageFlags actual_usage = pCreateInfo ? pCreateInfo->usage : 0;
    VkResult res;
    if (depth) {
        // Ensure both SAMPLED (for GPU depth linearization / MSAA min-resolve) and TRANSFER_SRC
        // (for multi-pass snapshots & 1x EXR readback) are enabled on full-res depth images.
        VkImageCreateInfo mod = *pCreateInfo;
        mod.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        res = real_fn(device, &mod, pAllocator, pImage);
        if (res == VK_SUCCESS) {
            actual_usage = mod.usage;
        } else {
            mod.usage = pCreateInfo->usage | VK_IMAGE_USAGE_SAMPLED_BIT;
            res = real_fn(device, &mod, pAllocator, pImage);
            if (res == VK_SUCCESS) {
                actual_usage = mod.usage;
            } else {
                mod.usage = pCreateInfo->usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                res = real_fn(device, &mod, pAllocator, pImage);
                if (res == VK_SUCCESS) {
                    actual_usage = mod.usage;
                } else {
                    res = real_fn(device, pCreateInfo, pAllocator, pImage);
                }
            }
        }
    } else if (fullres_r32f || fullres_sdr) {
        VkImageCreateInfo mod = *pCreateInfo;
        mod.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        res = real_fn(device, &mod, pAllocator, pImage);
        if (res == VK_SUCCESS) {
            actual_usage = mod.usage;
        } else {
            res = real_fn(device, pCreateInfo, pAllocator, pImage);
        }
    } else {
        res = real_fn(device, pCreateInfo, pAllocator, pImage);
    }

    if (res == VK_SUCCESS && pCreateInfo && pImage && *pImage) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        ImageInfo info{*pImage, pCreateInfo->format,
                       pCreateInfo->extent.width, pCreateInfo->extent.height,
                       pCreateInfo->samples, actual_usage, depth};
        g_images[*pImage] = info;
        if (depth) {
            g_depth_images[*pImage] = info;
            if (is_vk_debug_enabled()) {
                console::log_info("[VKDBG] CreateDepthImage img=%p %ux%u fmt=%d samples=%d usage=0x%x\n",
                                  reinterpret_cast<void*>(*pImage), info.width, info.height,
                                  static_cast<int>(info.format), static_cast<int>(info.samples),
                                  static_cast<unsigned>(info.usage));
            }
            if (info.samples == VK_SAMPLE_COUNT_1_BIT &&
                pCreateInfo->extent.width >= static_cast<uint32_t>(std::max(640, g_last_camera.width - 16))) {
                g_last_main_depth = *pImage;
                g_last_main_depth_format = pCreateInfo->format;
            }
        } else if (fullres_r32f && is_vk_debug_enabled()) {
            console::log_info("[VKDBG] CreateR32FImage img=%p %ux%u usage=0x%x\n",
                              reinterpret_cast<void*>(*pImage), info.width, info.height,
                              static_cast<unsigned>(info.usage));
        }
    }
    return res;
}

void VKAPI_CALL my_vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyImage real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) {
            real_fn = ds->destroy_image;
            remove_depth_binding_locked(*ds, image);
        }
        g_images.erase(image);
        g_depth_images.erase(image);
        if (g_last_main_depth == image) g_last_main_depth = VK_NULL_HANDLE;
        if (g_tracked_depth.image == image) {
            g_tracked_depth = TrackedDepth{};
            g_tracked_1x_handle.store(0, std::memory_order_release);
            g_tracked_1x_layout.store(static_cast<int>(VK_IMAGE_LAYOUT_UNDEFINED), std::memory_order_release);
            g_tracked_1x_aspect.store(0, std::memory_order_release);
        }
        if (g_tracked_msaa_depth.image == image) {
            g_tracked_msaa_depth = TrackedDepth{};
            g_tracked_msaa_handle.store(0, std::memory_order_release);
            g_tracked_msaa_layout.store(static_cast<int>(VK_IMAGE_LAYOUT_UNDEFINED), std::memory_order_release);
            g_tracked_msaa_aspect.store(0, std::memory_order_release);
        }
    }
    if (real_fn) real_fn(device, image, pAllocator);
}

VkResult VKAPI_CALL my_vkCreateImageView(VkDevice device, const VkImageViewCreateInfo* pCreateInfo,
                                         const VkAllocationCallbacks* pAllocator, VkImageView* pView) {
    PFN_vkCreateImageView real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->create_image_view;
    }
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = real_fn(device, pCreateInfo, pAllocator, pView);
    if (res == VK_SUCCESS && pCreateInfo && pView && *pView) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        g_image_views[*pView] = {pCreateInfo->image, pCreateInfo->format,
                                 pCreateInfo->subresourceRange.aspectMask};
    }
    return res;
}

void VKAPI_CALL my_vkDestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyImageView real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->destroy_image_view;
        g_image_views.erase(view);
    }
    if (real_fn) real_fn(device, view, pAllocator);
}

VkResult VKAPI_CALL my_vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* pCreateInfo,
                                          const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass) {
    PFN_vkCreateRenderPass real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->create_render_pass;
    }
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = real_fn(device, pCreateInfo, pAllocator, pRenderPass);
    if (res == VK_SUCCESS && pCreateInfo && pRenderPass && *pRenderPass) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        RenderPassInfo info;
        for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i) {
            const auto& a = pCreateInfo->pAttachments[i];
            info.attachments.push_back({a.format, a.samples, a.loadOp, a.initialLayout, a.finalLayout});
            if (is_depth_format(a.format)) info.depth_att_idx = static_cast<int>(i);
        }
        g_render_passes[*pRenderPass] = std::move(info);
    }
    return res;
}

VkResult VKAPI_CALL my_vkCreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* pCreateInfo,
                                           const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass) {
    PFN_vkCreateRenderPass2 real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->create_render_pass2;
    }
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = real_fn(device, pCreateInfo, pAllocator, pRenderPass);
    if (res == VK_SUCCESS && pCreateInfo && pRenderPass && *pRenderPass) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        RenderPassInfo info;
        for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i) {
            const auto& a = pCreateInfo->pAttachments[i];
            info.attachments.push_back({a.format, a.samples, a.loadOp, a.initialLayout, a.finalLayout});
            if (is_depth_format(a.format)) info.depth_att_idx = static_cast<int>(i);
        }
        g_render_passes[*pRenderPass] = std::move(info);
    }
    return res;
}

void VKAPI_CALL my_vkDestroyRenderPass(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyRenderPass real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->destroy_render_pass;
        g_render_passes.erase(rp);
    }
    if (real_fn) real_fn(device, rp, pAllocator);
}

VkResult VKAPI_CALL my_vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* pCreateInfo,
                                           const VkAllocationCallbacks* pAllocator, VkFramebuffer* pFramebuffer) {
    PFN_vkCreateFramebuffer real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->create_framebuffer;
    }
    if (!real_fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = real_fn(device, pCreateInfo, pAllocator, pFramebuffer);
    if (res == VK_SUCCESS && pCreateInfo && pFramebuffer && *pFramebuffer) {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        FramebufferInfo info;
        info.width = pCreateInfo->width;
        info.height = pCreateInfo->height;
        if (pCreateInfo->pAttachments && pCreateInfo->attachmentCount > 0) {
            info.views.assign(pCreateInfo->pAttachments, pCreateInfo->pAttachments + pCreateInfo->attachmentCount);
        }
        g_framebuffers[*pFramebuffer] = std::move(info);
    }
    return res;
}

void VKAPI_CALL my_vkDestroyFramebuffer(VkDevice device, VkFramebuffer fb, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyFramebuffer real_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (auto* ds = find_device(device)) real_fn = ds->destroy_framebuffer;
        g_framebuffers.erase(fb);
    }
    if (real_fn) real_fn(device, fb, pAllocator);
}

void debug_log_render_pass(const char* tag, const VkRenderPassBeginInfo* pBegin) {
    if (!pBegin || g_debug_frame_budget.load(std::memory_order_relaxed) <= 0) return;
    std::lock_guard<std::mutex> lk(g_vk_mutex);
    auto rpit = g_render_passes.find(pBegin->renderPass);
    auto fbit = g_framebuffers.find(pBegin->framebuffer);
    uint32_t w = pBegin->renderArea.extent.width;
    uint32_t h = pBegin->renderArea.extent.height;
    if (w < 320 || h < 240) return;
    std::string desc;
    if (rpit != g_render_passes.end()) {
        for (size_t i = 0; i < rpit->second.attachments.size(); ++i) {
            const auto& a = rpit->second.attachments[i];
            VkImage img = VK_NULL_HANDLE;
            if (fbit != g_framebuffers.end() && i < fbit->second.views.size()) {
                auto vit = g_image_views.find(fbit->second.views[i]);
                if (vit != g_image_views.end()) img = vit->second.image;
            }
            char b[160];
            std::snprintf(b, sizeof(b), " att%zu(fmt=%d,s=%d,op=%d,in=%d,fin=%d,img=%p)",
                          i, static_cast<int>(a.format), static_cast<int>(a.samples),
                          static_cast<int>(a.load_op), static_cast<int>(a.initial_layout),
                          static_cast<int>(a.final_layout), reinterpret_cast<void*>(img));
            desc += b;
        }
    }
    console::log_info("[VKDBG] %s %ux%u cv=%u%s\n", tag, w, h, pBegin->clearValueCount, desc.c_str());
}

void VKAPI_CALL my_vkCmdClearColorImage(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
                                        const VkClearColorValue* pColor, uint32_t rangeCount,
                                        const VkImageSubresourceRange* pRanges) {
    auto real_fn = g_pfn_cmd_clear_color_image.load(std::memory_order_acquire);
    if (g_debug_frame_budget.load(std::memory_order_relaxed) > 0) {
        ImageInfo iinfo{};
        {
            std::lock_guard<std::mutex> lk(g_vk_mutex);
            auto it = g_images.find(image);
            if (it != g_images.end()) iinfo = it->second;
        }
        if (iinfo.width >= 320) {
            console::log_info("[VKDBG] CmdClearColorImage img=%p %ux%u fmt=%d layout=%d rgba=(%.2f,%.2f,%.2f,%.2f)\n",
                              reinterpret_cast<void*>(image), iinfo.width, iinfo.height,
                              static_cast<int>(iinfo.format), static_cast<int>(layout),
                              pColor ? pColor->float32[0] : 0.f, pColor ? pColor->float32[1] : 0.f,
                              pColor ? pColor->float32[2] : 0.f, pColor ? pColor->float32[3] : 0.f);
        }
    }
    if (real_fn) real_fn(cmd, image, layout, pColor, rangeCount, pRanges);
}

void VKAPI_CALL my_vkCmdClearAttachments(VkCommandBuffer cmd, uint32_t attCount, const VkClearAttachment* pAtts,
                                         uint32_t rectCount, const VkClearRect* pRects) {
    auto real_fn = g_pfn_cmd_clear_attachments.load(std::memory_order_acquire);
    if (g_debug_frame_budget.load(std::memory_order_relaxed) > 0 && pAtts && attCount > 0) {
        console::log_info("[VKDBG] CmdClearAttachments cnt=%u aspect0=0x%x rect0=%ux%u\n",
                          attCount, static_cast<unsigned>(pAtts[0].aspectMask),
                          (pRects && rectCount > 0) ? pRects[0].rect.extent.width : 0u,
                          (pRects && rectCount > 0) ? pRects[0].rect.extent.height : 0u);
    }
    if (real_fn) real_fn(cmd, attCount, pAtts, rectCount, pRects);
}

void VKAPI_CALL my_vkCmdResolveImage(VkCommandBuffer cmd, VkImage src, VkImageLayout srcLayout,
                                     VkImage dst, VkImageLayout dstLayout,
                                     uint32_t regionCount, const VkImageResolve* pRegions) {
    auto real_fn = g_pfn_cmd_resolve_image.load(std::memory_order_acquire);
    if (g_debug_frame_budget.load(std::memory_order_relaxed) > 0) {
        console::log_info("[VKDBG tid=%ld pass=%d] CmdResolveImage src=%p -> dst=%p\n",
                          static_cast<long>(syscall(SYS_gettid)), g_tls_vk_frame_tag.pass_idx,
                          reinterpret_cast<void*>(src), reinterpret_cast<void*>(dst));
    }
    if (real_fn) real_fn(cmd, src, srcLayout, dst, dstLayout, regionCount, pRegions);
}

void VKAPI_CALL my_vkCmdPipelineBarrier(VkCommandBuffer cmd,
                                        VkPipelineStageFlags srcStageMask,
                                        VkPipelineStageFlags dstStageMask,
                                        VkDependencyFlags dependencyFlags,
                                        uint32_t memoryBarrierCount,
                                        const VkMemoryBarrier* pMemoryBarriers,
                                        uint32_t bufferMemoryBarrierCount,
                                        const VkBufferMemoryBarrier* pBufferMemoryBarriers,
                                        uint32_t imageMemoryBarrierCount,
                                        const VkImageMemoryBarrier* pImageMemoryBarriers) {
    if (imageMemoryBarrierCount > 0 && pImageMemoryBarriers) {
        const uint64_t msaa_h = g_tracked_msaa_handle.load(std::memory_order_relaxed);
        const uint64_t s1x_h = g_tracked_1x_handle.load(std::memory_order_relaxed);
        if (msaa_h != 0 || s1x_h != 0) {
            for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
                if ((pImageMemoryBarriers[i].subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) == 0) continue;
                const uint64_t h = reinterpret_cast<uint64_t>(pImageMemoryBarriers[i].image);
                const VkImageLayout nl = pImageMemoryBarriers[i].newLayout;
                if (nl == VK_IMAGE_LAYOUT_UNDEFINED) continue;
                const uint32_t asp = static_cast<uint32_t>(
                    pImageMemoryBarriers[i].subresourceRange.aspectMask &
                    (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
                if (h == msaa_h) {
                    g_tracked_msaa_layout.store(static_cast<int>(nl), std::memory_order_release);
                    g_tracked_msaa_aspect.store(asp, std::memory_order_release);
                } else if (h == s1x_h) {
                    g_tracked_1x_layout.store(static_cast<int>(nl), std::memory_order_release);
                    g_tracked_1x_aspect.store(asp, std::memory_order_release);
                }
            }
        }
    }
    auto real_fn = g_pfn_cmd_pipeline_barrier.load(std::memory_order_acquire);
    if (real_fn) {
        real_fn(cmd, srcStageMask, dstStageMask, dependencyFlags,
                memoryBarrierCount, pMemoryBarriers,
                bufferMemoryBarrierCount, pBufferMemoryBarriers,
                imageMemoryBarrierCount, pImageMemoryBarriers);
    }
}

void VKAPI_CALL my_vkCmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo* pDependencyInfo) {
    if (pDependencyInfo && pDependencyInfo->imageMemoryBarrierCount > 0 && pDependencyInfo->pImageMemoryBarriers) {
        const uint64_t msaa_h = g_tracked_msaa_handle.load(std::memory_order_relaxed);
        const uint64_t s1x_h = g_tracked_1x_handle.load(std::memory_order_relaxed);
        if (msaa_h != 0 || s1x_h != 0) {
            for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; ++i) {
                if ((pDependencyInfo->pImageMemoryBarriers[i].subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) == 0) continue;
                const uint64_t h = reinterpret_cast<uint64_t>(pDependencyInfo->pImageMemoryBarriers[i].image);
                const VkImageLayout nl = pDependencyInfo->pImageMemoryBarriers[i].newLayout;
                if (nl == VK_IMAGE_LAYOUT_UNDEFINED) continue;
                const uint32_t asp = static_cast<uint32_t>(
                    pDependencyInfo->pImageMemoryBarriers[i].subresourceRange.aspectMask &
                    (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
                if (h == msaa_h) {
                    g_tracked_msaa_layout.store(static_cast<int>(nl), std::memory_order_release);
                    g_tracked_msaa_aspect.store(asp, std::memory_order_release);
                } else if (h == s1x_h) {
                    g_tracked_1x_layout.store(static_cast<int>(nl), std::memory_order_release);
                    g_tracked_1x_aspect.store(asp, std::memory_order_release);
                }
            }
        }
    }
    auto real_fn = g_pfn_cmd_pipeline_barrier2.load(std::memory_order_acquire);
    if (real_fn) real_fn(cmd, pDependencyInfo);
}

void VKAPI_CALL my_vkCmdBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* pBegin, VkSubpassContents contents) {
    debug_log_render_pass("BeginRenderPass", pBegin);
    auto real_fn = g_pfn_cmd_begin_render_pass.load(std::memory_order_acquire);
    if (!real_fn) return;
    RenderPassSettings pass;
    if (scene_filter_get_pass_settings(pass) && pass.clear.enabled &&
        pBegin && pBegin->clearValueCount > 0 && pBegin->pClearValues) {
        std::vector<VkClearValue> cvs(pBegin->pClearValues, pBegin->pClearValues + pBegin->clearValueCount);
        std::memcpy(cvs[0].color.float32, pass.clear.rgba, sizeof(float) * 4);
        VkRenderPassBeginInfo mod = *pBegin;
        mod.pClearValues = cvs.data();
        real_fn(cmd, &mod, contents);
        return;
    }
    real_fn(cmd, pBegin, contents);
}

void VKAPI_CALL my_vkCmdBeginRenderPass2(VkCommandBuffer cmd, const VkRenderPassBeginInfo* pBegin,
                                          const VkSubpassBeginInfo* pSubpassBegin) {
    debug_log_render_pass("BeginRenderPass2", pBegin);
    auto real_fn = g_pfn_cmd_begin_render_pass2.load(std::memory_order_acquire);
    if (!real_fn) return;
    RenderPassSettings pass;
    if (scene_filter_get_pass_settings(pass) && pass.clear.enabled &&
        pBegin && pBegin->clearValueCount > 0 && pBegin->pClearValues) {
        std::vector<VkClearValue> cvs(pBegin->pClearValues, pBegin->pClearValues + pBegin->clearValueCount);
        std::memcpy(cvs[0].color.float32, pass.clear.rgba, sizeof(float) * 4);
        VkRenderPassBeginInfo mod = *pBegin;
        mod.pClearValues = cvs.data();
        real_fn(cmd, &mod, pSubpassBegin);
        return;
    }
    real_fn(cmd, pBegin, pSubpassBegin);
}

void emit_color_snapshot(VkCommandBuffer cmd,
                         PFN_vkCmdPipelineBarrier barrier_fn,
                         PFN_vkCmdResolveImage resolve_fn,
                         PFN_vkCmdCopyImage copy_fn,
                         VkImage src_img, VkImageLayout src_layout,
                         VkSampleCountFlagBits src_samples,
                         VkImage dst_img, uint32_t w, uint32_t h) {
    if (!barrier_fn || src_img == VK_NULL_HANDLE || dst_img == VK_NULL_HANDLE || w == 0 || h == 0) return;

    VkImageMemoryBarrier barriers[2]{};
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].oldLayout = src_layout;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].image = src_img;
    barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barriers[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].image = dst_img;
    barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barriers[1].srcAccessMask = 0;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

    barrier_fn(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 0, nullptr, 2, barriers);

    if (src_samples != VK_SAMPLE_COUNT_1_BIT && resolve_fn) {
        VkImageResolve reg{};
        reg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        reg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        reg.extent = {w, h, 1};
        resolve_fn(cmd, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    } else if (copy_fn) {
        VkImageCopy reg{};
        reg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        reg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        reg.extent = {w, h, 1};
        copy_fn(cmd, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    }

    barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].newLayout = src_layout;
    barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

    barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    barrier_fn(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                   VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 0, nullptr, 2, barriers);
}

void emit_depth_snapshot(VkCommandBuffer cmd,
                         PFN_vkCmdPipelineBarrier barrier_fn,
                         PFN_vkCmdCopyImage copy_fn,
                         VkImage src_img, VkFormat fmt, VkImageLayout src_layout,
                         VkImageAspectFlags src_tracked_aspect,
                         VkImage dst_img, uint32_t w, uint32_t h) {
    if (!barrier_fn || !copy_fn || src_img == VK_NULL_HANDLE || dst_img == VK_NULL_HANDLE || w == 0 || h == 0) return;

    const VkImageAspectFlags src_aspect = depth_barrier_aspect(fmt, src_layout, src_tracked_aspect);
    const VkImageAspectFlags dst_aspect = is_depth_stencil_format(fmt)
                                              ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                                              : VK_IMAGE_ASPECT_DEPTH_BIT;
    VkImageMemoryBarrier barriers[2]{};
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].oldLayout = src_layout;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].image = src_img;
    barriers[0].subresourceRange = {src_aspect, 0, 1, 0, 1};
    barriers[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].image = dst_img;
    barriers[1].subresourceRange = {dst_aspect, 0, 1, 0, 1};
    barriers[1].srcAccessMask = 0;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

    barrier_fn(cmd,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT,
               0, 0, nullptr, 0, nullptr, 2, barriers);

    VkImageCopy reg{};
    reg.srcSubresource = {src_aspect, 0, 0, 1};
    reg.dstSubresource = {src_aspect, 0, 0, 1};
    reg.extent = {w, h, 1};
    copy_fn(cmd, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

    barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].newLayout = src_layout;
    barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

    barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    barrier_fn(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               0, 0, nullptr, 0, nullptr, 2, barriers);
}

void VKAPI_CALL my_vkCmdBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* pInfo) {
    PFN_vkCmdBeginRendering real_fn = nullptr;
    PFN_vkCmdPipelineBarrier barrier_fn = nullptr;
    PFN_vkCmdResolveImage resolve_fn = nullptr;
    PFN_vkCmdCopyImage copy_fn = nullptr;
    VkImage c0_img = VK_NULL_HANDLE;
    VkFormat c0_fmt = VK_FORMAT_UNDEFINED;
    VkFormat c0_img_fmt = VK_FORMAT_UNDEFINED;
    uint32_t c0_w = 0, c0_h = 0;
    VkSampleCountFlagBits c0_samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageUsageFlags c0_usage = 0;
    VkImageLayout c0_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkImage d_img = VK_NULL_HANDLE;
    VkFormat d_fmt = VK_FORMAT_UNDEFINED;
    VkFormat d_img_fmt = VK_FORMAT_UNDEFINED;
    uint32_t d_w = 0, d_h = 0;
    VkSampleCountFlagBits d_samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageUsageFlags d_usage = 0;
    VkImageLayout d_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage snap_before_ui_dst = VK_NULL_HANDLE;
    VkImage snap_depth_dst = VK_NULL_HANDLE;
    VkImage snap_depth_src = VK_NULL_HANDLE;
    VkFormat snap_depth_fmt = VK_FORMAT_UNDEFINED;
    VkImageLayout snap_depth_lay = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageAspectFlags snap_depth_asp = 0;
    uint32_t snap_depth_w = 0, snap_depth_h = 0;
    bool has_pass_cfg = false;
    RenderPassSettings pass_cfg{};
    bool trigger_clear_before_ui = false;
    int resolved_pass_idx = -1;

    const uint32_t ext_w = pInfo ? pInfo->renderArea.extent.width : 0;
    const uint32_t ext_h = pInfo ? pInfo->renderArea.extent.height : 0;
    const int cam_w = g_last_camera.width;
    const int cam_h = g_last_camera.height;
    const bool matches_3d_res = (ext_w >= 320 && ext_h >= 240) &&
                                (cam_w < 320 || (std::abs(static_cast<int>(ext_w) - cam_w) <= 32 &&
                                                 std::abs(static_cast<int>(ext_h) - cam_h) <= 32));

    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        DeviceState* ds = g_devices.empty() ? nullptr : &g_devices.begin()->second;
        if (ds) {
            real_fn = ds->cmd_begin_rendering;
            barrier_fn = ds->cmd_pipeline_barrier;
            resolve_fn = ds->cmd_resolve_image;
            copy_fn = ds->cmd_copy_image;
        }
        if (pInfo && pInfo->colorAttachmentCount > 0 && pInfo->pColorAttachments) {
            c0_layout = pInfo->pColorAttachments[0].imageLayout;
            auto vit = g_image_views.find(pInfo->pColorAttachments[0].imageView);
            if (vit != g_image_views.end()) {
                c0_img = vit->second.image;
                c0_fmt = vit->second.format;
                auto iit = g_images.find(c0_img);
                if (iit != g_images.end()) {
                    c0_img_fmt = iit->second.format;
                    c0_w = iit->second.width;
                    c0_h = iit->second.height;
                    c0_samples = iit->second.samples;
                    c0_usage = iit->second.usage;
                }
            }
        }
        if (pInfo && pInfo->pDepthAttachment) {
            d_layout = pInfo->pDepthAttachment->imageLayout;
            auto vit = g_image_views.find(pInfo->pDepthAttachment->imageView);
            if (vit != g_image_views.end()) {
                d_img = vit->second.image;
                d_fmt = vit->second.format;
                auto iit = g_images.find(d_img);
                if (iit != g_images.end()) {
                    d_img_fmt = iit->second.format;
                    d_samples = iit->second.samples;
                    d_w = iit->second.width;
                    d_h = iit->second.height;
                    d_usage = iit->second.usage;
                }
            }
        }

        uint32_t sc_w = 0, sc_h = 0;
        VkFormat sc_fmt = VK_FORMAT_B8G8R8A8_SRGB;
        if (!g_swapchains.empty()) {
            sc_w = g_swapchains.begin()->second.width;
            sc_h = g_swapchains.begin()->second.height;
            sc_fmt = g_swapchains.begin()->second.format;
        }
        const bool matches_ui_res =
            matches_3d_res ||
            (sc_w >= 320 && sc_h >= 240 &&
             std::abs(static_cast<int>(ext_w) - static_cast<int>(sc_w)) <= 32 &&
             std::abs(static_cast<int>(ext_h) - static_cast<int>(sc_h)) <= 32);

        // Resolve exact pass index for this worker thread (tagged via SWCL::Commit -> ExecuteCommandStream)
        const int tls_p = g_tls_vk_frame_tag.pass_idx;
        if (!g_pass_configs.empty()) {
            if (tls_p >= 0 && static_cast<size_t>(tls_p) < g_pass_configs.size()) {
                resolved_pass_idx = tls_p;
            } else if (g_pass_configs.size() == 1) {
                resolved_pass_idx = 0;
            }
        }
        const bool is_sdr_display_target =
            pInfo && pInfo->colorAttachmentCount == 1 && c0_img != VK_NULL_HANDLE &&
            is_same_sdr_family(c0_fmt, sc_fmt) && matches_ui_res && c0_w >= 320 && c0_h >= 240 &&
            (c0_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0 && ds;
        const bool is_post_process_pass = is_sdr_display_target && (pInfo->pDepthAttachment == nullptr);

        if (resolved_pass_idx >= 0) {
            const auto& cfg = g_pass_configs[static_cast<size_t>(resolved_pass_idx)];
            auto& snap = g_pass_snaps[static_cast<size_t>(resolved_pass_idx)];
            has_pass_cfg = true;
            pass_cfg = cfg.pass_settings;

            // 1. Per-pass SDR BeforeUi & AfterUi snapshots
            // Match only the main SDR display target format family (e.g. BGRA for BGRA swapchain),
            // ignoring Panorama's RGBA offscreen/blur helper surfaces!
            if (is_sdr_display_target) {
                const bool is_first_ui_pass =
                    pInfo->pDepthAttachment != nullptr &&
                    pInfo->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
                    pInfo->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;

                if (is_post_process_pass) {
                    // CS2 runs post_process.vfx_ps into the SDR display target with no depth attachment.
                    // Capturing right at EndRendering freezes the exact BeforeUi 3D frame even when
                    // Panorama UI is split across parallel Vulkan worker command buffers!
                    if (cfg.need_before_ui &&
                        ensure_snapshot_image_locked(*ds, snap.before_ui, c0_img_fmt, c0_w, c0_h)) {
                        snap.captured_before_ui = true;
                        g_cmd_end_sdr[cmd] = {resolved_pass_idx, c0_img, c0_w, c0_h,
                                              c0_samples, c0_layout, snap.before_ui.image, true};
                    } else if (cfg.need_after_ui && !snap.after_ui_ready &&
                               ensure_snapshot_image_locked(*ds, snap.after_ui, c0_img_fmt, c0_w, c0_h)) {
                        // Fallback for cl_drawhud 0 (no UI pass runs after post_process)
                        g_cmd_end_sdr[cmd] = {resolved_pass_idx, c0_img, c0_w, c0_h,
                                              c0_samples, c0_layout, snap.after_ui.image, false};
                    }

                    // Freeze depth right after post_process (BEFORE Panorama UI clears or aliases MSAA depth!):
                    // - When MSAA depth is active, resolve all subsamples via min-sample GPU shader into a
                    //   private 1x R32_SFLOAT snapshot (works for single-pass, multi-pass, 8-bit, and EXR).
                    // - When 1x depth is active in multi-pass and no read-only HDR pass captured it yet,
                    //   copy 1x depth into snap.depth as fallback.
                    if (cfg.need_depth && !cfg.preview_depth_gpu && !snap.captured_depth) {
                        VkImageUsageFlags act_usage = 0;
                        TrackedDepth act_d = select_active_depth_locked(&act_usage);
                        if (act_d.image != VK_NULL_HANDLE && act_d.samples != VK_SAMPLE_COUNT_1_BIT &&
                            (act_usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0) {
                            if (ensure_snapshot_image_locked(*ds, snap.depth, VK_FORMAT_R32_SFLOAT,
                                                             act_d.width, act_d.height,
                                                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                                             VK_SAMPLE_COUNT_1_BIT) &&
                                snap.depth.view != VK_NULL_HANDLE) {
                                VkPipeline pipe = get_or_create_depth_pipeline_locked(
                                    *ds, VK_FORMAT_R32_SFLOAT, VK_SAMPLE_COUNT_1_BIT, DepthShaderKind::ResolveMinMs);
                                VkDescriptorSet dset = get_or_create_depth_binding_locked(
                                    *ds, act_d.image, act_d.format);
                                if (pipe != VK_NULL_HANDLE && dset != VK_NULL_HANDLE) {
                                    EndDepthPreviewJob dj{};
                                    dj.valid = true;
                                    dj.is_resolve_snapshot = true;
                                    dj.pass_idx = resolved_pass_idx;
                                    dj.target_img = snap.depth.image;
                                    dj.target_view = snap.depth.view;
                                    dj.target_old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
                                    dj.target_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                                    dj.target_final_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                                    dj.target_w = act_d.width;
                                    dj.target_h = act_d.height;
                                    dj.depth_img = act_d.image;
                                    dj.depth_fmt = act_d.format;
                                    dj.depth_layout = act_d.layout;
                                    dj.depth_aspect = act_d.aspect;
                                    dj.depth_samples = act_d.samples;
                                    dj.pipeline = pipe;
                                    dj.pipe_layout = ds->depth_gpu.pipe_layout;
                                    dj.desc_set = dset;
                                    dj.pc.width = static_cast<float>(act_d.width);
                                    dj.pc.height = static_cast<float>(act_d.height);
                                    dj.pc.sample_count = static_cast<int32_t>(act_d.samples);
                                    g_cmd_end_depth_preview[cmd] = dj;
                                    snap.captured_depth = true;
                                }
                            }
                        } else if (g_pass_configs.size() > 1 && act_d.image != VK_NULL_HANDLE &&
                                   act_d.samples == VK_SAMPLE_COUNT_1_BIT &&
                                   (act_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0 &&
                                   ensure_snapshot_image_locked(*ds, snap.depth, act_d.format, act_d.width, act_d.height,
                                                                VK_IMAGE_USAGE_SAMPLED_BIT, VK_SAMPLE_COUNT_1_BIT)) {
                            snap.captured_depth = true;
                            snap.depth_ready = true;
                            snap_depth_dst = snap.depth.image;
                            snap_depth_src = act_d.image;
                            snap_depth_fmt = act_d.format;
                            snap_depth_lay = act_d.layout;
                            snap_depth_asp = act_d.aspect;
                            snap_depth_w = act_d.width;
                            snap_depth_h = act_d.height;
                        }
                    }

                    // Zero-latency GPU depth preview: render linearized depth directly into the SDR
                    // target immediately after post_process finishes and BEFORE Panorama UI / console draw!
                    if (cfg.preview_depth_gpu && !snap.gpu_depth_preview_done) {
                        VkImageUsageFlags prev_d_usage = 0;
                        TrackedDepth prev_d = select_active_depth_locked(&prev_d_usage);
                        if (prev_d.image != VK_NULL_HANDLE && (prev_d_usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0) {
                            VkImageView target_view = pInfo->pColorAttachments[0].imageView;
                            VkImage target_img = c0_img;
                            VkFormat target_fmt = c0_fmt;
                            VkImageLayout target_layout = c0_layout;
                            VkSampleCountFlagBits target_samples = c0_samples;
                            if (pInfo->pColorAttachments[0].resolveImageView != VK_NULL_HANDLE) {
                                auto rvit = g_image_views.find(pInfo->pColorAttachments[0].resolveImageView);
                                if (rvit != g_image_views.end()) {
                                    target_view = pInfo->pColorAttachments[0].resolveImageView;
                                    target_img = rvit->second.image;
                                    target_fmt = rvit->second.format;
                                    target_layout = pInfo->pColorAttachments[0].resolveImageLayout;
                                    target_samples = VK_SAMPLE_COUNT_1_BIT;
                                }
                            }
                            const DepthShaderKind dkind = (prev_d.samples != VK_SAMPLE_COUNT_1_BIT)
                                                              ? DepthShaderKind::SampleMs
                                                              : DepthShaderKind::Sample1x;
                            VkPipeline pipe = get_or_create_depth_pipeline_locked(*ds, target_fmt, target_samples, dkind);
                            VkDescriptorSet dset = get_or_create_depth_binding_locked(
                                *ds, prev_d.image, prev_d.format);
                            if (pipe != VK_NULL_HANDLE && dset != VK_NULL_HANDLE && target_view != VK_NULL_HANDLE) {
                                EndDepthPreviewJob dj{};
                                dj.valid = true;
                                dj.is_resolve_snapshot = false;
                                dj.pass_idx = resolved_pass_idx;
                                dj.target_img = target_img;
                                dj.target_view = target_view;
                                dj.target_old_layout = target_layout;
                                dj.target_layout = target_layout;
                                dj.target_final_layout = target_layout;
                                dj.target_w = ext_w;
                                dj.target_h = ext_h;
                                dj.depth_img = prev_d.image;
                                dj.depth_fmt = prev_d.format;
                                dj.depth_layout = prev_d.layout;
                                dj.depth_aspect = prev_d.aspect;
                                dj.depth_samples = prev_d.samples;
                                dj.pipeline = pipe;
                                dj.pipe_layout = ds->depth_gpu.pipe_layout;
                                dj.desc_set = dset;

                                double depth_time = 0.0;
                                CameraState depth_cam = get_active_render_camera(depth_time);
                                const float near_z = (depth_cam.near_z > 0.01f) ? depth_cam.near_z : 4.0f;
                                const float far_z = (depth_cam.far_z > near_z + 1.0f) ? depth_cam.far_z : 10000.0f;
                                float out_near = cfg.preview_depth_val;
                                float out_far = cfg.preview_depth_val_max;
                                if (out_near == 0.0f && out_far == 0.0f) {
                                    out_near = near_z;
                                    out_far = far_z;
                                }
                                double tan_h = 1.0, tan_v = 1.0;
                                if (depth_cam.has_proj &&
                                    std::abs(depth_cam.proj[0][0]) > 1e-4 &&
                                    std::abs(depth_cam.proj[1][1]) > 1e-4) {
                                    tan_h = 1.0 / std::abs(depth_cam.proj[0][0]);
                                    tan_v = 1.0 / std::abs(depth_cam.proj[1][1]);
                                } else {
                                    const double fov_rad = depth_cam.fov * (M_PI / 180.0);
                                    const double aspect = (depth_cam.aspect_ratio > 0.01)
                                                              ? depth_cam.aspect_ratio
                                                              : (ext_h > 0 ? static_cast<double>(ext_w) / static_cast<double>(ext_h)
                                                                           : (16.0 / 9.0));
                                    tan_h = (aspect / (4.0 / 3.0)) * std::tan(0.5 * fov_rad);
                                    tan_v = tan_h / aspect;
                                }

                                dj.pc.near_z = near_z;
                                dj.pc.far_z = far_z;
                                dj.pc.normal_near = (g_main_viewport_min_depth >= 0.0f && g_main_viewport_min_depth < 0.99f)
                                                        ? g_main_viewport_min_depth : 0.0f;
                                dj.pc.normal_far = (g_main_viewport_max_depth > dj.pc.normal_near + 0.01f &&
                                                    g_main_viewport_max_depth <= 1.0f)
                                                       ? g_main_viewport_max_depth : 1.0f;
                                dj.pc.out_near = out_near;
                                dj.pc.out_far = out_far;
                                dj.pc.tan_half_h = static_cast<float>(tan_h);
                                dj.pc.tan_half_v = static_cast<float>(tan_v);
                                dj.pc.width = static_cast<float>(ext_w);
                                dj.pc.height = static_cast<float>(ext_h);
                                dj.pc.depth_mode = static_cast<int32_t>(cfg.preview_depth_mode);
                                dj.pc.depth_channels = static_cast<int32_t>(cfg.preview_depth_channels);
                                dj.pc.is_srgb = is_srgb_format(target_fmt) ? 1 : 0;
                                dj.pc.sample_count = static_cast<int32_t>(prev_d.samples);

                                g_cmd_end_depth_preview[cmd] = dj;
                                snap.gpu_depth_preview_done = true;
                            }
                        }
                    }
                } else {
                    if (is_first_ui_pass && pass_cfg.clear_before_ui.enabled && !snap.cleared_before_ui) {
                        snap.cleared_before_ui = true;
                        trigger_clear_before_ui = true;
                    }

                    // For non-present passes that need Normal (with UI), schedule an after-UI
                    // resolve/copy in my_vkCmdEndRendering.
                    if (cfg.need_after_ui &&
                        ensure_snapshot_image_locked(*ds, snap.after_ui, c0_img_fmt, c0_w, c0_h)) {
                        g_cmd_end_sdr[cmd] = {resolved_pass_idx, c0_img, c0_w, c0_h,
                                              c0_samples, c0_layout, snap.after_ui.image, false};
                    }
                }
            }
        } else {
            g_cmd_end_sdr.erase(cmd);
            g_cmd_end_depth_preview.erase(cmd);
        }

        // Zero-latency, frame-synced GPU campath overlay right after post_process and BEFORE Panorama UI!
        // Runs only during live viewing (recording handles drawCampath per-stream in capture_pass_locked).
        g_cmd_end_campath.erase(cmd);
        if (is_post_process_pass &&
            !StreamsManager::instance().is_recording() &&
            g_campath_draw.enabled &&
            g_campath.size() > 0 &&
            (g_tls_vk_frame_tag.frame_id == 0 || g_tls_vk_frame_tag.frame_id != g_last_gpu_campath_frame_id)) {
            VkImageView target_view = pInfo->pColorAttachments[0].imageView;
            VkImage target_img = c0_img;
            VkFormat target_fmt = c0_fmt;
            VkImageLayout target_layout = c0_layout;
            VkSampleCountFlagBits target_samples = c0_samples;
            if (pInfo->pColorAttachments[0].resolveImageView != VK_NULL_HANDLE) {
                auto rvit = g_image_views.find(pInfo->pColorAttachments[0].resolveImageView);
                if (rvit != g_image_views.end()) {
                    target_view = pInfo->pColorAttachments[0].resolveImageView;
                    target_img = rvit->second.image;
                    target_fmt = rvit->second.format;
                    target_layout = pInfo->pColorAttachments[0].resolveImageLayout;
                    target_samples = VK_SAMPLE_COUNT_1_BIT;
                }
            }
            VkPipeline pipe = get_or_create_campath_pipeline_locked(*ds, target_fmt, target_samples);
            if (pipe != VK_NULL_HANDLE && target_view != VK_NULL_HANDLE) {
                double cam_time = 0.0;
                CameraState cam = get_active_render_camera(cam_time);
                thread_local std::vector<CampathVertex> s_verts;
                g_campath_drawer.build_gpu_vertices(static_cast<int>(ext_w), static_cast<int>(ext_h),
                                                    cam, cam_time, s_verts);
                const size_t vcount = std::min(s_verts.size(), DeviceState::CampathGpuState::kMaxVertsPerSlot);
                if (vcount >= 3) {
                    const size_t slot = ds->campath_gpu.ring_idx++ % DeviceState::CampathGpuState::kRingSlots;
                    std::memcpy(ds->campath_gpu.vmapped[slot], s_verts.data(), vcount * sizeof(CampathVertex));
                    EndCampathJob cj{};
                    cj.valid = true;
                    cj.target_img = target_img;
                    cj.target_view = target_view;
                    cj.target_layout = target_layout;
                    cj.target_w = ext_w;
                    cj.target_h = ext_h;
                    cj.pipeline = pipe;
                    cj.pipe_layout = ds->campath_gpu.pipe_layout;
                    cj.vbuf = ds->campath_gpu.vbuf[slot];
                    cj.vert_count = static_cast<uint32_t>(vcount);
                    cj.is_srgb = is_srgb_format(target_fmt) ? 1 : 0;
                    g_cmd_end_campath[cmd] = cj;
                    g_gpu_campath_drawn_since_present = true;
                    if (g_tls_vk_frame_tag.frame_id != 0) {
                        g_last_gpu_campath_frame_id = g_tls_vk_frame_tag.frame_id;
                    }
                }
            }
        }

        // Track whether this command buffer is inside the main 3D HDR pass (for viewport minDepth/maxDepth)
        const bool is_main_hdr_pass = pInfo && pInfo->colorAttachmentCount == 1 &&
                                      pInfo->pDepthAttachment != nullptr &&
                                      is_hdr_scene_format(c0_fmt) && matches_3d_res;
        if (is_main_hdr_pass) {
            g_cmd_in_main_hdr[cmd] = true;
        } else {
            g_cmd_in_main_hdr.erase(cmd);
        }

        // Track both the unresolved MSAA 3D scene depth buffer (preferred when MSAA is active —
        // min-resolved across samples to match HLAE Texture2DMS parity) and the 1x depth buffer.
        if (pInfo && pInfo->pDepthAttachment && d_img != VK_NULL_HANDLE &&
            d_w >= 320 && d_h >= 240 && is_depth_format(d_fmt) && matches_3d_res) {
            const auto& d = *pInfo->pDepthAttachment;
            const bool is_read_only_lay =
                (d.imageLayout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ||
                 d.imageLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
                 d.imageLayout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL ||
                 d.imageLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            if (d_samples != VK_SAMPLE_COUNT_1_BIT) {
                int prio = 0;
                if (pInfo->colorAttachmentCount >= 1 && is_hdr_scene_format(c0_fmt) && is_read_only_lay) {
                    prio = 4;
                } else if (pInfo->colorAttachmentCount >= 1 && is_hdr_scene_format(c0_fmt)) {
                    prio = 3;
                } else if (pInfo->colorAttachmentCount == 0 &&
                           d.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
                           d.imageLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                    prio = 3;
                } else if (pInfo->colorAttachmentCount == 0) {
                    prio = 2;
                }

                if (prio > 0) {
                    g_frame_used_msaa_depth = true;
                }
                if (prio > 0 && prio >= g_tracked_msaa_depth.priority) {
                    const bool changed = (g_tracked_msaa_depth.image != d_img);
                    g_tracked_msaa_depth = {d_img, d_img_fmt, d_w, d_h, d.imageLayout, prio, d_samples, 0};
                    g_tracked_msaa_handle.store(reinterpret_cast<uint64_t>(d_img), std::memory_order_release);
                    if (changed) g_tracked_msaa_aspect.store(0, std::memory_order_release);
                    if (d.imageLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
                        g_tracked_msaa_layout.store(static_cast<int>(d.imageLayout), std::memory_order_release);
                    }
                } else if (g_tracked_msaa_depth.image == d_img && d.imageLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
                    g_tracked_msaa_depth.layout = d.imageLayout;
                    g_tracked_msaa_layout.store(static_cast<int>(d.imageLayout), std::memory_order_release);
                }
            } else {
                int prio = 0;
                if (pInfo->colorAttachmentCount == 0 &&
                    d.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
                    d.imageLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                    prio = 4;
                } else if (pInfo->colorAttachmentCount >= 1 && is_hdr_scene_format(c0_fmt) && is_read_only_lay) {
                    prio = 4;
                } else if (pInfo->colorAttachmentCount == 1 && is_hdr_scene_format(c0_fmt) &&
                           c0_samples == VK_SAMPLE_COUNT_1_BIT) {
                    prio = 3;
                } else if (pInfo->colorAttachmentCount >= 1 && c0_fmt == VK_FORMAT_R32_SFLOAT && is_read_only_lay) {
                    prio = 2;
                }

                if (prio > 0 && prio >= g_tracked_depth.priority) {
                    const bool changed = (g_tracked_depth.image != d_img);
                    g_tracked_depth = {d_img, d_img_fmt, d_w, d_h, d.imageLayout, prio, VK_SAMPLE_COUNT_1_BIT, 0};
                    g_last_main_depth = d_img;
                    g_last_main_depth_format = d_img_fmt;
                    g_tracked_1x_handle.store(reinterpret_cast<uint64_t>(d_img), std::memory_order_release);
                    if (changed) g_tracked_1x_aspect.store(0, std::memory_order_release);
                    if (d.imageLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
                        g_tracked_1x_layout.store(static_cast<int>(d.imageLayout), std::memory_order_release);
                    }
                } else if (g_tracked_depth.image == d_img && d.imageLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
                    g_tracked_depth.layout = d.imageLayout;
                    g_tracked_1x_layout.store(static_cast<int>(d.imageLayout), std::memory_order_release);
                }
            }

            // Multi-pass per-pass 1x depth snapshot: freeze this pass's 1x scene depth when MSAA is OFF
            // (when MSAA is ON, post_process resolves MSAA depth directly into a 1x R32_SFLOAT snapshot).
            if (resolved_pass_idx >= 0 && g_pass_configs.size() > 1 && is_read_only_lay &&
                is_hdr_scene_format(c0_fmt) && d_samples == VK_SAMPLE_COUNT_1_BIT &&
                !g_frame_used_msaa_depth && !g_last_frame_used_msaa_depth &&
                (d_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0 && ds) {
                const auto& cfg = g_pass_configs[static_cast<size_t>(resolved_pass_idx)];
                auto& snap = g_pass_snaps[static_cast<size_t>(resolved_pass_idx)];
                if (cfg.need_depth && !snap.captured_depth &&
                    ensure_snapshot_image_locked(*ds, snap.depth, d_img_fmt, d_w, d_h,
                                                 VK_IMAGE_USAGE_SAMPLED_BIT, VK_SAMPLE_COUNT_1_BIT)) {
                    snap.captured_depth = true;
                    snap.depth_ready = true;
                    snap_depth_dst = snap.depth.image;
                    snap_depth_src = d_img;
                    snap_depth_fmt = d_img_fmt;
                    snap_depth_lay = d_layout;
                    snap_depth_asp = static_cast<VkImageAspectFlags>(g_tracked_1x_aspect.load(std::memory_order_acquire));
                    snap_depth_w = d_w;
                    snap_depth_h = d_h;
                }
            }
        }

        // Debug log if requested
        if (pInfo && g_debug_frame_budget.load(std::memory_order_relaxed) > 0 && ext_w >= 320) {
            console::log_info("[VKDBG tid=%ld pass=%d] BeginRendering %ux%u c=%u C0(img=%p fmt=%d s=%d op=%d) D(img=%p fmt=%d s=%d op=%d lay=%d)\n",
                              static_cast<long>(syscall(SYS_gettid)), resolved_pass_idx,
                              ext_w, ext_h, pInfo->colorAttachmentCount,
                              reinterpret_cast<void*>(c0_img),
                              static_cast<int>(c0_fmt), static_cast<int>(c0_samples),
                              (pInfo->colorAttachmentCount > 0 && pInfo->pColorAttachments)
                                  ? static_cast<int>(pInfo->pColorAttachments[0].loadOp) : -1,
                              reinterpret_cast<void*>(d_img), static_cast<int>(d_fmt),
                              static_cast<int>(d_samples),
                              pInfo->pDepthAttachment ? static_cast<int>(pInfo->pDepthAttachment->loadOp) : -1,
                              pInfo->pDepthAttachment ? static_cast<int>(pInfo->pDepthAttachment->imageLayout) : -1);
        }
    }

    if (!real_fn) return;

    // 1. Freeze clean post-processed 3D scene BEFORE Panorama HUD/UI draws!
    if (snap_before_ui_dst != VK_NULL_HANDLE) {
        emit_color_snapshot(cmd, barrier_fn, resolve_fn, copy_fn,
                            c0_img, c0_layout, c0_samples, snap_before_ui_dst, c0_w, c0_h);
    }

    // 2. Freeze this pass's 3D depth buffer before subsequent passes overwrite it!
    if (snap_depth_dst != VK_NULL_HANDLE && snap_depth_src != VK_NULL_HANDLE) {
        emit_depth_snapshot(cmd, barrier_fn, copy_fn,
                            snap_depth_src, snap_depth_fmt, snap_depth_lay, snap_depth_asp,
                            snap_depth_dst, snap_depth_w, snap_depth_h);
    }

    if (pInfo && pInfo->colorAttachmentCount > 0 && pInfo->pColorAttachments && has_pass_cfg) {
        // 3. Main 3D HDR scene clear override (matteEntity / particlesBlack / particlesWhite / clear R G B A)
        if (pass_cfg.clear.enabled &&
            pInfo->colorAttachmentCount == 1 &&
            pInfo->pDepthAttachment != nullptr &&
            pInfo->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR &&
            pInfo->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR &&
            is_hdr_scene_format(c0_fmt) && matches_3d_res) {
            std::vector<VkRenderingAttachmentInfo> atts(
                pInfo->pColorAttachments, pInfo->pColorAttachments + pInfo->colorAttachmentCount);
            std::memcpy(atts[0].clearValue.color.float32, pass_cfg.clear.rgba, sizeof(float) * 4);
            VkRenderingInfo mod = *pInfo;
            mod.pColorAttachments = atts.data();
            real_fn(cmd, &mod);
            return;
        }

        // 4. clearBeforeUi override (hudBlack / hudWhite): clears the post-tonemap sRGB target right before HUD
        if (trigger_clear_before_ui) {
            std::vector<VkRenderingAttachmentInfo> atts(
                pInfo->pColorAttachments, pInfo->pColorAttachments + pInfo->colorAttachmentCount);
            atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            std::memcpy(atts[0].clearValue.color.float32, pass_cfg.clear_before_ui.rgba, sizeof(float) * 4);
            VkRenderingInfo mod = *pInfo;
            mod.pColorAttachments = atts.data();
            real_fn(cmd, &mod);
            return;
        }
    }

    real_fn(cmd, pInfo);
}

void VKAPI_CALL my_vkCmdEndRendering(VkCommandBuffer cmd) {
    PFN_vkCmdEndRendering real_fn = nullptr;
    PFN_vkCmdBeginRendering begin_fn = nullptr;
    PFN_vkCmdPipelineBarrier barrier_fn = nullptr;
    PFN_vkCmdResolveImage resolve_fn = nullptr;
    PFN_vkCmdCopyImage copy_fn = nullptr;
    PFN_vkCmdBindPipeline bind_pipe_fn = nullptr;
    PFN_vkCmdBindDescriptorSets bind_ds_fn = nullptr;
    PFN_vkCmdBindVertexBuffers bind_vb_fn = nullptr;
    PFN_vkCmdPushConstants push_fn = nullptr;
    PFN_vkCmdSetViewport vp_fn = nullptr;
    PFN_vkCmdSetScissor sc_fn = nullptr;
    PFN_vkCmdDraw draw_fn = nullptr;
    EndSdrSnapJob job{};
    EndDepthPreviewJob depth_job{};
    EndCampathJob campath_job{};
    bool log_gpu_preview = false;
    bool log_gpu_campath = false;
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        if (!g_devices.empty()) {
            const auto& ds = g_devices.begin()->second;
            real_fn = ds.cmd_end_rendering;
            begin_fn = ds.cmd_begin_rendering;
            barrier_fn = ds.cmd_pipeline_barrier;
            resolve_fn = ds.cmd_resolve_image;
            copy_fn = ds.cmd_copy_image;
            bind_pipe_fn = ds.cmd_bind_pipeline;
            bind_ds_fn = ds.cmd_bind_desc_sets;
            bind_vb_fn = ds.cmd_bind_vertex_buffers;
            push_fn = ds.cmd_push_constants;
            vp_fn = ds.cmd_set_viewport;
            sc_fn = ds.cmd_set_scissor;
            draw_fn = ds.cmd_draw;
        }
        g_cmd_in_main_hdr.erase(cmd);
        auto it = g_cmd_end_sdr.find(cmd);
        if (it != g_cmd_end_sdr.end()) {
            job = it->second;
            g_cmd_end_sdr.erase(it);
            if (job.pass_idx >= 0 && static_cast<size_t>(job.pass_idx) < g_pass_snaps.size()) {
                auto& ps = g_pass_snaps[static_cast<size_t>(job.pass_idx)];
                if (job.is_before_ui) ps.before_ui_ready = true;
                else ps.after_ui_ready = true;
            }
        }
        auto dit = g_cmd_end_depth_preview.find(cmd);
        if (dit != g_cmd_end_depth_preview.end()) {
            depth_job = dit->second;
            g_cmd_end_depth_preview.erase(dit);
            if (depth_job.is_resolve_snapshot) {
                if (depth_job.pass_idx >= 0 && static_cast<size_t>(depth_job.pass_idx) < g_pass_snaps.size()) {
                    g_pass_snaps[static_cast<size_t>(depth_job.pass_idx)].depth_ready = true;
                }
                if (!g_gpu_depth_resolve_logged) {
                    g_gpu_depth_resolve_logged = true;
                    log_gpu_preview = true;
                }
            } else if (!g_gpu_depth_preview_logged) {
                g_gpu_depth_preview_logged = true;
                log_gpu_preview = true;
            }
        }
        auto cit = g_cmd_end_campath.find(cmd);
        if (cit != g_cmd_end_campath.end()) {
            campath_job = cit->second;
            g_cmd_end_campath.erase(cit);
            if (!g_gpu_campath_logged) {
                g_gpu_campath_logged = true;
                log_gpu_campath = true;
            }
        }
    }
    if (real_fn) real_fn(cmd);

    if (job.dst_img != VK_NULL_HANDLE) {
        emit_color_snapshot(cmd, barrier_fn, resolve_fn, copy_fn,
                            job.src_img, job.layout, job.samples, job.dst_img, job.w, job.h);
    }

    if (depth_job.valid && begin_fn && real_fn && barrier_fn && bind_pipe_fn &&
        bind_ds_fn && push_fn && vp_fn && sc_fn && draw_fn) {
        const VkImageAspectFlags d_aspect =
            depth_barrier_aspect(depth_job.depth_fmt, depth_job.depth_layout, depth_job.depth_aspect);
        const bool need_d_transition = (depth_job.depth_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        VkImageMemoryBarrier pre[2]{};
        pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        pre[0].oldLayout = depth_job.depth_layout;
        pre[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[0].image = depth_job.depth_img;
        pre[0].subresourceRange = {d_aspect, 0, 1, 0, 1};
        pre[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        pre[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        pre[1].oldLayout = depth_job.target_old_layout;
        pre[1].newLayout = depth_job.target_layout;
        pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[1].image = depth_job.target_img;
        pre[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        pre[1].srcAccessMask = depth_job.is_resolve_snapshot
                                   ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT)
                                   : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        pre[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        barrier_fn(cmd,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   0, 0, nullptr, 0, nullptr, 2, pre);

        VkRenderingAttachmentInfo color_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color_att.imageView = depth_job.target_view;
        color_att.imageLayout = depth_job.target_layout;
        color_att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {depth_job.target_w, depth_job.target_h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color_att;

        begin_fn(cmd, &ri);
        bind_pipe_fn(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depth_job.pipeline);

        VkViewport vp{};
        vp.x = 0.0f;
        vp.y = 0.0f;
        vp.width = static_cast<float>(depth_job.target_w);
        vp.height = static_cast<float>(depth_job.target_h);
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
        vp_fn(cmd, 0, 1, &vp);

        VkRect2D sc{{0, 0}, {depth_job.target_w, depth_job.target_h}};
        sc_fn(cmd, 0, 1, &sc);

        bind_ds_fn(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depth_job.pipe_layout, 0, 1, &depth_job.desc_set, 0, nullptr);
        push_fn(cmd, depth_job.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                sizeof(DepthPreviewPushConstants), &depth_job.pc);
        draw_fn(cmd, 3, 1, 0, 0);
        real_fn(cmd);

        VkImageMemoryBarrier post[2]{};
        uint32_t post_cnt = 0;
        post[post_cnt].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        post[post_cnt].oldLayout = depth_job.target_layout;
        post[post_cnt].newLayout = depth_job.target_final_layout;
        post[post_cnt].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post[post_cnt].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post[post_cnt].image = depth_job.target_img;
        post[post_cnt].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        post[post_cnt].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        post[post_cnt].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        ++post_cnt;

        if (need_d_transition) {
            post[post_cnt].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            post[post_cnt].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            post[post_cnt].newLayout = depth_job.depth_layout;
            post[post_cnt].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post[post_cnt].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post[post_cnt].image = depth_job.depth_img;
            post[post_cnt].subresourceRange = {d_aspect, 0, 1, 0, 1};
            post[post_cnt].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            post[post_cnt].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                           VK_ACCESS_SHADER_READ_BIT;
            ++post_cnt;
        }

        barrier_fn(cmd,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   0, 0, nullptr, 0, nullptr, post_cnt, post);

        if (log_gpu_preview) {
            if (depth_job.is_resolve_snapshot) {
                console::log_info("GPU MSAA depth min-resolve snapshot active (before Panorama UI): %ux%u d_img=%p fmt=%d samples=%d lay=%d -> R32F\n",
                                  depth_job.target_w, depth_job.target_h,
                                  reinterpret_cast<void*>(depth_job.depth_img),
                                  static_cast<int>(depth_job.depth_fmt),
                                  static_cast<int>(depth_job.depth_samples),
                                  static_cast<int>(depth_job.depth_layout));
            } else {
                console::log_info("GPU depth preview active (before Panorama UI): %ux%u d_img=%p fmt=%d samples=%d srgb=%d vpD=[%.4f,%.4f]\n",
                                  depth_job.target_w, depth_job.target_h,
                                  reinterpret_cast<void*>(depth_job.depth_img),
                                  static_cast<int>(depth_job.depth_fmt),
                                  static_cast<int>(depth_job.depth_samples),
                                  depth_job.pc.is_srgb,
                                  depth_job.pc.normal_near, depth_job.pc.normal_far);
            }
        }
    }

    if (campath_job.valid && begin_fn && real_fn && barrier_fn && bind_pipe_fn &&
        bind_vb_fn && push_fn && vp_fn && sc_fn && draw_fn) {
        VkImageMemoryBarrier pre{};
        pre.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        pre.oldLayout = campath_job.target_layout;
        pre.newLayout = campath_job.target_layout;
        pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre.image = campath_job.target_img;
        pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        pre.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        pre.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        barrier_fn(cmd,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   0, 0, nullptr, 0, nullptr, 1, &pre);

        VkRenderingAttachmentInfo color_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color_att.imageView = campath_job.target_view;
        color_att.imageLayout = campath_job.target_layout;
        color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {campath_job.target_w, campath_job.target_h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color_att;

        begin_fn(cmd, &ri);
        bind_pipe_fn(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, campath_job.pipeline);

        VkViewport vp{};
        vp.x = 0.0f;
        vp.y = 0.0f;
        vp.width = static_cast<float>(campath_job.target_w);
        vp.height = static_cast<float>(campath_job.target_h);
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
        vp_fn(cmd, 0, 1, &vp);

        VkRect2D sc{{0, 0}, {campath_job.target_w, campath_job.target_h}};
        sc_fn(cmd, 0, 1, &sc);

        VkDeviceSize vb_off = 0;
        bind_vb_fn(cmd, 0, 1, &campath_job.vbuf, &vb_off);
        push_fn(cmd, campath_job.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                sizeof(int32_t), &campath_job.is_srgb);
        draw_fn(cmd, campath_job.vert_count, 1, 0, 0);
        real_fn(cmd);

        VkImageMemoryBarrier post{};
        post.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        post.oldLayout = campath_job.target_layout;
        post.newLayout = campath_job.target_layout;
        post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post.image = campath_job.target_img;
        post.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        post.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        post.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

        barrier_fn(cmd,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   0, 0, nullptr, 0, nullptr, 1, &post);

        if (log_gpu_campath) {
            console::log_info("GPU campath overlay active (before Panorama UI): %ux%u verts=%u srgb=%d\n",
                              campath_job.target_w, campath_job.target_h,
                              campath_job.vert_count, campath_job.is_srgb);
        }
    }
}

void record_viewport_locked(VkCommandBuffer cmd, uint32_t viewportCount, const VkViewport* pViewports) {
    if (!pViewports || viewportCount == 0) return;
    const VkViewport& vp = pViewports[0];
    auto it = g_cmd_in_main_hdr.find(cmd);
    const bool in_hdr = (it != g_cmd_in_main_hdr.end() && it->second);
    if (g_debug_frame_budget.load(std::memory_order_relaxed) > 0 && vp.width >= 320.0f) {
        console::log_info("[VKDBG tid=%ld pass=%d] SetViewport inHdr=%d %.0fx%.0f depth=[%.6f, %.6f]\n",
                          static_cast<long>(syscall(SYS_gettid)), g_tls_vk_frame_tag.pass_idx,
                          in_hdr ? 1 : 0, vp.width, std::abs(vp.height), vp.minDepth, vp.maxDepth);
    }
    if (in_hdr && vp.width >= 320.0f && std::abs(vp.height) >= 240.0f &&
        vp.minDepth >= 0.0f && vp.minDepth < 0.5f &&
        vp.maxDepth > 0.5f && vp.maxDepth <= 1.0f) {
        // CS2 splits world depth [minDepth, maxDepth] (e.g. [0.0, 0.90] or [0.0, 0.95]) from 3D skybox (maxDepth, 1.0].
        // Never let a subsequent full-screen [0.0, 1.0] HDR post pass overwrite a detected split world viewport!
        if (vp.maxDepth < 0.9999f) {
            g_main_viewport_min_depth = vp.minDepth;
            g_main_viewport_max_depth = vp.maxDepth;
            g_has_split_viewport = true;
        } else if (!g_has_split_viewport) {
            g_main_viewport_min_depth = vp.minDepth;
            g_main_viewport_max_depth = vp.maxDepth;
        }
    }
}

void VKAPI_CALL my_vkCmdSetViewport(VkCommandBuffer cmd, uint32_t firstViewport,
                                    uint32_t viewportCount, const VkViewport* pViewports) {
    auto real_fn = g_pfn_cmd_set_viewport.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        record_viewport_locked(cmd, viewportCount, pViewports);
    }
    if (real_fn) real_fn(cmd, firstViewport, viewportCount, pViewports);
}

void VKAPI_CALL my_vkCmdSetViewportWithCount(VkCommandBuffer cmd, uint32_t viewportCount,
                                             const VkViewport* pViewports) {
    auto real_fn = g_pfn_cmd_set_viewport_with_count.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        record_viewport_locked(cmd, viewportCount, pViewports);
    }
    if (real_fn) real_fn(cmd, viewportCount, pViewports);
}

void VKAPI_CALL my_vkCmdDraw(VkCommandBuffer cmd, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    if (g_tls_draw_block.block_color && g_tls_draw_block.block_depth) return;
    auto real_fn = g_pfn_cmd_draw.load(std::memory_order_acquire);
    if (real_fn) real_fn(cmd, vc, ic, fv, fi);
}

void VKAPI_CALL my_vkCmdDrawIndexed(VkCommandBuffer cmd, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo, uint32_t finst) {
    if (g_tls_draw_block.block_color && g_tls_draw_block.block_depth) return;
    auto real_fn = g_pfn_cmd_draw_indexed.load(std::memory_order_acquire);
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
    TrackedDepth td{};
    float vp_min_d = 0.0f;
    float vp_max_d = 1.0f;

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

        // Use the active 3D scene depth image (MSAA preferred when active, 1x fallback otherwise)
        td = select_active_depth_locked();
        vp_min_d = g_main_viewport_min_depth;
        vp_max_d = g_main_viewport_max_depth;
    }

    if (g_debug_frame_budget.load(std::memory_order_relaxed) > 0) {
        console::log_info("[VKDBG tid=%ld] QueuePresentKHR sc_img=%p %ux%u\n",
                          static_cast<long>(syscall(SYS_gettid)),
                          reinterpret_cast<void*>(sc_img), w, h);
        g_debug_frame_budget.fetch_sub(1, std::memory_order_relaxed);
    }

    bool should_present = true;
    if (dev != VK_NULL_HANDLE && sc_img != VK_NULL_HANDLE && w > 0 && h > 0) {
        should_present = StreamsManager::instance().on_vulkan_present(
            dev, phys, queue, family, sc_img, sc_fmt, w, h,
            td.image, td.format, td.width, td.height, td.layout, vp_min_d, vp_max_d);
    }

    {
        std::lock_guard<std::mutex> lk(g_vk_mutex);
        g_last_frame_used_msaa_depth = g_frame_used_msaa_depth;
        g_frame_used_msaa_depth = false;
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
        if (std::strcmp(name, "vkCreateImageView") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateImageView);
        if (std::strcmp(name, "vkDestroyImageView") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroyImageView);
        if (std::strcmp(name, "vkCreateRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateRenderPass);
        if (std::strcmp(name, "vkCreateRenderPass2") == 0 || std::strcmp(name, "vkCreateRenderPass2KHR") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateRenderPass2);
        if (std::strcmp(name, "vkDestroyRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroyRenderPass);
        if (std::strcmp(name, "vkCreateFramebuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateFramebuffer);
        if (std::strcmp(name, "vkDestroyFramebuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroyFramebuffer);
        if (std::strcmp(name, "vkCmdClearColorImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdClearColorImage);
        if (std::strcmp(name, "vkCmdClearAttachments") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdClearAttachments);
        if (std::strcmp(name, "vkCmdResolveImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdResolveImage);
        if (std::strcmp(name, "vkCmdBeginRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRenderPass);
        if (std::strcmp(name, "vkCmdBeginRenderPass2") == 0 || std::strcmp(name, "vkCmdBeginRenderPass2KHR") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRenderPass2);
        if (std::strcmp(name, "vkCmdBeginRendering") == 0 || std::strcmp(name, "vkCmdBeginRenderingKHR") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRendering);
        if (std::strcmp(name, "vkCmdEndRendering") == 0 || std::strcmp(name, "vkCmdEndRenderingKHR") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdEndRendering);
        if (std::strcmp(name, "vkCmdSetViewport") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdSetViewport);
        if (std::strcmp(name, "vkCmdSetViewportWithCount") == 0 ||
            std::strcmp(name, "vkCmdSetViewportWithCountEXT") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdSetViewportWithCount);
        if (std::strcmp(name, "vkCmdPipelineBarrier") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdPipelineBarrier);
        if (std::strcmp(name, "vkCmdPipelineBarrier2") == 0 ||
            std::strcmp(name, "vkCmdPipelineBarrier2KHR") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdPipelineBarrier2);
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
    if (std::strcmp(name, "vkCreateImageView") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateImageView);
    if (std::strcmp(name, "vkDestroyImageView") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroyImageView);
    if (std::strcmp(name, "vkCreateRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateRenderPass);
    if (std::strcmp(name, "vkCreateRenderPass2") == 0 || std::strcmp(name, "vkCreateRenderPass2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateRenderPass2);
    if (std::strcmp(name, "vkDestroyRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroyRenderPass);
    if (std::strcmp(name, "vkCreateFramebuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCreateFramebuffer);
    if (std::strcmp(name, "vkDestroyFramebuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkDestroyFramebuffer);
    if (std::strcmp(name, "vkCmdClearColorImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdClearColorImage);
    if (std::strcmp(name, "vkCmdClearAttachments") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdClearAttachments);
    if (std::strcmp(name, "vkCmdResolveImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdResolveImage);
    if (std::strcmp(name, "vkCmdBeginRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRenderPass);
    if (std::strcmp(name, "vkCmdBeginRenderPass2") == 0 || std::strcmp(name, "vkCmdBeginRenderPass2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRenderPass2);
    if (std::strcmp(name, "vkCmdBeginRendering") == 0 || std::strcmp(name, "vkCmdBeginRenderingKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdBeginRendering);
    if (std::strcmp(name, "vkCmdEndRendering") == 0 || std::strcmp(name, "vkCmdEndRenderingKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdEndRendering);
    if (std::strcmp(name, "vkCmdSetViewport") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdSetViewport);
    if (std::strcmp(name, "vkCmdSetViewportWithCount") == 0 ||
        std::strcmp(name, "vkCmdSetViewportWithCountEXT") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdSetViewportWithCount);
    if (std::strcmp(name, "vkCmdPipelineBarrier") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdPipelineBarrier);
    if (std::strcmp(name, "vkCmdPipelineBarrier2") == 0 ||
        std::strcmp(name, "vkCmdPipelineBarrier2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&vk_hook::my_vkCmdPipelineBarrier2);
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
    st.depth_tracked = (vk_hook::g_tracked_msaa_depth.image != VK_NULL_HANDLE ||
                        vk_hook::g_tracked_depth.image != VK_NULL_HANDLE ||
                        vk_hook::g_last_main_depth != VK_NULL_HANDLE);
    return st;
}

void vulkan_streams_on_level_init() {
    vk_hook::g_level_init_gen.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(vk_hook::g_vk_mutex);
    vk_hook::g_tracked_depth = vk_hook::TrackedDepth{};
    vk_hook::g_tracked_msaa_depth = vk_hook::TrackedDepth{};
    vk_hook::g_tracked_msaa_handle.store(0, std::memory_order_release);
    vk_hook::g_tracked_msaa_layout.store(static_cast<int>(VK_IMAGE_LAYOUT_UNDEFINED), std::memory_order_release);
    vk_hook::g_tracked_msaa_aspect.store(0, std::memory_order_release);
    vk_hook::g_tracked_1x_handle.store(0, std::memory_order_release);
    vk_hook::g_tracked_1x_layout.store(static_cast<int>(VK_IMAGE_LAYOUT_UNDEFINED), std::memory_order_release);
    vk_hook::g_tracked_1x_aspect.store(0, std::memory_order_release);
    vk_hook::g_frame_used_msaa_depth = false;
    vk_hook::g_last_frame_used_msaa_depth = false;
    vk_hook::g_has_split_viewport = false;
    vk_hook::g_main_viewport_min_depth = 0.0f;
    vk_hook::g_main_viewport_max_depth = 1.0f;
    vk_hook::g_main_viewport_logged = false;
    if (vk_hook::is_vk_debug_enabled()) {
        vk_hook::g_debug_frame_budget.store(3, std::memory_order_relaxed);
    }
}

int vulkan_streams_get_engine_pass_idx() {
    return vk_hook::g_engine_active_pass_idx.load(std::memory_order_acquire);
}

void vulkan_streams_set_engine_camera(const CameraState& cam, double cur_time) {
    std::lock_guard<std::mutex> lk(vk_hook::g_stream_tag_mutex);
    vk_hook::g_engine_cam_snap = cam;
    vk_hook::g_engine_cam_time = cur_time;
    vk_hook::g_engine_has_cam = true;
    ++vk_hook::g_engine_cam_frame_id;
}

void vulkan_streams_tag_command_stream(void* cmd_stream, int pass_idx) {
    if (!cmd_stream) return;
    std::lock_guard<std::mutex> lk(vk_hook::g_stream_tag_mutex);
    if (vk_hook::g_stream_to_tag.size() > 4096) {
        vk_hook::g_stream_to_tag.clear();
    }
    vk_hook::TaggedStreamEntry entry{};
    entry.tag.pass_idx = pass_idx;
    entry.tag.has_cam = vk_hook::g_engine_has_cam;
    entry.tag.cam = vk_hook::g_engine_cam_snap;
    entry.tag.cur_time = vk_hook::g_engine_cam_time;
    entry.tag.frame_id = vk_hook::g_engine_cam_frame_id;
    vk_hook::g_stream_to_tag[cmd_stream] = entry;
}

FrameCameraTag vulkan_streams_consume_command_stream(void* cmd_stream) {
    FrameCameraTag out{};
    if (!cmd_stream) return out;
    std::lock_guard<std::mutex> lk(vk_hook::g_stream_tag_mutex);
    auto it = vk_hook::g_stream_to_tag.find(cmd_stream);
    if (it == vk_hook::g_stream_to_tag.end()) return out;
    out = it->second.tag;
    vk_hook::g_stream_to_tag.erase(it);
    if (out.has_cam) {
        vk_hook::g_render_last_cam = out.cam;
        vk_hook::g_render_last_time = out.cur_time;
        vk_hook::g_render_has_cam = true;
    }
    return out;
}

FrameCameraTag vulkan_streams_swap_tls_frame_tag(const FrameCameraTag& new_tag) {
    FrameCameraTag prev = vk_hook::g_tls_vk_frame_tag;
    vk_hook::g_tls_vk_frame_tag = new_tag;
    return prev;
}

// ===========================================================================
// StreamsManager Implementation
// ===========================================================================
namespace {

constexpr unsigned kRecordPathAllowed =
    OPV_RecordPath | OPV_Take | OPV_TakeNumber | OPV_Tick | OPV_Time;

void resample_rgba8_bilinear(const uint8_t* src, uint32_t sw, uint32_t sh,
                             std::vector<uint8_t>& dst, uint32_t dw, uint32_t dh) {
    dst.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4);
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
    if (sw == dw && sh == dh) {
        std::memcpy(dst.data(), src, dst.size());
        return;
    }
    const double sx_scale = static_cast<double>(sw) / static_cast<double>(dw);
    const double sy_scale = static_cast<double>(sh) / static_cast<double>(dh);
    for (uint32_t y = 0; y < dh; ++y) {
        double fy = (static_cast<double>(y) + 0.5) * sy_scale - 0.5;
        int y0 = static_cast<int>(std::floor(fy));
        double wy = fy - y0;
        int y1 = std::clamp(y0 + 1, 0, static_cast<int>(sh) - 1);
        y0 = std::clamp(y0, 0, static_cast<int>(sh) - 1);
        const uint8_t* r0 = src + static_cast<size_t>(y0) * sw * 4;
        const uint8_t* r1 = src + static_cast<size_t>(y1) * sw * 4;
        uint8_t* drow = dst.data() + static_cast<size_t>(y) * dw * 4;
        for (uint32_t x = 0; x < dw; ++x) {
            double fx = (static_cast<double>(x) + 0.5) * sx_scale - 0.5;
            int x0 = static_cast<int>(std::floor(fx));
            double wx = fx - x0;
            int x1 = std::clamp(x0 + 1, 0, static_cast<int>(sw) - 1);
            x0 = std::clamp(x0, 0, static_cast<int>(sw) - 1);
            const uint8_t* p00 = r0 + static_cast<size_t>(x0) * 4;
            const uint8_t* p10 = r0 + static_cast<size_t>(x1) * 4;
            const uint8_t* p01 = r1 + static_cast<size_t>(x0) * 4;
            const uint8_t* p11 = r1 + static_cast<size_t>(x1) * 4;
            const double w00 = (1.0 - wx) * (1.0 - wy);
            const double w10 = wx * (1.0 - wy);
            const double w01 = (1.0 - wx) * wy;
            const double w11 = wx * wy;
            for (int c = 0; c < 4; ++c) {
                double v = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
                drow[x * 4 + c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
            }
        }
    }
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
    if (vk_device_ != VK_NULL_HANDLE && vk_device_ != device) release_vk_helpers();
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

        for (size_t i = 0; i < kReadbackRingSlots; ++i) {
            ds->alloc_cmd_bufs(device, &cbai, &ring_slots_[i].cmd_buf);
            ds->create_fence(device, &fci, nullptr, &ring_slots_[i].fence);
        }
        vk_device_ = device;
    }

    if (min_bytes > 0 && vk_staging_size_ < min_bytes) {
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
        mai.memoryTypeIndex = vk_hook::find_memory_type(
            phys_dev, mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mai.memoryTypeIndex == UINT32_MAX) {
            mai.memoryTypeIndex = vk_hook::find_memory_type(
                phys_dev, mr.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        if (mai.memoryTypeIndex == UINT32_MAX) {
            mai.memoryTypeIndex = vk_hook::find_memory_type(phys_dev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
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
    flush_pending_readbacks_locked();
    {
        std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
        vk_hook::destroy_snapshot_images_locked(vk_device_);
    }
    if (auto* ds = vk_hook::find_device(vk_device_)) {
        for (size_t i = 0; i < kReadbackRingSlots; ++i) {
            auto& s = ring_slots_[i];
            if (s.mapped) ds->unmap_memory(vk_device_, s.mem);
            if (s.buf) ds->destroy_buffer(vk_device_, s.buf, nullptr);
            if (s.mem) ds->free_memory(vk_device_, s.mem, nullptr);
            if (s.fence) ds->destroy_fence(vk_device_, s.fence, nullptr);
            s = ReadbackSlot{};
        }
        if (vk_depth_out_view_ && ds->destroy_image_view) ds->destroy_image_view(vk_device_, vk_depth_out_view_, nullptr);
        if (vk_depth_out_img_ && ds->destroy_image) ds->destroy_image(vk_device_, vk_depth_out_img_, nullptr);
        if (vk_depth_out_mem_ && ds->free_memory) ds->free_memory(vk_device_, vk_depth_out_mem_, nullptr);
        if (vk_depth_resolve_view_ && ds->destroy_image_view) ds->destroy_image_view(vk_device_, vk_depth_resolve_view_, nullptr);
        if (vk_depth_resolve_img_ && ds->destroy_image) ds->destroy_image(vk_device_, vk_depth_resolve_img_, nullptr);
        if (vk_depth_resolve_mem_ && ds->free_memory) ds->free_memory(vk_device_, vk_depth_resolve_mem_, nullptr);
        if (vk_staging_mapped_) ds->unmap_memory(vk_device_, vk_staging_mem_);
        if (vk_staging_buf_) ds->destroy_buffer(vk_device_, vk_staging_buf_, nullptr);
        if (vk_staging_mem_) ds->free_memory(vk_device_, vk_staging_mem_, nullptr);
        if (vk_fence_) ds->destroy_fence(vk_device_, vk_fence_, nullptr);
        if (vk_cmd_pool_) ds->destroy_cmd_pool(vk_device_, vk_cmd_pool_, nullptr);
    } else {
        for (size_t i = 0; i < kReadbackRingSlots; ++i) ring_slots_[i] = ReadbackSlot{};
    }
    vk_depth_out_img_ = VK_NULL_HANDLE;
    vk_depth_out_mem_ = VK_NULL_HANDLE;
    vk_depth_out_view_ = VK_NULL_HANDLE;
    vk_depth_out_w_ = 0;
    vk_depth_out_h_ = 0;
    vk_depth_resolve_img_ = VK_NULL_HANDLE;
    vk_depth_resolve_mem_ = VK_NULL_HANDLE;
    vk_depth_resolve_view_ = VK_NULL_HANDLE;
    vk_depth_resolve_w_ = 0;
    vk_depth_resolve_h_ = 0;
    ring_cursor_ = 0;
    vk_device_ = VK_NULL_HANDLE;
    vk_cmd_pool_ = VK_NULL_HANDLE;
    vk_cmd_buf_ = VK_NULL_HANDLE;
    vk_fence_ = VK_NULL_HANDLE;
    vk_staging_buf_ = VK_NULL_HANDLE;
    vk_staging_mem_ = VK_NULL_HANDLE;
    vk_staging_mapped_ = nullptr;
    vk_staging_size_ = 0;
}

bool StreamsManager::ensure_ring_slot_buffer(VkDevice device, VkPhysicalDevice phys_dev,
                                             ReadbackSlot& slot, size_t min_bytes) {
    if (min_bytes == 0) return false;
    if (slot.mapped && slot.capacity >= min_bytes) return true;
    auto* ds = vk_hook::find_device(device);
    if (!ds) return false;

    if (slot.mapped) { ds->unmap_memory(device, slot.mem); slot.mapped = nullptr; }
    if (slot.buf) { ds->destroy_buffer(device, slot.buf, nullptr); slot.buf = VK_NULL_HANDLE; }
    if (slot.mem) { ds->free_memory(device, slot.mem, nullptr); slot.mem = VK_NULL_HANDLE; }
    slot.capacity = 0;
    slot.coherent = true;

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = min_bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (ds->create_buffer(device, &bci, nullptr, &slot.buf) != VK_SUCCESS) return false;

    VkMemoryRequirements mr{};
    ds->get_buffer_mem_req(device, slot.buf, &mr);

    uint32_t mem_idx = vk_hook::find_memory_type(
        phys_dev, mr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    bool is_coherent = true;
    if (mem_idx == UINT32_MAX) {
        mem_idx = vk_hook::find_memory_type(
            phys_dev, mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (mem_idx == UINT32_MAX) {
        mem_idx = vk_hook::find_memory_type(
            phys_dev, mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        is_coherent = false;
    }
    if (mem_idx == UINT32_MAX) {
        mem_idx = vk_hook::find_memory_type(phys_dev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        is_coherent = false;
    }
    if (mem_idx == UINT32_MAX) {
        ds->destroy_buffer(device, slot.buf, nullptr);
        slot.buf = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_idx;
    if (ds->alloc_memory(device, &mai, nullptr, &slot.mem) != VK_SUCCESS) {
        ds->destroy_buffer(device, slot.buf, nullptr);
        slot.buf = VK_NULL_HANDLE;
        return false;
    }
    if (ds->bind_buffer_mem(device, slot.buf, slot.mem, 0) != VK_SUCCESS) {
        ds->free_memory(device, slot.mem, nullptr);
        ds->destroy_buffer(device, slot.buf, nullptr);
        slot.mem = VK_NULL_HANDLE;
        slot.buf = VK_NULL_HANDLE;
        return false;
    }
    if (ds->map_memory(device, slot.mem, 0, min_bytes, 0, &slot.mapped) != VK_SUCCESS || !slot.mapped) {
        ds->free_memory(device, slot.mem, nullptr);
        ds->destroy_buffer(device, slot.buf, nullptr);
        slot.mem = VK_NULL_HANDLE;
        slot.buf = VK_NULL_HANDLE;
        slot.mapped = nullptr;
        return false;
    }
    slot.capacity = min_bytes;
    slot.coherent = is_coherent;
    return true;
}

bool StreamsManager::ensure_depth_out_target(VkDevice device, VkPhysicalDevice phys_dev,
                                             uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return false;
    if (vk_depth_out_img_ != VK_NULL_HANDLE && vk_depth_out_view_ != VK_NULL_HANDLE &&
        vk_depth_out_w_ == width && vk_depth_out_h_ == height) {
        return true;
    }
    auto* ds = vk_hook::find_device(device);
    if (!ds || !ds->create_image || !ds->create_image_view || !ds->get_image_mem_req ||
        !ds->alloc_memory || !ds->bind_image_mem) {
        return false;
    }
    // Wait for any in-flight slot that may still be rendering into the old target before destroying it.
    flush_pending_readbacks_locked();
    if (vk_depth_out_view_ && ds->destroy_image_view) ds->destroy_image_view(device, vk_depth_out_view_, nullptr);
    if (vk_depth_out_img_ && ds->destroy_image) ds->destroy_image(device, vk_depth_out_img_, nullptr);
    if (vk_depth_out_mem_ && ds->free_memory) ds->free_memory(device, vk_depth_out_mem_, nullptr);
    vk_depth_out_view_ = VK_NULL_HANDLE;
    vk_depth_out_img_ = VK_NULL_HANDLE;
    vk_depth_out_mem_ = VK_NULL_HANDLE;
    vk_depth_out_w_ = 0;
    vk_depth_out_h_ = 0;

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (ds->create_image(device, &ici, nullptr, &vk_depth_out_img_) != VK_SUCCESS) return false;

    VkMemoryRequirements mr{};
    ds->get_image_mem_req(device, vk_depth_out_img_, &mr);
    uint32_t mem_idx = vk_hook::find_memory_type(phys_dev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_idx == UINT32_MAX) mem_idx = vk_hook::find_memory_type(phys_dev, mr.memoryTypeBits, 0);
    if (mem_idx == UINT32_MAX) {
        ds->destroy_image(device, vk_depth_out_img_, nullptr);
        vk_depth_out_img_ = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_idx;
    if (ds->alloc_memory(device, &mai, nullptr, &vk_depth_out_mem_) != VK_SUCCESS ||
        ds->bind_image_mem(device, vk_depth_out_img_, vk_depth_out_mem_, 0) != VK_SUCCESS) {
        if (vk_depth_out_mem_) ds->free_memory(device, vk_depth_out_mem_, nullptr);
        ds->destroy_image(device, vk_depth_out_img_, nullptr);
        vk_depth_out_mem_ = VK_NULL_HANDLE;
        vk_depth_out_img_ = VK_NULL_HANDLE;
        return false;
    }

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = vk_depth_out_img_;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = VK_FORMAT_B8G8R8A8_UNORM;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (ds->create_image_view(device, &ivci, nullptr, &vk_depth_out_view_) != VK_SUCCESS) {
        ds->free_memory(device, vk_depth_out_mem_, nullptr);
        ds->destroy_image(device, vk_depth_out_img_, nullptr);
        vk_depth_out_mem_ = VK_NULL_HANDLE;
        vk_depth_out_img_ = VK_NULL_HANDLE;
        vk_depth_out_view_ = VK_NULL_HANDLE;
        return false;
    }

    vk_depth_out_w_ = width;
    vk_depth_out_h_ = height;
    return true;
}

bool StreamsManager::ensure_depth_resolve_target(VkDevice device, VkPhysicalDevice phys_dev,
                                                 uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return false;
    if (vk_depth_resolve_img_ != VK_NULL_HANDLE && vk_depth_resolve_view_ != VK_NULL_HANDLE &&
        vk_depth_resolve_w_ == width && vk_depth_resolve_h_ == height) {
        return true;
    }
    auto* ds = vk_hook::find_device(device);
    if (!ds || !ds->create_image || !ds->create_image_view || !ds->get_image_mem_req ||
        !ds->alloc_memory || !ds->bind_image_mem) {
        return false;
    }
    flush_pending_readbacks_locked();
    if (vk_depth_resolve_view_ && ds->destroy_image_view) ds->destroy_image_view(device, vk_depth_resolve_view_, nullptr);
    if (vk_depth_resolve_img_ && ds->destroy_image) ds->destroy_image(device, vk_depth_resolve_img_, nullptr);
    if (vk_depth_resolve_mem_ && ds->free_memory) ds->free_memory(device, vk_depth_resolve_mem_, nullptr);
    vk_depth_resolve_view_ = VK_NULL_HANDLE;
    vk_depth_resolve_img_ = VK_NULL_HANDLE;
    vk_depth_resolve_mem_ = VK_NULL_HANDLE;
    vk_depth_resolve_w_ = 0;
    vk_depth_resolve_h_ = 0;

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R32_SFLOAT;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (ds->create_image(device, &ici, nullptr, &vk_depth_resolve_img_) != VK_SUCCESS) return false;

    VkMemoryRequirements mr{};
    ds->get_image_mem_req(device, vk_depth_resolve_img_, &mr);
    uint32_t mem_idx = vk_hook::find_memory_type(phys_dev, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_idx == UINT32_MAX) mem_idx = vk_hook::find_memory_type(phys_dev, mr.memoryTypeBits, 0);
    if (mem_idx == UINT32_MAX) {
        ds->destroy_image(device, vk_depth_resolve_img_, nullptr);
        vk_depth_resolve_img_ = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_idx;
    if (ds->alloc_memory(device, &mai, nullptr, &vk_depth_resolve_mem_) != VK_SUCCESS ||
        ds->bind_image_mem(device, vk_depth_resolve_img_, vk_depth_resolve_mem_, 0) != VK_SUCCESS) {
        if (vk_depth_resolve_mem_) ds->free_memory(device, vk_depth_resolve_mem_, nullptr);
        ds->destroy_image(device, vk_depth_resolve_img_, nullptr);
        vk_depth_resolve_mem_ = VK_NULL_HANDLE;
        vk_depth_resolve_img_ = VK_NULL_HANDLE;
        return false;
    }

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = vk_depth_resolve_img_;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = VK_FORMAT_R32_SFLOAT;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (ds->create_image_view(device, &ivci, nullptr, &vk_depth_resolve_view_) != VK_SUCCESS) {
        ds->free_memory(device, vk_depth_resolve_mem_, nullptr);
        ds->destroy_image(device, vk_depth_resolve_img_, nullptr);
        vk_depth_resolve_mem_ = VK_NULL_HANDLE;
        vk_depth_resolve_img_ = VK_NULL_HANDLE;
        vk_depth_resolve_view_ = VK_NULL_HANDLE;
        return false;
    }

    vk_depth_resolve_w_ = width;
    vk_depth_resolve_h_ = height;
    return true;
}

void StreamsManager::drain_ring_slot_locked(ReadbackSlot& slot) {
    if (!slot.pending) return;
    slot.pending = false;
    auto* ds = vk_hook::find_device(vk_device_);
    if (!ds || !slot.fence || !slot.mapped) {
        slot.jobs.clear();
        return;
    }

    using clk = std::chrono::steady_clock;
    const auto t_wait0 = clk::now();
    ds->wait_for_fences(vk_device_, 1, &slot.fence, VK_TRUE, 5000000000ULL);
    const auto t_wait1 = clk::now();
    if (!slot.coherent && ds->invalidate_mem) {
        VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        mr.memory = slot.mem;
        mr.offset = 0;
        mr.size = VK_WHOLE_SIZE;
        ds->invalidate_mem(vk_device_, 1, &mr);
    }

    const uint8_t* base = static_cast<const uint8_t*>(slot.mapped);
    std::vector<std::shared_ptr<ImageBuffer>> produced(slot.jobs.size());
    double cpu_ms = 0.0;
    double enq_ms = 0.0;

    for (size_t i = 0; i < slot.jobs.size(); ++i) {
        const auto& job = slot.jobs[i];
        const auto t_c0 = clk::now();
        std::shared_ptr<ImageBuffer> frame;

        if (job.share_job_idx >= 0 && static_cast<size_t>(job.share_job_idx) < produced.size()) {
            const auto& shared = produced[static_cast<size_t>(job.share_job_idx)];
            if (shared && job.is_alpha) {
                frame = std::make_shared<ImageBuffer>();
                frame->allocate(ImageFormat::A, static_cast<int>(job.out_w), static_cast<int>(job.out_h), ImageOrigin::TopLeft);
                for (size_t p = 0; p < frame->data.size(); ++p) {
                    frame->data[p] = shared->data[p * 4 + 3];
                }
            } else {
                frame = shared;
            }
        } else if (job.is_gpu_depth) {
            frame = std::make_shared<ImageBuffer>();
            frame->allocate(ImageFormat::BGRA, static_cast<int>(job.out_w), static_cast<int>(job.out_h), ImageOrigin::TopLeft);
            const uint8_t* src = base + job.offset;
            if (job.src_w == job.out_w && job.src_h == job.out_h) {
                std::memcpy(frame->data.data(), src, frame->data.size());
            } else {
                resample_rgba8_bilinear(src, job.src_w, job.src_h, frame->data, job.out_w, job.out_h);
            }
        } else if (job.is_cpu_depth) {
            const uint8_t* src = base + job.offset;
            const size_t src_px = static_cast<size_t>(job.src_w) * static_cast<size_t>(job.src_h);
            cpu_depth_scratch_.resize(src_px);
            if (job.src_fmt == VK_FORMAT_D16_UNORM) {
                const auto* u16 = reinterpret_cast<const uint16_t*>(src);
                for (size_t p = 0; p < src_px; ++p) cpu_depth_scratch_[p] = u16[p] / 65535.0f;
            } else if (job.src_fmt == VK_FORMAT_D24_UNORM_S8_UINT) {
                const auto* u32 = reinterpret_cast<const uint32_t*>(src);
                for (size_t p = 0; p < src_px; ++p) cpu_depth_scratch_[p] = (u32[p] & 0x00FFFFFFu) / 16777215.0f;
            } else {
                std::memcpy(cpu_depth_scratch_.data(), src, src_px * sizeof(float));
            }
            const float* depth_ptr = cpu_depth_scratch_.data();
            if (job.src_w != job.out_w || job.src_h != job.out_h) {
                cpu_depth_resampled_.resize(static_cast<size_t>(job.out_w) * static_cast<size_t>(job.out_h));
                for (uint32_t y = 0; y < job.out_h; ++y) {
                    uint32_t sy = std::min(job.src_h - 1,
                                           static_cast<uint32_t>((static_cast<uint64_t>(y) * job.src_h) / job.out_h));
                    const float* srow = cpu_depth_scratch_.data() + static_cast<size_t>(sy) * job.src_w;
                    float* drow = cpu_depth_resampled_.data() + static_cast<size_t>(y) * job.out_w;
                    for (uint32_t x = 0; x < job.out_w; ++x) {
                        uint32_t sx = std::min(job.src_w - 1,
                                               static_cast<uint32_t>((static_cast<uint64_t>(x) * job.src_w) / job.out_w));
                        drow[x] = srow[sx];
                    }
                }
                depth_ptr = cpu_depth_resampled_.data();
            }
            frame = std::make_shared<ImageBuffer>();
            linearize_depth_buffer(depth_ptr, static_cast<int>(job.out_w), static_cast<int>(job.out_h),
                                   job.cam.near_z, job.cam.far_z, job.stream_cfg, *frame,
                                   job.vp_min_d, job.vp_max_d);
        } else {
            const bool src_bgra = vk_hook::is_bgra_format(job.src_fmt);
            auto color = std::make_shared<ImageBuffer>();
            color->allocate(src_bgra ? ImageFormat::BGRA : ImageFormat::RGBA,
                            static_cast<int>(job.out_w), static_cast<int>(job.out_h), ImageOrigin::TopLeft);
            const uint8_t* src = base + job.offset;
            if (job.src_w == job.out_w && job.src_h == job.out_h) {
                std::memcpy(color->data.data(), src, color->data.size());
            } else {
                resample_rgba8_bilinear(src, job.src_w, job.src_h, color->data, job.out_w, job.out_h);
            }
            if (job.draw_campath && g_campath_draw.enabled) {
                g_campath_drawer.draw_overlay(color->data.data(), static_cast<int>(job.out_w),
                                              static_cast<int>(job.out_h), color->desc.pitch, src_bgra,
                                              job.cam, job.cam_time);
            }
            if (job.is_alpha) {
                frame = std::make_shared<ImageBuffer>();
                frame->allocate(ImageFormat::A, static_cast<int>(job.out_w), static_cast<int>(job.out_h), ImageOrigin::TopLeft);
                for (size_t p = 0; p < frame->data.size(); ++p) {
                    frame->data[p] = color->data[p * 4 + 3];
                }
            } else {
                frame = color;
            }
            produced[i] = std::move(color);
        }
        const auto t_c1 = clk::now();
        cpu_ms += std::chrono::duration<double, std::milli>(t_c1 - t_c0).count();

        if (frame && job.output) {
            const auto t_e0 = clk::now();
            job.output->supply_frame(frame);
            const auto t_e1 = clk::now();
            enq_ms += std::chrono::duration<double, std::milli>(t_e1 - t_e0).count();
        }
    }

    slot.jobs.clear();
    if (perf_stats_.active) {
        perf_stats_.wait_fence_ms += std::chrono::duration<double, std::milli>(t_wait1 - t_wait0).count();
        perf_stats_.cpu_prep_ms += cpu_ms;
        perf_stats_.enqueue_ms += enq_ms;
        ++perf_stats_.frames_delivered;
    }
}

void StreamsManager::flush_pending_readbacks_locked() {
    for (size_t i = 0; i < kReadbackRingSlots; ++i) {
        const size_t idx = (ring_cursor_ + i) % kReadbackRingSlots;
        if (ring_slots_[idx].pending) {
            drain_ring_slot_locked(ring_slots_[idx]);
        }
    }
}

void StreamsManager::log_recording_perf_stats_locked(double capture_s, double close_s) const {
    if (!perf_stats_.active || perf_stats_.frames_delivered == 0) return;
    const double n = static_cast<double>(perf_stats_.frames_delivered);
    const double fps = capture_s > 1e-6 ? (n / capture_s) : 0.0;
    const double ms_per_f = capture_s > 1e-6 ? (capture_s * 1000.0 / n) : 0.0;
    console::log_info(
        "Recording stats: %llu frames in %.2fs (%.1f fps, %.2f ms/f, close=%.2fs) | "
        "wait=%.2fms submit=%.2fms cpu=%.2fms queue=%.2fms maxGap=%.1fms | depthGpu=%llu depthCpu=%llu\n",
        static_cast<unsigned long long>(perf_stats_.frames_delivered),
        capture_s, fps, ms_per_f, close_s,
        perf_stats_.wait_fence_ms / n,
        perf_stats_.submit_ms / n,
        perf_stats_.cpu_prep_ms / n,
        perf_stats_.enqueue_ms / n,
        perf_stats_.max_interval_ms,
        static_cast<unsigned long long>(perf_stats_.gpu_depth_jobs),
        static_cast<unsigned long long>(perf_stats_.cpu_depth_jobs));
}

bool StreamsManager::readback_vk_image(VkDevice device, VkPhysicalDevice phys_dev,
                                       VkQueue queue, uint32_t queue_family,
                                       VkImage image, VkFormat image_format,
                                       VkImageAspectFlags aspect,
                                       VkImageLayout initial_layout,
                                       uint32_t width, uint32_t height, size_t bpp,
                                       std::vector<uint8_t>& out_data) {
    auto* ds = vk_hook::find_device(device);
    if (!ds || !image || width == 0 || height == 0) return false;

    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * bpp;
    ensure_vk_helpers(device, phys_dev, queue_family, bytes);
    if (!vk_staging_mapped_ || !vk_cmd_buf_ || !vk_fence_) return false;

    if (ds->queue_wait_idle) ds->queue_wait_idle(queue);

    // Combined depth+stencil formats require matching barrier aspects (respecting separateDepthStencilLayouts)
    // while VkBufferImageCopy uses only the requested single aspect (DEPTH).
    VkImageAspectFlags barrier_aspect = aspect;
    if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        barrier_aspect = vk_hook::depth_barrier_aspect(image_format, initial_layout);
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
    if (recording_.load(std::memory_order_acquire) && !frame_passes_.empty()) {
        frame_prepared_ = true;
    }
    return std::max<size_t>(1, frame_passes_.size());
}

size_t StreamsManager::active_pass_count() const {
    return active_pass_count_.load(std::memory_order_acquire);
}

void StreamsManager::begin_render_pass(size_t pass_index) {
    std::lock_guard<std::mutex> lk(mutex_);
    current_pass_idx_ = pass_index;
    if (vk_hook::g_debug_frame_budget.load(std::memory_order_relaxed) > 0) {
        console::log_info("[VKDBG tid=%ld] begin_render_pass(%zu)\n",
                          static_cast<long>(syscall(SYS_gettid)), pass_index);
    }
    if (pass_index < frame_passes_.size()) {
        vk_hook::g_engine_active_pass_idx.store(static_cast<int>(pass_index), std::memory_order_release);
        auto& pass = frame_passes_[pass_index];
        // For single-pass live preview, before/after commands are applied once at preview start/end
        // and pass settings stay continuously active so async Vulkan passes never race or flicker.
        const bool is_live_preview_only = !recording_.load(std::memory_order_acquire) &&
                                          frame_passes_.size() == 1 && pass.is_preview;
        if (!is_live_preview_only) {
            for (const auto& st : pass.streams) {
                for (const auto& cmd : st.before_commands) console::exec_engine_cmd(cmd.c_str());
            }
        }
        scene_filter_set_pass_settings(&pass.pass_settings);
    } else {
        vk_hook::g_engine_active_pass_idx.store(-1, std::memory_order_release);
        scene_filter_set_pass_settings(nullptr);
    }
}

void StreamsManager::end_render_pass(size_t pass_index) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (pass_index < frame_passes_.size()) {
        const auto& pass = frame_passes_[pass_index];
        const bool is_live_preview_only = !recording_.load(std::memory_order_acquire) &&
                                          frame_passes_.size() == 1 && pass.is_preview;
        if (is_live_preview_only) {
            return;
        }
        for (const auto& st : pass.streams) {
            for (const auto& cmd : st.after_commands) console::exec_engine_cmd(cmd.c_str());
        }
    }
    vk_hook::g_engine_active_pass_idx.store(-1, std::memory_order_release);
    scene_filter_set_pass_settings(nullptr);
}

void StreamsManager::finish_frame() {
    // .cam export is written once per frame directly in ClientModeShared::OverrideView (main.cpp)
    // after all camera overrides (mirv_input, mirv_campath, mirv_camio, mirv_fov).
}

void StreamsManager::capture_pass_locked(size_t pass_index,
                                         VkDevice device, VkPhysicalDevice phys_dev,
                                         VkQueue queue, uint32_t queue_family,
                                         VkImage present_sc_img, VkFormat present_sc_fmt,
                                         uint32_t out_width, uint32_t out_height,
                                         bool is_present) {
    if (pass_index >= frame_passes_.size()) return;
    auto& pass = frame_passes_[pass_index];

    bool need_normal_color = false;
    bool need_before_ui_color = false;
    bool need_depth = false;
    for (const auto& s : pass.streams) {
        if (s.is_depth()) {
            need_depth = true;
        } else if (s.capture_point == StreamCapturePoint::BeforeUi) {
            need_before_ui_color = true;
        } else {
            need_normal_color = true;
        }
    }

    const bool want_color_readback = !pass.is_preview || recording_.load(std::memory_order_acquire) ||
                                     pass.pass_settings.do_campath_draw;

    // Snapshot per-pass Vulkan tracking state atomically
    vk_hook::TrackedDepth td{};
    vk_hook::SnapshotImage before_ui{};
    vk_hook::SnapshotImage after_ui{};
    vk_hook::SnapshotImage depth_snap{};
    bool before_ui_ready = false;
    bool after_ui_ready = false;
    bool depth_snap_ready = false;
    bool gpu_depth_preview_done = false;
    float vp_min_d = 0.0f;
    float vp_max_d = 1.0f;
    {
        std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
        if (pass_index < vk_hook::g_pass_snaps.size()) {
            const auto& ps = vk_hook::g_pass_snaps[pass_index];
            before_ui = ps.before_ui;
            after_ui = ps.after_ui;
            depth_snap = ps.depth;
            before_ui_ready = ps.before_ui_ready;
            after_ui_ready = ps.after_ui_ready;
            depth_snap_ready = ps.depth_ready;
            gpu_depth_preview_done = ps.gpu_depth_preview_done;
        }
        td = vk_hook::select_1x_depth_locked();
        vp_min_d = vk_hook::g_main_viewport_min_depth;
        vp_max_d = vk_hook::g_main_viewport_max_depth;
    }

    // Fast path: in live preview-only mode, if our zero-latency GPU depth shader already rendered
    // linearized depth directly into the SDR target before Panorama UI, skip ALL CPU readback/upload!
    if (!recording_.load(std::memory_order_acquire) && pass.is_preview) {
        if (gpu_depth_preview_done) {
            return;
        }
        // In main menu / loading screens before any 3D depth pass has run, never overwrite UI with stale fallback depth
        if (td.priority < 2) {
            return;
        }
    }

    const bool log_this = !pass.logged_first_frame;
    if (log_this) {
        pass.logged_first_frame = true;
        console::log_info("Pass %zu first capture (present=%d): out=%ux%u normal=%d beforeUi=%d depth=%d | beforeSnap=%d(%ux%u) afterSnap=%d(%ux%u) depthSnap=%d(%ux%u) trackedDepth=%p(%ux%u fmt=%d) vpD=[%.4f,%.4f]\n",
                          pass_index, is_present ? 1 : 0, out_width, out_height,
                          need_normal_color ? 1 : 0, need_before_ui_color ? 1 : 0, need_depth ? 1 : 0,
                          before_ui_ready ? 1 : 0, before_ui.width, before_ui.height,
                          after_ui_ready ? 1 : 0, after_ui.width, after_ui.height,
                          depth_snap_ready ? 1 : 0, depth_snap.width, depth_snap.height,
                          reinterpret_cast<void*>(td.image), td.width, td.height,
                          static_cast<int>(td.format), vp_min_d, vp_max_d);
    }

    auto make_color_buffer = [&](std::vector<uint8_t>&& raw, uint32_t src_w, uint32_t src_h,
                                 VkFormat src_fmt) -> std::shared_ptr<ImageBuffer> {
        const bool src_bgra = vk_hook::is_bgra_format(src_fmt);
        auto buf = std::make_shared<ImageBuffer>();
        buf->allocate(src_bgra ? ImageFormat::BGRA : ImageFormat::RGBA,
                      static_cast<int>(out_width), static_cast<int>(out_height), ImageOrigin::TopLeft);
        if (src_w == out_width && src_h == out_height) {
            buf->data = std::move(raw);
        } else {
            resample_rgba8_bilinear(raw.data(), src_w, src_h, buf->data, out_width, out_height);
        }
        if (pass.pass_settings.do_campath_draw && g_campath_draw.enabled) {
            double cam_time = 0.0;
            CameraState cam = vk_hook::get_active_render_camera(cam_time);
            g_campath_drawer.draw_overlay(buf->data.data(), static_cast<int>(out_width),
                                          static_cast<int>(out_height), buf->desc.pitch, src_bgra,
                                          cam, cam_time);
        }
        return buf;
    };

    // 1. Capture BeforeUi color if needed (clean post-tonemap 3D scene with ZERO HUD/UI)
    std::shared_ptr<ImageBuffer> before_ui_frame;
    if (need_before_ui_color && want_color_readback) {
        std::vector<uint8_t> raw;
        if (before_ui_ready && before_ui.image != VK_NULL_HANDLE &&
            readback_vk_image(device, phys_dev, queue, queue_family,
                              before_ui.image, before_ui.format, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              before_ui.width, before_ui.height, 4, raw)) {
            before_ui_frame = make_color_buffer(std::move(raw), before_ui.width, before_ui.height, before_ui.format);
            if (log_this) console::log_info("Pass %zu BeforeUi readback OK (%ux%u -> %ux%u)\n",
                                            pass_index, before_ui.width, before_ui.height, out_width, out_height);
        } else if (after_ui_ready && after_ui.image != VK_NULL_HANDLE &&
                   readback_vk_image(device, phys_dev, queue, queue_family,
                                     after_ui.image, after_ui.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     after_ui.width, after_ui.height, 4, raw)) {
            // Fallback (e.g. cl_drawhud 0 where no UI pass executed at all)
            before_ui_frame = make_color_buffer(std::move(raw), after_ui.width, after_ui.height, after_ui.format);
            if (log_this) console::log_info("Pass %zu BeforeUi fallback -> afterUiSnap OK\n", pass_index);
        } else if (is_present && present_sc_img != VK_NULL_HANDLE &&
                   readback_vk_image(device, phys_dev, queue, queue_family,
                                     present_sc_img, present_sc_fmt, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                     out_width, out_height, 4, raw)) {
            before_ui_frame = make_color_buffer(std::move(raw), out_width, out_height, present_sc_fmt);
            if (log_this) console::log_info("Pass %zu BeforeUi fallback -> swapchain OK\n", pass_index);
        } else if (log_this) {
            console::log_info("Pass %zu BeforeUi readback FAILED\n", pass_index);
        }
    }

    // 2. Capture Normal (with HUD/UI) color if needed
    std::shared_ptr<ImageBuffer> normal_frame;
    if (need_normal_color && want_color_readback) {
        std::vector<uint8_t> raw;
        if (is_present && present_sc_img != VK_NULL_HANDLE &&
            readback_vk_image(device, phys_dev, queue, queue_family,
                              present_sc_img, present_sc_fmt, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                              out_width, out_height, 4, raw)) {
            normal_frame = make_color_buffer(std::move(raw), out_width, out_height, present_sc_fmt);
            if (log_this) console::log_info("Pass %zu Normal swapchain readback OK\n", pass_index);
        } else if (after_ui_ready && after_ui.image != VK_NULL_HANDLE &&
                   readback_vk_image(device, phys_dev, queue, queue_family,
                                     after_ui.image, after_ui.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     after_ui.width, after_ui.height, 4, raw)) {
            normal_frame = make_color_buffer(std::move(raw), after_ui.width, after_ui.height, after_ui.format);
            if (log_this) console::log_info("Pass %zu Normal afterUiSnap readback OK (%ux%u -> %ux%u)\n",
                                            pass_index, after_ui.width, after_ui.height, out_width, out_height);
        } else if (before_ui_frame) {
            normal_frame = before_ui_frame;
        } else if (before_ui_ready && before_ui.image != VK_NULL_HANDLE &&
                   readback_vk_image(device, phys_dev, queue, queue_family,
                                     before_ui.image, before_ui.format, VK_IMAGE_ASPECT_COLOR_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     before_ui.width, before_ui.height, 4, raw)) {
            normal_frame = make_color_buffer(std::move(raw), before_ui.width, before_ui.height, before_ui.format);
            if (log_this) console::log_info("Pass %zu Normal fallback -> beforeUiSnap OK\n", pass_index);
        } else if (log_this) {
            console::log_info("Pass %zu Normal readback FAILED\n", pass_index);
        }
    }

    // 3. Capture resolved 1x 3D depth buffer if any stream in this pass needs depth (CPU preview fallback).
    //    Never issue vkCmdCopyImageToBuffer on a multisampled snapshot; fall back to 1x tracked depth.
    std::vector<float> raw_depth;
    const bool snap_is_1x = depth_snap_ready && (depth_snap.samples == VK_SAMPLE_COUNT_1_BIT);
    VkImage depth_src_img = snap_is_1x ? depth_snap.image : td.image;
    VkFormat depth_src_fmt = snap_is_1x ? depth_snap.format : td.format;
    uint32_t depth_src_w = snap_is_1x ? depth_snap.width : td.width;
    uint32_t depth_src_h = snap_is_1x ? depth_snap.height : td.height;
    VkImageLayout depth_src_lay = snap_is_1x ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : td.layout;

    if (need_depth && depth_src_img != VK_NULL_HANDLE && depth_src_w > 0 && depth_src_h > 0) {
        std::vector<uint8_t> dbytes;
        const size_t dbpp = (depth_src_fmt == VK_FORMAT_D16_UNORM) ? 2 : 4;
        const VkImageAspectFlags d_read_aspect = vk_hook::is_depth_format(depth_src_fmt)
                                                     ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                     : VK_IMAGE_ASPECT_COLOR_BIT;
        if (readback_vk_image(device, phys_dev, queue, queue_family,
                              depth_src_img, depth_src_fmt, d_read_aspect,
                              depth_src_lay, depth_src_w, depth_src_h, dbpp, dbytes)) {
            const size_t src_px = static_cast<size_t>(depth_src_w) * static_cast<size_t>(depth_src_h);
            std::vector<float> src_depth(src_px);
            if (depth_src_fmt == VK_FORMAT_D16_UNORM) {
                const auto* u16 = reinterpret_cast<const uint16_t*>(dbytes.data());
                for (size_t i = 0; i < src_px; ++i) src_depth[i] = u16[i] / 65535.0f;
            } else if (depth_src_fmt == VK_FORMAT_D24_UNORM_S8_UINT) {
                const auto* u32 = reinterpret_cast<const uint32_t*>(dbytes.data());
                for (size_t i = 0; i < src_px; ++i) src_depth[i] = (u32[i] & 0x00FFFFFFu) / 16777215.0f;
            } else {
                std::memcpy(src_depth.data(), dbytes.data(), src_px * sizeof(float));
            }

            if (depth_src_w == out_width && depth_src_h == out_height) {
                raw_depth = std::move(src_depth);
            } else {
                raw_depth.resize(static_cast<size_t>(out_width) * static_cast<size_t>(out_height));
                for (uint32_t y = 0; y < out_height; ++y) {
                    uint32_t sy = std::min(depth_src_h - 1,
                                           static_cast<uint32_t>((static_cast<uint64_t>(y) * depth_src_h) / out_height));
                    const float* srow = src_depth.data() + static_cast<size_t>(sy) * depth_src_w;
                    float* drow = raw_depth.data() + static_cast<size_t>(y) * out_width;
                    for (uint32_t x = 0; x < out_width; ++x) {
                        uint32_t sx = std::min(depth_src_w - 1,
                                               static_cast<uint32_t>((static_cast<uint64_t>(x) * depth_src_w) / out_width));
                        drow[x] = srow[sx];
                    }
                }
            }
            if (log_this) {
                float dmin = 1e30f, dmax = -1e30f;
                for (float v : raw_depth) {
                    if (v < dmin) dmin = v;
                    if (v > dmax) dmax = v;
                }
                console::log_info("Pass %zu Depth readback OK (%ux%u -> %ux%u, raw=[%.6f..%.6f], vpD=[%.4f,%.4f], near=%.2f, far=%.2f)\n",
                                  pass_index, depth_src_w, depth_src_h, out_width, out_height, dmin, dmax,
                                  vp_min_d, vp_max_d, g_last_camera.near_z, g_last_camera.far_z);
            }
        }
    }

    // 4. Feed outputs & handle live preview visualization
    const bool present_bgra = vk_hook::is_bgra_format(present_sc_fmt);
    for (size_t i = 0; i < pass.streams.size(); ++i) {
        const auto& st = pass.streams[i];
        std::shared_ptr<ImageBuffer> frame;
        if (st.is_depth() && !raw_depth.empty()) {
            frame = std::make_shared<ImageBuffer>();
            linearize_depth_buffer(raw_depth.data(), static_cast<int>(out_width), static_cast<int>(out_height),
                                   g_last_camera.near_z, g_last_camera.far_z, st, *frame,
                                   vp_min_d, vp_max_d);
            // If previewing a depth stream, blit depth visualization onto screen (even for EXR depth types!)
            if (pass.is_preview && is_present && present_sc_img != VK_NULL_HANDLE) {
                const uint8_t* vis_ptr = nullptr;
                size_t vis_bytes = 0;
                ImageBuffer exr_vis;
                std::vector<uint8_t> rgba_tmp;
                if (!st.is_exr_depth()) {
                    vis_ptr = frame->data.data();
                    vis_bytes = frame->data.size();
                } else {
                    StreamSettings vis_st = st;
                    vis_st.capture_type = StreamCaptureType::DepthRgb;
                    linearize_depth_buffer(raw_depth.data(), static_cast<int>(out_width), static_cast<int>(out_height),
                                           g_last_camera.near_z, g_last_camera.far_z, vis_st, exr_vis,
                                           vp_min_d, vp_max_d);
                    vis_ptr = exr_vis.data.data();
                    vis_bytes = exr_vis.data.size();
                }
                if (vis_ptr && vis_bytes > 0) {
                    if (!present_bgra) {
                        rgba_tmp.assign(vis_ptr, vis_ptr + vis_bytes);
                        for (size_t p = 0; p + 3 < rgba_tmp.size(); p += 4) {
                            std::swap(rgba_tmp[p + 0], rgba_tmp[p + 2]);
                        }
                        vis_ptr = rgba_tmp.data();
                    }
                    bool up_ok = upload_vk_image(device, phys_dev, queue, queue_family,
                                                 present_sc_img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                                 out_width, out_height, vis_ptr, vis_bytes);
                    if (log_this) {
                        console::log_info("Pass %zu Depth preview CPU fallback upload %s (%ux%u)\n",
                                          pass_index, up_ok ? "OK" : "FAILED", out_width, out_height);
                    }
                }
            }
        } else {
            const auto& src_color = (st.capture_point == StreamCapturePoint::BeforeUi)
                                        ? before_ui_frame
                                        : normal_frame;
            if (st.capture_type == StreamCaptureType::Alpha && src_color) {
                frame = std::make_shared<ImageBuffer>();
                frame->allocate(ImageFormat::A, static_cast<int>(out_width), static_cast<int>(out_height), ImageOrigin::TopLeft);
                for (size_t p = 0; p < frame->data.size(); ++p) {
                    frame->data[p] = src_color->data[p * 4 + 3];
                }
            } else {
                frame = src_color;
            }
        }

        if (frame && i < pass.outputs.size() && pass.outputs[i]) {
            pass.outputs[i]->supply_frame(frame);
        }
    }
}

void StreamsManager::record_frame_async_locked(VkDevice device, VkPhysicalDevice phys_dev,
                                               VkQueue queue, uint32_t queue_family,
                                               VkImage present_sc_img, VkFormat present_sc_fmt,
                                               uint32_t out_width, uint32_t out_height) {
    auto* ds = vk_hook::find_device(device);
    if (!ds || !ds->cmd_pipeline_barrier || !ds->cmd_copy_image_to_buffer ||
        !ds->begin_cmd_buf || !ds->end_cmd_buf || !ds->reset_cmd_buf ||
        !ds->queue_submit || !ds->reset_fences || !ds->wait_for_fences) {
        return;
    }

    using clk = std::chrono::steady_clock;
    const auto now = clk::now();
    if (!perf_stats_.active) {
        perf_stats_.reset();
        perf_stats_.active = true;
        perf_stats_.start_tp = now;
    } else if (perf_stats_.has_last_frame_tp) {
        const double gap = std::chrono::duration<double, std::milli>(now - perf_stats_.last_frame_tp).count();
        if (gap > perf_stats_.max_interval_ms) perf_stats_.max_interval_ms = gap;
    }
    perf_stats_.last_frame_tp = now;
    perf_stats_.has_last_frame_tp = true;

    struct PlannedCopy {
        ReadbackJob job{};
        VkImage src_img = VK_NULL_HANDLE;
        VkImageLayout src_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageAspectFlags barrier_aspect = 0;
        bool is_gpu_depth_resolve = false;
        VkPipeline depth_pipe = VK_NULL_HANDLE;
        VkPipelineLayout depth_pipe_layout = VK_NULL_HANDLE;
        VkDescriptorSet depth_desc_set = VK_NULL_HANDLE;
        vk_hook::DepthPreviewPushConstants depth_pc{};
    };

    auto align_up_256 = [](size_t v) { return (v + 255u) & ~static_cast<size_t>(255u); };

    double cam_time = 0.0;
    CameraState cam = vk_hook::get_active_render_camera(cam_time);

    std::vector<PlannedCopy> plan;
    size_t total_bytes = 0;
    bool need_depth_out = false;
    bool need_depth_resolve = false;
    uint32_t resolve_w = 0;
    uint32_t resolve_h = 0;
    uint64_t frame_gpu_depth = 0;
    uint64_t frame_cpu_depth = 0;

    // 1. Snapshot Vulkan tracking state for all passes once under g_vk_mutex and plan batched copies.
    std::vector<vk_hook::SnapshotImage> before_snaps(frame_passes_.size());
    std::vector<vk_hook::SnapshotImage> after_snaps(frame_passes_.size());
    std::vector<vk_hook::SnapshotImage> depth_snaps(frame_passes_.size());
    std::vector<uint8_t> before_ready(frame_passes_.size(), 0);
    std::vector<uint8_t> after_ready(frame_passes_.size(), 0);
    std::vector<uint8_t> depth_ready(frame_passes_.size(), 0);
    vk_hook::TrackedDepth td{};
    vk_hook::TrackedDepth td_1x{};
    VkImageUsageFlags td_usage = 0;
    VkImageUsageFlags td_1x_usage = 0;
    float vp_min_d = 0.0f;
    float vp_max_d = 1.0f;
    {
        std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
        for (size_t p = 0; p < frame_passes_.size(); ++p) {
            if (p < vk_hook::g_pass_snaps.size()) {
                const auto& ps = vk_hook::g_pass_snaps[p];
                before_snaps[p] = ps.before_ui;
                after_snaps[p] = ps.after_ui;
                depth_snaps[p] = ps.depth;
                before_ready[p] = ps.before_ui_ready ? 1 : 0;
                after_ready[p] = ps.after_ui_ready ? 1 : 0;
                depth_ready[p] = ps.depth_ready ? 1 : 0;
            }
        }
        td = vk_hook::select_active_depth_locked(&td_usage);
        td_1x = vk_hook::select_1x_depth_locked(&td_1x_usage);
        vp_min_d = vk_hook::g_main_viewport_min_depth;
        vp_max_d = vk_hook::g_main_viewport_max_depth;
    }

    const bool can_gpu_depth_draw =
        ds->cmd_begin_rendering && ds->cmd_end_rendering && ds->cmd_bind_pipeline &&
        ds->cmd_bind_desc_sets && ds->cmd_push_constants && ds->cmd_set_viewport &&
        ds->cmd_set_scissor && ds->cmd_draw;

    for (size_t p = 0; p < frame_passes_.size(); ++p) {
        auto& pass = frame_passes_[p];
        const bool is_present = (p + 1 == frame_passes_.size());

        bool need_normal_color = false;
        bool need_before_ui_color = false;
        bool need_depth = false;
        for (const auto& s : pass.streams) {
            if (s.is_depth()) need_depth = true;
            else if (s.capture_point == StreamCapturePoint::BeforeUi) need_before_ui_color = true;
            else need_normal_color = true;
        }

        const bool log_this = !pass.logged_first_frame;
        if (log_this) {
            pass.logged_first_frame = true;
            console::log_info(
                "Pass %zu first capture (async, present=%d): out=%ux%u normal=%d beforeUi=%d depth=%d | "
                "beforeSnap=%d(%ux%u) afterSnap=%d(%ux%u) depthSnap=%d(%ux%u fmt=%d s=%d) trackedDepth=%p(%ux%u fmt=%d s=%d lay=%d) vpD=[%.4f,%.4f]\n",
                p, is_present ? 1 : 0, out_width, out_height,
                need_normal_color ? 1 : 0, need_before_ui_color ? 1 : 0, need_depth ? 1 : 0,
                before_ready[p] ? 1 : 0, before_snaps[p].width, before_snaps[p].height,
                after_ready[p] ? 1 : 0, after_snaps[p].width, after_snaps[p].height,
                depth_ready[p] ? 1 : 0, depth_snaps[p].width, depth_snaps[p].height,
                static_cast<int>(depth_snaps[p].format), static_cast<int>(depth_snaps[p].samples),
                reinterpret_cast<void*>(td.image), td.width, td.height,
                static_cast<int>(td.format), static_cast<int>(td.samples), static_cast<int>(td.layout),
                vp_min_d, vp_max_d);
        }

        // Resolve source images for BeforeUi and Normal color
        auto resolve_before_ui = [&](VkImage& img, VkFormat& fmt, uint32_t& w, uint32_t& h, VkImageLayout& lay) {
            if (before_ready[p] && before_snaps[p].image != VK_NULL_HANDLE) {
                img = before_snaps[p].image; fmt = before_snaps[p].format;
                w = before_snaps[p].width; h = before_snaps[p].height;
                lay = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                return true;
            }
            if (after_ready[p] && after_snaps[p].image != VK_NULL_HANDLE) {
                img = after_snaps[p].image; fmt = after_snaps[p].format;
                w = after_snaps[p].width; h = after_snaps[p].height;
                lay = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                return true;
            }
            if (is_present && present_sc_img != VK_NULL_HANDLE) {
                img = present_sc_img; fmt = present_sc_fmt;
                w = out_width; h = out_height;
                lay = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                return true;
            }
            return false;
        };

        auto resolve_normal = [&](VkImage& img, VkFormat& fmt, uint32_t& w, uint32_t& h, VkImageLayout& lay) {
            if (is_present && present_sc_img != VK_NULL_HANDLE) {
                img = present_sc_img; fmt = present_sc_fmt;
                w = out_width; h = out_height;
                lay = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                return true;
            }
            if (after_ready[p] && after_snaps[p].image != VK_NULL_HANDLE) {
                img = after_snaps[p].image; fmt = after_snaps[p].format;
                w = after_snaps[p].width; h = after_snaps[p].height;
                lay = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                return true;
            }
            if (before_ready[p] && before_snaps[p].image != VK_NULL_HANDLE) {
                img = before_snaps[p].image; fmt = before_snaps[p].format;
                w = before_snaps[p].width; h = before_snaps[p].height;
                lay = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                return true;
            }
            return false;
        };

        int before_ui_job_idx = -1;
        int normal_job_idx = -1;
        int cpu_depth_job_idx = -1;

        VkImage depth_src_img = depth_ready[p] ? depth_snaps[p].image : td.image;
        VkFormat depth_src_fmt = depth_ready[p] ? depth_snaps[p].format : td.format;
        uint32_t depth_src_w = depth_ready[p] ? depth_snaps[p].width : td.width;
        uint32_t depth_src_h = depth_ready[p] ? depth_snaps[p].height : td.height;
        VkImageLayout depth_src_lay = depth_ready[p] ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : td.layout;
        VkImageAspectFlags depth_src_asp = depth_ready[p] ? static_cast<VkImageAspectFlags>(0) : td.aspect;
        VkImageUsageFlags depth_src_usage = depth_ready[p] ? depth_snaps[p].usage : td_usage;
        VkSampleCountFlagBits depth_src_samples = depth_ready[p] ? depth_snaps[p].samples : td.samples;

        for (size_t i = 0; i < pass.streams.size(); ++i) {
            const auto& st = pass.streams[i];
            if (i >= pass.outputs.size() || !pass.outputs[i]) continue;

            if (st.is_depth()) {
                if (depth_src_img == VK_NULL_HANDLE || depth_src_w == 0 || depth_src_h == 0) continue;

                // Fast path: linearize 8-bit DepthRgb directly on the GPU via kDepthPreviewFrag (1x)
                // or kDepthPreviewMsFrag (MSAA min-sample resolve matching HLAE Texture2DMS).
                bool scheduled_gpu = false;
                if (!st.is_exr_depth() && can_gpu_depth_draw &&
                    (depth_src_usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0) {
                    const vk_hook::DepthShaderKind dkind = (depth_src_samples != VK_SAMPLE_COUNT_1_BIT)
                                                               ? vk_hook::DepthShaderKind::SampleMs
                                                               : vk_hook::DepthShaderKind::Sample1x;
                    VkPipeline pipe = VK_NULL_HANDLE;
                    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
                    VkDescriptorSet dset = VK_NULL_HANDLE;
                    {
                        std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
                        pipe = vk_hook::get_or_create_depth_pipeline_locked(
                            *ds, VK_FORMAT_B8G8R8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, dkind);
                        pipe_layout = ds->depth_gpu.pipe_layout;
                        dset = vk_hook::get_or_create_depth_binding_locked(*ds, depth_src_img, depth_src_fmt);
                    }
                    if (pipe != VK_NULL_HANDLE && pipe_layout != VK_NULL_HANDLE && dset != VK_NULL_HANDLE) {
                        PlannedCopy pc{};
                        pc.src_img = depth_src_img;
                        pc.src_layout = depth_src_lay;
                        pc.aspect = vk_hook::depth_barrier_aspect(depth_src_fmt, depth_src_lay, depth_src_asp);
                        pc.depth_pipe = pipe;
                        pc.depth_pipe_layout = pipe_layout;
                        pc.depth_desc_set = dset;

                        const float near_z = (cam.near_z > 0.01f) ? cam.near_z : 4.0f;
                        const float far_z = (cam.far_z > near_z + 1.0f) ? cam.far_z : 10000.0f;
                        float out_near = st.depth_val;
                        float out_far = st.depth_val_max;
                        if (out_near == 0.0f && out_far == 0.0f) {
                            out_near = near_z;
                            out_far = far_z;
                        }
                        double tan_h = 1.0, tan_v = 1.0;
                        if (cam.has_proj &&
                            std::abs(cam.proj[0][0]) > 1e-4 &&
                            std::abs(cam.proj[1][1]) > 1e-4) {
                            tan_h = 1.0 / std::abs(cam.proj[0][0]);
                            tan_v = 1.0 / std::abs(cam.proj[1][1]);
                        } else {
                            const double fov_rad = cam.fov * (M_PI / 180.0);
                            const double aspect = (cam.aspect_ratio > 0.01)
                                                      ? cam.aspect_ratio
                                                      : (out_height > 0 ? static_cast<double>(out_width) / static_cast<double>(out_height)
                                                                        : (16.0 / 9.0));
                            tan_h = (aspect / (4.0 / 3.0)) * std::tan(0.5 * fov_rad);
                            tan_v = tan_h / aspect;
                        }
                        pc.depth_pc.near_z = near_z;
                        pc.depth_pc.far_z = far_z;
                        pc.depth_pc.normal_near = (vp_min_d >= 0.0f && vp_min_d < 0.99f) ? vp_min_d : 0.0f;
                        pc.depth_pc.normal_far = (vp_max_d > pc.depth_pc.normal_near + 0.01f && vp_max_d <= 1.0f)
                                                     ? vp_max_d : 1.0f;
                        pc.depth_pc.out_near = out_near;
                        pc.depth_pc.out_far = out_far;
                        pc.depth_pc.tan_half_h = static_cast<float>(tan_h);
                        pc.depth_pc.tan_half_v = static_cast<float>(tan_v);
                        pc.depth_pc.width = static_cast<float>(out_width);
                        pc.depth_pc.height = static_cast<float>(out_height);
                        pc.depth_pc.depth_mode = static_cast<int32_t>(st.depth_mode);
                        pc.depth_pc.depth_channels = static_cast<int32_t>(st.depth_channels);
                        pc.depth_pc.is_srgb = 0;
                        pc.depth_pc.sample_count = static_cast<int32_t>(depth_src_samples);

                        const size_t bytes = static_cast<size_t>(out_width) * static_cast<size_t>(out_height) * 4;
                        pc.job.output = pass.outputs[i];
                        pc.job.offset = align_up_256(total_bytes);
                        pc.job.bytes = bytes;
                        pc.job.src_w = out_width;
                        pc.job.src_h = out_height;
                        pc.job.out_w = out_width;
                        pc.job.out_h = out_height;
                        pc.job.src_fmt = VK_FORMAT_B8G8R8A8_UNORM;
                        pc.job.is_gpu_depth = true;
                        total_bytes = pc.job.offset + bytes;
                        plan.push_back(std::move(pc));
                        need_depth_out = true;
                        scheduled_gpu = true;
                        ++frame_gpu_depth;
                        if (log_this) {
                            console::log_info("Pass %zu GPU depth linearization enabled (%ux%u fmt=%d samples=%d mode=%d ch=%d)\n",
                                              p, depth_src_w, depth_src_h, static_cast<int>(depth_src_fmt),
                                              static_cast<int>(depth_src_samples),
                                              static_cast<int>(st.depth_mode), static_cast<int>(st.depth_channels));
                        }
                    }
                }

                if (!scheduled_gpu) {
                    PlannedCopy pc{};
                    VkFormat resolved_src_fmt = depth_src_fmt;
                    if (cpu_depth_job_idx >= 0) {
                        const auto& base_job = plan[static_cast<size_t>(cpu_depth_job_idx)].job;
                        pc.job.output = pass.outputs[i];
                        pc.job.offset = base_job.offset;
                        pc.job.bytes = base_job.bytes;
                        pc.job.src_w = base_job.src_w;
                        pc.job.src_h = base_job.src_h;
                        resolved_src_fmt = base_job.src_fmt;
                    } else if (depth_src_samples != VK_SAMPLE_COUNT_1_BIT) {
                        // Vulkan forbids vkCmdCopyImageToBuffer on MSAA images: resolve MSAA depth
                        // via GPU min-sample shader into 1x R32_SFLOAT, then copy to staging buffer.
                        VkPipeline rpipe = VK_NULL_HANDLE;
                        VkPipelineLayout rlayout = VK_NULL_HANDLE;
                        VkDescriptorSet rdset = VK_NULL_HANDLE;
                        if (can_gpu_depth_draw && (depth_src_usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0) {
                            std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
                            rpipe = vk_hook::get_or_create_depth_pipeline_locked(
                                *ds, VK_FORMAT_R32_SFLOAT, VK_SAMPLE_COUNT_1_BIT,
                                vk_hook::DepthShaderKind::ResolveMinMs);
                            rlayout = ds->depth_gpu.pipe_layout;
                            rdset = vk_hook::get_or_create_depth_binding_locked(*ds, depth_src_img, depth_src_fmt);
                        }
                        if (rpipe != VK_NULL_HANDLE && rlayout != VK_NULL_HANDLE && rdset != VK_NULL_HANDLE) {
                            const size_t bytes = static_cast<size_t>(depth_src_w) * static_cast<size_t>(depth_src_h) * 4;
                            pc.src_img = depth_src_img;
                            pc.src_layout = depth_src_lay;
                            pc.aspect = vk_hook::depth_barrier_aspect(depth_src_fmt, depth_src_lay, depth_src_asp);
                            pc.is_gpu_depth_resolve = true;
                            pc.depth_pipe = rpipe;
                            pc.depth_pipe_layout = rlayout;
                            pc.depth_desc_set = rdset;
                            pc.depth_pc.width = static_cast<float>(depth_src_w);
                            pc.depth_pc.height = static_cast<float>(depth_src_h);
                            pc.depth_pc.sample_count = static_cast<int32_t>(depth_src_samples);
                            pc.job.output = pass.outputs[i];
                            pc.job.offset = align_up_256(total_bytes);
                            pc.job.bytes = bytes;
                            pc.job.src_w = depth_src_w;
                            pc.job.src_h = depth_src_h;
                            resolved_src_fmt = VK_FORMAT_R32_SFLOAT;
                            total_bytes = pc.job.offset + bytes;
                            cpu_depth_job_idx = static_cast<int>(plan.size());
                            need_depth_resolve = true;
                            resolve_w = depth_src_w;
                            resolve_h = depth_src_h;
                        } else if (td_1x.image != VK_NULL_HANDLE && td_1x.width > 0 && td_1x.height > 0) {
                            const size_t dbpp = (td_1x.format == VK_FORMAT_D16_UNORM) ? 2 : 4;
                            const size_t bytes = static_cast<size_t>(td_1x.width) * static_cast<size_t>(td_1x.height) * dbpp;
                            pc.src_img = td_1x.image;
                            pc.src_layout = td_1x.layout;
                            pc.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
                            pc.barrier_aspect = vk_hook::depth_barrier_aspect(td_1x.format, td_1x.layout, td_1x.aspect);
                            pc.job.output = pass.outputs[i];
                            pc.job.offset = align_up_256(total_bytes);
                            pc.job.bytes = bytes;
                            pc.job.src_w = td_1x.width;
                            pc.job.src_h = td_1x.height;
                            resolved_src_fmt = td_1x.format;
                            total_bytes = pc.job.offset + bytes;
                            cpu_depth_job_idx = static_cast<int>(plan.size());
                        } else {
                            continue;
                        }
                    } else {
                        const size_t dbpp = (depth_src_fmt == VK_FORMAT_D16_UNORM) ? 2 : 4;
                        const size_t bytes = static_cast<size_t>(depth_src_w) * static_cast<size_t>(depth_src_h) * dbpp;
                        pc.src_img = depth_src_img;
                        pc.src_layout = depth_src_lay;
                        pc.aspect = vk_hook::is_depth_format(depth_src_fmt)
                                        ? VK_IMAGE_ASPECT_DEPTH_BIT
                                        : VK_IMAGE_ASPECT_COLOR_BIT;
                        pc.barrier_aspect = vk_hook::depth_barrier_aspect(depth_src_fmt, depth_src_lay, depth_src_asp);
                        pc.job.output = pass.outputs[i];
                        pc.job.offset = align_up_256(total_bytes);
                        pc.job.bytes = bytes;
                        pc.job.src_w = depth_src_w;
                        pc.job.src_h = depth_src_h;
                        total_bytes = pc.job.offset + bytes;
                        cpu_depth_job_idx = static_cast<int>(plan.size());
                    }
                    pc.job.out_w = out_width;
                    pc.job.out_h = out_height;
                    pc.job.src_fmt = resolved_src_fmt;
                    pc.job.is_cpu_depth = true;
                    pc.job.cam = cam;
                    pc.job.cam_time = cam_time;
                    pc.job.vp_min_d = vp_min_d;
                    pc.job.vp_max_d = vp_max_d;
                    pc.job.stream_cfg = st;
                    plan.push_back(std::move(pc));
                    ++frame_cpu_depth;
                }
            } else {
                const bool want_before = (st.capture_point == StreamCapturePoint::BeforeUi);
                const bool is_alpha = (st.capture_type == StreamCaptureType::Alpha);
                int& cached_idx = want_before ? before_ui_job_idx : normal_job_idx;

                if (cached_idx >= 0) {
                    PlannedCopy pc{};
                    pc.job.output = pass.outputs[i];
                    pc.job.out_w = out_width;
                    pc.job.out_h = out_height;
                    pc.job.is_alpha = is_alpha;
                    pc.job.share_job_idx = cached_idx;
                    plan.push_back(std::move(pc));
                    continue;
                }

                VkImage src_img = VK_NULL_HANDLE;
                VkFormat src_fmt = VK_FORMAT_UNDEFINED;
                uint32_t src_w = 0, src_h = 0;
                VkImageLayout src_lay = VK_IMAGE_LAYOUT_UNDEFINED;
                const bool ok = want_before ? resolve_before_ui(src_img, src_fmt, src_w, src_h, src_lay)
                                            : resolve_normal(src_img, src_fmt, src_w, src_h, src_lay);
                if (!ok) {
                    if (log_this) {
                        console::log_info("Pass %zu %s readback skipped (no image ready)\n",
                                          p, want_before ? "BeforeUi" : "Normal");
                    }
                    continue;
                }

                // Reuse the same copy if Normal fell back to the exact same image as BeforeUi.
                if (!want_before && before_ui_job_idx >= 0 &&
                    plan[static_cast<size_t>(before_ui_job_idx)].src_img == src_img) {
                    PlannedCopy pc{};
                    pc.job.output = pass.outputs[i];
                    pc.job.out_w = out_width;
                    pc.job.out_h = out_height;
                    pc.job.is_alpha = is_alpha;
                    pc.job.share_job_idx = before_ui_job_idx;
                    normal_job_idx = before_ui_job_idx;
                    plan.push_back(std::move(pc));
                    continue;
                }

                const size_t bytes = static_cast<size_t>(src_w) * static_cast<size_t>(src_h) * 4;
                PlannedCopy pc{};
                pc.src_img = src_img;
                pc.src_layout = src_lay;
                pc.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
                pc.job.output = pass.outputs[i];
                pc.job.offset = align_up_256(total_bytes);
                pc.job.bytes = bytes;
                pc.job.src_w = src_w;
                pc.job.src_h = src_h;
                pc.job.out_w = out_width;
                pc.job.out_h = out_height;
                pc.job.src_fmt = src_fmt;
                pc.job.is_alpha = is_alpha;
                pc.job.draw_campath = pass.pass_settings.do_campath_draw;
                pc.job.cam = cam;
                pc.job.cam_time = cam_time;
                total_bytes = pc.job.offset + bytes;
                cached_idx = static_cast<int>(plan.size());
                plan.push_back(std::move(pc));
            }
        }
    }

    if (plan.empty() || total_bytes == 0) return;

    ensure_vk_helpers(device, phys_dev, queue_family, 0);
    if (need_depth_out && !ensure_depth_out_target(device, phys_dev, out_width, out_height)) {
        return;
    }
    if (need_depth_resolve && !ensure_depth_resolve_target(device, phys_dev, resolve_w, resolve_h)) {
        return;
    }

    const size_t slot_idx = ring_cursor_ % kReadbackRingSlots;
    ReadbackSlot& slot = ring_slots_[slot_idx];
    if (!slot.cmd_buf || !slot.fence) return;

    // Drain only the recycled slot (from kReadbackRingSlots frames ago), leaving the GPU pipeline overlapping!
    if (slot.pending) {
        drain_ring_slot_locked(slot);
    }

    if (!ensure_ring_slot_buffer(device, phys_dev, slot, total_bytes)) return;

    const auto t_sub0 = clk::now();
    ds->reset_cmd_buf(slot.cmd_buf, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    ds->begin_cmd_buf(slot.cmd_buf, &bi);

    bool prev_depth_out_copied = false;
    bool prev_depth_resolve_copied = false;
    for (const auto& pc : plan) {
        if (pc.src_img == VK_NULL_HANDLE) continue;

        if (pc.job.is_gpu_depth || pc.is_gpu_depth_resolve) {
            const bool is_resolve = pc.is_gpu_depth_resolve;
            VkImage dst_img = is_resolve ? vk_depth_resolve_img_ : vk_depth_out_img_;
            VkImageView dst_view = is_resolve ? vk_depth_resolve_view_ : vk_depth_out_view_;
            const uint32_t dst_w = is_resolve ? pc.job.src_w : out_width;
            const uint32_t dst_h = is_resolve ? pc.job.src_h : out_height;
            bool& prev_copied = is_resolve ? prev_depth_resolve_copied : prev_depth_out_copied;

            const bool need_d_transition = (pc.src_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            VkImageMemoryBarrier pre[2]{};
            pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[0].oldLayout = pc.src_layout;
            pre[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].image = pc.src_img;
            pre[0].subresourceRange = {pc.aspect, 0, 1, 0, 1};
            pre[0].srcAccessMask = (pc.aspect == VK_IMAGE_ASPECT_COLOR_BIT)
                                       ? (VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                          VK_ACCESS_MEMORY_WRITE_BIT)
                                       : (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
            pre[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

            pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre[1].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].image = dst_img;
            pre[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            pre[1].srcAccessMask = prev_copied ? VK_ACCESS_TRANSFER_READ_BIT : 0;
            pre[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

            ds->cmd_pipeline_barrier(
                slot.cmd_buf,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                0, 0, nullptr, 0, nullptr, 2, pre);

            VkRenderingAttachmentInfo color_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            color_att.imageView = dst_view;
            color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color_att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {dst_w, dst_h}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &color_att;

            ds->cmd_begin_rendering(slot.cmd_buf, &ri);
            ds->cmd_bind_pipeline(slot.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS, pc.depth_pipe);
            VkViewport vp{0.0f, 0.0f, static_cast<float>(dst_w), static_cast<float>(dst_h), 0.0f, 1.0f};
            ds->cmd_set_viewport(slot.cmd_buf, 0, 1, &vp);
            VkRect2D sc{{0, 0}, {dst_w, dst_h}};
            ds->cmd_set_scissor(slot.cmd_buf, 0, 1, &sc);
            ds->cmd_bind_desc_sets(slot.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS, pc.depth_pipe_layout,
                                   0, 1, &pc.depth_desc_set, 0, nullptr);
            ds->cmd_push_constants(slot.cmd_buf, pc.depth_pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                                   0, sizeof(vk_hook::DepthPreviewPushConstants), &pc.depth_pc);
            ds->cmd_draw(slot.cmd_buf, 3, 1, 0, 0);
            ds->cmd_end_rendering(slot.cmd_buf);

            VkImageMemoryBarrier to_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            to_src.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_src.image = dst_img;
            to_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            to_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            ds->cmd_pipeline_barrier(slot.cmd_buf,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &to_src);

            VkBufferImageCopy reg{};
            reg.bufferOffset = pc.job.offset;
            reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            reg.imageExtent = {dst_w, dst_h, 1};
            ds->cmd_copy_image_to_buffer(slot.cmd_buf, dst_img,
                                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.buf, 1, &reg);
            prev_copied = true;

            if (need_d_transition) {
                VkImageMemoryBarrier back{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                back.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                back.newLayout = pc.src_layout;
                back.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                back.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                back.image = pc.src_img;
                back.subresourceRange = {pc.aspect, 0, 1, 0, 1};
                back.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
                back.dstAccessMask = (pc.src_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
                                         ? VK_ACCESS_TRANSFER_READ_BIT
                                         : (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                            VK_ACCESS_SHADER_READ_BIT);
                ds->cmd_pipeline_barrier(slot.cmd_buf,
                                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         0, 0, nullptr, 0, nullptr, 1, &back);
            }
            continue;
        }

        // Standard direct color or CPU-depth copy into staging buffer slice.
        VkImageAspectFlags barrier_aspect = pc.barrier_aspect != 0 ? pc.barrier_aspect : pc.aspect;
        if (pc.barrier_aspect == 0 && pc.aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
            barrier_aspect = vk_hook::depth_barrier_aspect(pc.job.src_fmt, pc.src_layout);
        }
        const bool need_transition = (pc.src_layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImageMemoryBarrier to_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        to_src.oldLayout = pc.src_layout;
        to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_src.image = pc.src_img;
        to_src.subresourceRange = {barrier_aspect, 0, 1, 0, 1};
        VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        if (!need_transition) {
            src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            to_src.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        } else if (pc.aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
            src_stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_TRANSFER_BIT;
            to_src.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        } else {
            src_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_TRANSFER_BIT;
            to_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

        ds->cmd_pipeline_barrier(slot.cmd_buf, src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &to_src);

        VkBufferImageCopy reg{};
        reg.bufferOffset = pc.job.offset;
        reg.imageSubresource = {pc.aspect, 0, 0, 1};
        reg.imageExtent = {pc.job.src_w, pc.job.src_h, 1};
        ds->cmd_copy_image_to_buffer(slot.cmd_buf, pc.src_img,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.buf, 1, &reg);

        if (need_transition) {
            VkImageMemoryBarrier back = to_src;
            back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            back.newLayout = pc.src_layout;
            back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            if (pc.src_layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
                back.dstAccessMask = 0;
            } else if (pc.aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
                dst_stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                back.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_SHADER_READ_BIT;
            } else {
                dst_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                back.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_SHADER_READ_BIT;
            }
            ds->cmd_pipeline_barrier(slot.cmd_buf, VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stage,
                                     0, 0, nullptr, 0, nullptr, 1, &back);
        }
    }

    ds->end_cmd_buf(slot.cmd_buf);
    ds->reset_fences(device, 1, &slot.fence);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot.cmd_buf;
    if (ds->queue_submit(queue, 1, &si, slot.fence) != VK_SUCCESS) {
        return;
    }
    const auto t_sub1 = clk::now();

    slot.jobs.clear();
    slot.jobs.reserve(plan.size());
    for (auto& pc : plan) slot.jobs.push_back(std::move(pc.job));
    slot.pending = true;
    ++ring_cursor_;

    perf_stats_.submit_ms += std::chrono::duration<double, std::milli>(t_sub1 - t_sub0).count();
    ++perf_stats_.frames_submitted;
    perf_stats_.gpu_depth_jobs += frame_gpu_depth;
    perf_stats_.cpu_depth_jobs += frame_cpu_depth;
}

bool StreamsManager::on_vulkan_present(VkDevice device, VkPhysicalDevice phys_dev,
                                       VkQueue queue, uint32_t queue_family,
                                       VkImage swapchain_image, VkFormat swapchain_format,
                                       uint32_t width, uint32_t height,
                                       VkImage main_depth_image, VkFormat main_depth_format,
                                       uint32_t depth_width, uint32_t depth_height,
                                       VkImageLayout main_depth_layout,
                                       float depth_normal_near, float depth_normal_far) {
    (void)main_depth_image;
    (void)main_depth_format;
    (void)depth_width;
    (void)depth_height;
    (void)main_depth_layout;
    (void)depth_normal_near;
    (void)depth_normal_far;

    std::lock_guard<std::mutex> lk(mutex_);

    const bool is_bgra = vk_hook::is_bgra_format(swapchain_format);

    bool gpu_campath_done = false;
    {
        std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
        gpu_campath_done = vk_hook::g_gpu_campath_drawn_since_present;
        vk_hook::g_gpu_campath_drawn_since_present = false;
    }

    // 1. If campath drawing is enabled (and not recording), the zero-latency GPU pass in
    //    my_vkCmdEndRendering already rendered it right after post_process and BEFORE Panorama UI.
    //    Only run the CPU fallback if the GPU pass did not execute this frame (e.g. unsupported format).
    if (!recording_.load(std::memory_order_acquire) && g_campath_draw.enabled &&
        g_campath.size() > 0 && frame_passes_.empty() && !gpu_campath_done) {
        std::vector<uint8_t> raw;
        if (readback_vk_image(device, phys_dev, queue, queue_family,
                              swapchain_image, swapchain_format, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, width, height, 4, raw)) {
            double cam_time = 0.0;
            CameraState cam = vk_hook::get_active_render_camera(cam_time);
            g_campath_drawer.draw_overlay(raw.data(), static_cast<int>(width), static_cast<int>(height),
                                          static_cast<size_t>(width) * 4, is_bgra,
                                          cam, cam_time);
            upload_vk_image(device, phys_dev, queue, queue_family,
                            swapchain_image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                            width, height, raw.data(), raw.size());
        }
        return true;
    }

    if (frame_passes_.empty()) {
        return true;
    }
    // Skip any in-flight present from before the first recorded OnClientOutput frame began.
    if (recording_.load(std::memory_order_acquire) && !frame_prepared_) {
        return true;
    }

    if (recording_.load(std::memory_order_acquire)) {
        record_frame_async_locked(device, phys_dev, queue, queue_family,
                                  swapchain_image, swapchain_format, width, height);
    } else {
        // Live preview-only path (fast GPU preview exits immediately; CPU fallback stays synchronous).
        for (size_t p = 0; p < frame_passes_.size(); ++p) {
            const bool is_last = (p + 1 == frame_passes_.size());
            capture_pass_locked(p, device, phys_dev, queue, queue_family,
                                swapchain_image, swapchain_format, width, height, is_last);
        }
    }

    {
        std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
        vk_hook::reset_pass_frame_flags_locked();
    }

    // Always present in Vulkan so every vkAcquireNextImageKHR is properly paired with
    // vkQueuePresentKHR (skipping present leaks acquired swapchain images and starves acquire).
    return true;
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
        frame_prepared_ = false;
        perf_stats_.reset();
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

        // Always schedule default-pass streams first into pass 0 (matches HLAE: main pass runs first
        // to populate UI backdrop textures, and merges all normal/depth streams regardless of name order).
        if (screen_enabled_) {
            add_recording_stream(screen_stream_, "screen");
        }
        for (const auto& kv : streams_) {
            if (!kv.second.record || !kv.second.pass.is_default_pass()) continue;
            add_recording_stream(kv.second, kv.second.name);
        }
        for (const auto& kv : streams_) {
            if (!kv.second.record || kv.second.pass.is_default_pass()) continue;
            add_recording_stream(kv.second, kv.second.name);
        }

        // If no explicit streams exist, auto-capture screen via default setting so recording always works!
        if (frame_passes_.empty()) {
            add_recording_stream(screen_stream_, "screen");
        }

        std::vector<vk_hook::PassConfig> vk_cfgs;
        vk_cfgs.reserve(frame_passes_.size());
        bool want_before = false;
        const bool multi_pass = (frame_passes_.size() > 1);
        for (size_t p = 0; p < frame_passes_.size(); ++p) {
            const auto& ap = frame_passes_[p];
            vk_hook::PassConfig pc;
            pc.pass_settings = ap.pass_settings;
            pc.need_depth = ap.has_depth;
            bool has_normal_color = false;
            bool has_before_ui_color = false;
            for (const auto& st : ap.streams) {
                if (st.is_depth()) continue;
                if (st.capture_point == StreamCapturePoint::BeforeUi) {
                    has_before_ui_color = true;
                    want_before = true;
                } else {
                    has_normal_color = true;
                }
            }
            pc.need_before_ui = has_before_ui_color;
            // Non-present passes need an after-UI snapshot for Normal streams (and as fallback if cl_drawhud 0 skips UI).
            pc.need_after_ui = multi_pass && (p + 1 < frame_passes_.size()) && (has_normal_color || has_before_ui_color);
            vk_cfgs.push_back(std::move(pc));
        }
        {
            std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
            vk_hook::g_gpu_depth_resolve_logged = false;
            vk_hook::set_pass_configs_locked(std::move(vk_cfgs));
        }
        need_before_ui_snapshot_.store(want_before, std::memory_order_release);
        need_after_ui_snapshot_.store(multi_pass, std::memory_order_release);
        active_pass_count_.store(frame_passes_.size(), std::memory_order_release);
        if (vk_hook::is_vk_debug_enabled()) {
            vk_hook::g_debug_frame_budget.store(2, std::memory_order_relaxed);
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
            for (const auto& cmd : it->second.before_commands) {
                console::exec_engine_cmd(cmd.c_str());
            }
            scene_filter_set_pass_settings(&ap.pass_settings);
            {
                std::vector<vk_hook::PassConfig> vk_cfgs(1);
                vk_cfgs[0].pass_settings = ap.pass_settings;
                vk_cfgs[0].need_depth = ap.has_depth;
                if (ap.has_depth) {
                    vk_cfgs[0].preview_depth_gpu = true;
                    vk_cfgs[0].preview_depth_mode = it->second.depth_mode;
                    vk_cfgs[0].preview_depth_channels = it->second.depth_channels;
                    vk_cfgs[0].preview_depth_val = it->second.depth_val;
                    vk_cfgs[0].preview_depth_val_max = it->second.depth_val_max;
                }
                std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
                vk_hook::g_gpu_depth_preview_logged = false;
                vk_hook::set_pass_configs_locked(std::move(vk_cfgs));
            }
            if (vk_hook::is_vk_debug_enabled()) {
                vk_hook::g_debug_frame_budget.store(2, std::memory_order_relaxed);
            }
            vk_hook::g_engine_active_pass_idx.store(0, std::memory_order_release);
            frame_passes_.push_back(std::move(ap));
            active_pass_count_.store(frame_passes_.size(), std::memory_order_release);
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

    need_before_ui_snapshot_.store(false, std::memory_order_release);
    need_after_ui_snapshot_.store(false, std::memory_order_release);
    active_pass_count_.store(0, std::memory_order_release);
    frame_prepared_ = false;
    vk_hook::g_engine_active_pass_idx.store(-1, std::memory_order_release);
    {
        std::lock_guard<std::mutex> vlk(vk_hook::g_vk_mutex);
        vk_hook::g_pass_configs.clear();
        vk_hook::reset_pass_frame_flags_locked();
        vk_hook::g_cmd_end_sdr.clear();
        vk_hook::g_cmd_end_depth_preview.clear();
    }
    {
        std::lock_guard<std::mutex> slk(vk_hook::g_stream_tag_mutex);
        vk_hook::g_stream_to_tag.clear();
    }

    // Run after_commands when shutting down a live preview pass
    if (frame_passes_.size() == 1 && frame_passes_[0].is_preview) {
        for (const auto& st : frame_passes_[0].streams) {
            for (const auto& cmd : st.after_commands) console::exec_engine_cmd(cmd.c_str());
        }
    }

    // Drain any in-flight async readbacks in exact FIFO order BEFORE closing output streams.
    flush_pending_readbacks_locked();
    const auto t_close0 = std::chrono::steady_clock::now();
    const double capture_s = perf_stats_.active
                                 ? std::chrono::duration<double>(t_close0 - perf_stats_.start_tp).count()
                                 : 0.0;

    for (auto& ap : frame_passes_) {
        for (auto& out : ap.outputs) {
            if (out) out->begin_close();
        }
    }
    for (auto& ap : frame_passes_) {
        for (auto& out : ap.outputs) {
            if (out) out->close();
        }
    }
    frame_passes_.clear();
    if (worker_pool_) worker_pool_->wait_idle();
    const double close_s = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t_close0).count();
    scene_filter_set_pass_settings(nullptr);
    if (!preview_only) {
        log_recording_perf_stats_locked(capture_s, close_s);
        perf_stats_.reset();
        console::message("done.\n");
    }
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

        auto add_matte_decals_cmds = [](StreamSettings& s) {
            s.before_commands.push_back("r_csgo_render_overlays 0");
            s.before_commands.push_back("r_csgo_render_decals 0");
            s.after_commands.push_back("r_csgo_render_overlays 1");
            s.after_commands.push_back("r_csgo_render_decals 1");
        };

        if (iequals(type, "normal") || iequals(type, "baseFx")) {
            // Default settings
        } else if (iequals(type, "depth")) {
            // Exact HLAE CS2 defaults (RenderSystemDX11Hooks.cpp:4606-4613)
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.capture_type = StreamCaptureType::DepthRgb;
            st.depth_val = 4096.0f;
            st.depth_val_max = 0.0f;
            st.depth_channels = StreamDepthChannels::Dithered;
            st.depth_mode = StreamDepthMode::PyramidalLinear;
        } else if (iequals(type, "depthWorld")) {
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.capture_type = StreamCaptureType::DepthRgb;
            st.depth_val = 4096.0f;
            st.depth_val_max = 0.0f;
            st.depth_channels = StreamDepthChannels::Dithered;
            st.depth_mode = StreamDepthMode::PyramidalLinear;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.particles_action = StreamObjectAction::NoDraw;
            st.pass.shells_action = StreamObjectAction::NoDraw;
            st.pass.first_person_legs_action = StreamObjectAction::NoDraw;
            st.pass.smoke_action = StreamObjectAction::NoDraw;
            st.pass.overlays_action = StreamObjectAction::NoDraw;
        } else if (iequals(type, "world")) {
            // Exact HLAE CS2 `world` template
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.particles_action = StreamObjectAction::NoDraw;
            st.pass.first_person_legs_action = StreamObjectAction::NoDraw;
            st.pass.shells_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.smoke_action = StreamObjectAction::NoDraw;
            st.pass.overlays_action = StreamObjectAction::NoDraw;
        } else if (iequals(type, "playersMatte")) {
            // Exact HLAE CS2 `playersMatte` template
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.particles_action = StreamObjectAction::NoDraw;
            st.pass.shells_action = StreamObjectAction::ZOnly;
            st.pass.weapons_action = StreamObjectAction::ZOnly;
            st.pass.world_action = StreamObjectAction::ZOnly;
            st.pass.sky_action = StreamObjectAction::ZOnly;
            st.pass.smoke_action = StreamObjectAction::NoDraw;
            st.pass.overlays_action = StreamObjectAction::NoDraw;
            add_matte_decals_cmds(st);
        } else if (iequals(type, "weaponsMatte")) {
            // Exact HLAE CS2 `weaponsMatte` template
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.particles_action = StreamObjectAction::NoDraw;
            st.pass.first_person_legs_action = StreamObjectAction::NoDraw;
            st.pass.shells_action = StreamObjectAction::ZOnly;
            st.pass.players_action = StreamObjectAction::ZOnly;
            st.pass.world_action = StreamObjectAction::ZOnly;
            st.pass.sky_action = StreamObjectAction::ZOnly;
            st.pass.smoke_action = StreamObjectAction::NoDraw;
            st.pass.overlays_action = StreamObjectAction::NoDraw;
            add_matte_decals_cmds(st);
        } else if (iequals(type, "viewModelMatte")) {
            // Exact HLAE CS2 `viewModelMatte` template
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.particles_action = StreamObjectAction::NoDraw;
            st.pass.first_person_legs_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.world_action = StreamObjectAction::NoDraw;
            st.pass.sky_action = StreamObjectAction::NoDraw;
            st.pass.smoke_action = StreamObjectAction::NoDraw;
            st.pass.overlays_action = StreamObjectAction::NoDraw;
            add_matte_decals_cmds(st);
        } else if (iequals(type, "particlesBlack")) {
            // Exact HLAE CS2 `particlesBlack` template
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.clear = {true, {0.0f, 0.0f, 0.0f, 1.0f}};
            st.pass.view_model_action = StreamObjectAction::ZOnly;
            st.pass.first_person_legs_action = StreamObjectAction::ZOnly;
            st.pass.shells_action = StreamObjectAction::ZOnly;
            st.pass.weapons_action = StreamObjectAction::ZOnly;
            st.pass.players_action = StreamObjectAction::ZOnly;
            st.pass.world_action = StreamObjectAction::ZOnly;
            st.pass.sky_action = StreamObjectAction::ZOnly;
            add_matte_decals_cmds(st);
        } else if (iequals(type, "particlesWhite")) {
            // Exact HLAE CS2 `particlesWhite` template
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.clear = {true, {1.0f, 1.0f, 1.0f, 1.0f}};
            st.pass.view_model_action = StreamObjectAction::ZOnly;
            st.pass.first_person_legs_action = StreamObjectAction::ZOnly;
            st.pass.shells_action = StreamObjectAction::ZOnly;
            st.pass.weapons_action = StreamObjectAction::ZOnly;
            st.pass.players_action = StreamObjectAction::ZOnly;
            st.pass.world_action = StreamObjectAction::ZOnly;
            st.pass.sky_action = StreamObjectAction::ZOnly;
            add_matte_decals_cmds(st);
        } else if (iequals(type, "matteEntity")) {
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.world_action = StreamObjectAction::ZOnly;
            st.pass.sky_action = StreamObjectAction::NoDraw;
            st.pass.smoke_action = StreamObjectAction::NoDraw;
            st.pass.particles_action = StreamObjectAction::NoDraw;
            st.pass.overlays_action = StreamObjectAction::NoDraw;
            st.pass.clear = {true, {0.0f, 1.0f, 0.0f, 1.0f}};
            add_matte_decals_cmds(st);
        } else if (iequals(type, "matteWorld")) {
            st.capture_point = StreamCapturePoint::BeforeUi;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
            st.pass.first_person_legs_action = StreamObjectAction::NoDraw;
            st.pass.particles_action = StreamObjectAction::NoDraw;
            st.pass.smoke_action = StreamObjectAction::NoDraw;
        } else if (iequals(type, "alphaEntity")) {
            st.capture_type = StreamCaptureType::Alpha;
            st.pass.world_action = StreamObjectAction::ZOnly;
            st.pass.sky_action = StreamObjectAction::NoDraw;
            st.pass.smoke_action = StreamObjectAction::NoDraw;
            st.pass.overlays_action = StreamObjectAction::NoDraw;
            st.pass.clear = {true, {0.0f, 0.0f, 0.0f, 0.0f}};
            add_matte_decals_cmds(st);
        } else if (iequals(type, "alphaWorld")) {
            st.capture_type = StreamCaptureType::Alpha;
            st.pass.players_action = StreamObjectAction::NoDraw;
            st.pass.weapons_action = StreamObjectAction::NoDraw;
            st.pass.view_model_action = StreamObjectAction::NoDraw;
        } else if (iequals(type, "hudWhite")) {
            st.pass.clear_before_ui = {true, {1.0f, 1.0f, 1.0f, 0.0f}};
        } else if (iequals(type, "hudBlack")) {
            st.pass.clear_before_ui = {true, {0.0f, 0.0f, 0.0f, 0.0f}};
        } else {
            console::warning("AFXERROR: \"%s\" is not a valid stream template.\n", type);
            return;
        }

        st.pass.sync_flags_from_actions();
        streams_[name] = std::move(st);
        return;
    }

    console::message(
        "%s normal|depth|hudBlack|hudWhite|world|playersMatte|weaponsMatte|viewModelMatte|particlesBlack|particlesWhite <sUniqueStreamName> - Add an HLAE CS2 stream.\n"
        "%s baseFx|depthWorld|matteEntity|matteWorld|alphaEntity|alphaWorld <sUniqueStreamName> - Add a compatibility stream.\n",
        arg0, arg0);
}

std::vector<std::string> StreamsManager::list_stream_names() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<std::string> names;
    names.reserve(streams_.size());
    for (const auto& kv : streams_) {
        names.push_back(kv.first);
    }
    return names;
}

void StreamsManager::console_edit(const CommandArgs& args) {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc < 2) {
        console::message("%s <sUniqueStreamName> [...] - Edit stream with given name.\n", arg0);
        return;
    }

    const char* name = args.argv(1);
    bool trigger_preview_restart = false;

    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = streams_.find(name);
        if (it == streams_.end()) {
            console::warning("AFXERROR: No stream named \"%s\" exists.\n", name);
            return;
        }

        StreamSettings& st = it->second;
        const bool update_preview = (!recording_.load(std::memory_order_acquire) && iequals(preview_name_, name));

        if (argc >= 3) {
            const char* opt = args.argv(2);
            if (iequals(opt, "record")) {
                if (argc >= 4) { st.record = std::atoi(args.argv(3)) != 0; return; }
                console::message("%s %s record 0|1 - Whether to record (1) or not (0).\nCurrent value: %d\n",
                                 arg0, name, st.record ? 1 : 0);
                return;
            } else if (iequals(opt, "settings")) {
                if (argc >= 4) {
                    auto s = RecordingSettingsManager::instance().get_by_name(args.argv(3));
                    if (!s) { console::warning("AFXERROR: There is no recording setting named %s.\n", args.argv(3)); return; }
                    st.recording_settings = std::move(s);
                    trigger_preview_restart = update_preview;
                } else {
                    console::message("%s %s settings <name> - Set recording settings to use from mirv_streams settings.\nCurrent value: %s\n",
                                     arg0, name,
                                     st.recording_settings ? st.recording_settings->name().c_str() : "(none)");
                    return;
                }
            } else if (iequals(opt, "capture")) {
                if (argc >= 4) {
                    if (iequals(args.argv(3), "beforePresent") || iequals(args.argv(3), "normal")) {
                        st.capture_point = StreamCapturePoint::Normal;
                    } else if (iequals(args.argv(3), "beforeUi")) {
                        st.capture_point = StreamCapturePoint::BeforeUi;
                    } else {
                        console::warning("AFXERROR: Expected beforePresent|beforeUi.\n");
                        return;
                    }
                    trigger_preview_restart = update_preview;
                } else {
                    console::message(
                        "%s %s capture beforePresent|beforeUi\n"
                        "\tbeforePresent - Capture the game presents on screen.\n"
                        "\tbeforeUi - Capture before Panorama UI is drawn.\n"
                        "Current value: %s\n",
                        arg0, name,
                        st.capture_point == StreamCapturePoint::BeforeUi ? "beforeUi" : "beforePresent");
                    return;
                }
            } else if (iequals(opt, "captureType")) {
                if (argc >= 4) {
                    const char* v = args.argv(3);
                    if (iequals(v, "rgb") || iequals(v, "rgba") || iequals(v, "normal")) st.capture_type = StreamCaptureType::Normal;
                    else if (iequals(v, "depth24")) st.capture_type = StreamCaptureType::Depth24;
                    else if (iequals(v, "depth24ZIP")) st.capture_type = StreamCaptureType::Depth24ZIP;
                    else if (iequals(v, "depthF")) st.capture_type = StreamCaptureType::DepthF;
                    else if (iequals(v, "depthFZIP")) st.capture_type = StreamCaptureType::DepthFZIP;
                    else if (iequals(v, "depthRgb")) st.capture_type = StreamCaptureType::DepthRgb;
                    else if (iequals(v, "alpha")) st.capture_type = StreamCaptureType::Alpha;
                    else { console::warning("AFXERROR: Invalid captureType %s.\n", v); return; }
                    trigger_preview_restart = update_preview;
                } else {
                    const char* cur = "rgb";
                    switch (st.capture_type) {
                        case StreamCaptureType::Normal: cur = "rgb"; break;
                        case StreamCaptureType::DepthRgb: cur = "depthRgb"; break;
                        case StreamCaptureType::Depth24: cur = "depth24"; break;
                        case StreamCaptureType::Depth24ZIP: cur = "depth24ZIP"; break;
                        case StreamCaptureType::DepthF: cur = "depthF"; break;
                        case StreamCaptureType::DepthFZIP: cur = "depthFZIP"; break;
                        case StreamCaptureType::Alpha: cur = "alpha"; break;
                    }
                    console::message(
                        "%s %s captureType rgb|rgba|depthRgb|depth24|depth24ZIP|depthF|depthFZIP|alpha\n"
                        "\trgb - 3 channels (RGB).\n"
                        "\trgba - 4 channels (RGBA).\n"
                        "\tdepthRgb - Capture depth with 3 channels (RGB).\n"
                        "\tdepth24 - Capture depth to normalized OpenEXR.\n"
                        "\tdepth24ZIP - Capture depth to ZIP-compressed normalized OpenEXR.\n"
                        "\tdepthF - Capture depth with 1 float channel to OpenEXR.\n"
                        "\tdepthFZIP - Capture depth with 1 float channel to ZIP-compressed OpenEXR.\n"
                        "\talpha - Capture single alpha channel.\n"
                        "Current value: %s\n",
                        arg0, name, cur);
                    return;
                }
            } else if (iequals(opt, "depthMode")) {
                if (argc >= 4) {
                    const char* v = args.argv(3);
                    if (iequals(v, "inverse")) st.depth_mode = StreamDepthMode::Inverse;
                    else if (iequals(v, "linear")) st.depth_mode = StreamDepthMode::Linear;
                    else if (iequals(v, "logE") || iequals(v, "log")) st.depth_mode = StreamDepthMode::LogE;
                    else if (iequals(v, "pyramidalLinear")) st.depth_mode = StreamDepthMode::PyramidalLinear;
                    else if (iequals(v, "pyramidalLogE") || iequals(v, "pyramidalLog")) st.depth_mode = StreamDepthMode::PyramidalLogE;
                    else { console::warning("AFXERROR: Invalid depthMode %s.\n", v); return; }
                    trigger_preview_restart = update_preview;
                } else {
                    const char* cur = "inverse";
                    switch (st.depth_mode) {
                        case StreamDepthMode::Inverse: cur = "inverse"; break;
                        case StreamDepthMode::Linear: cur = "linear"; break;
                        case StreamDepthMode::LogE: cur = "logE"; break;
                        case StreamDepthMode::PyramidalLinear: cur = "pyramidalLinear"; break;
                        case StreamDepthMode::PyramidalLogE: cur = "pyramidalLogE"; break;
                    }
                    console::message(
                        "%s %s depthMode inverse|linear|logE|pyramidalLinear|pyramidalLogE\n"
                        "\tinverse - Inversed like the game uses.\n"
                        "\tlinear - Linear depth with spherical correction.\n"
                        "\tlogE - Logarithmic depth with spherical correction.\n"
                        "\tpyramidalLinear - Linear depth without spherical correction.\n"
                        "\tpyramidalLogE - Logarithmic depth without spherical correction.\n"
                        "Current value: %s\n",
                        arg0, name, cur);
                    return;
                }
            } else if (iequals(opt, "depthChannels")) {
                if (argc >= 4) {
                    const char* v = args.argv(3);
                    if (iequals(v, "gray")) st.depth_channels = StreamDepthChannels::Gray;
                    else if (iequals(v, "splitRgb") || iequals(v, "rgb")) st.depth_channels = StreamDepthChannels::Rgb;
                    else if (iequals(v, "dithered")) st.depth_channels = StreamDepthChannels::Dithered;
                    else { console::warning("AFXERROR: Invalid depthChannels %s.\n", v); return; }
                    trigger_preview_restart = update_preview;
                } else {
                    const char* cur = "gray";
                    switch (st.depth_channels) {
                        case StreamDepthChannels::Gray: cur = "gray"; break;
                        case StreamDepthChannels::Rgb: cur = "splitRgb"; break;
                        case StreamDepthChannels::Dithered: cur = "dithered"; break;
                    }
                    console::message(
                        "%s %s depthChannels gray|splitRgb|dithered\n"
                        "\tgray - Set all 3 channels (RGB) to the same depth value.\n"
                        "\tsplitRgb - Encode depth into 3 channels (RGB).\n"
                        "\tdithered - Dither the depth value into 3 channels (RGB).\n"
                        "Current value: %s\n",
                        arg0, name, cur);
                    return;
                }
            } else if (iequals(opt, "depthVal")) {
                if (argc >= 4) {
                    st.depth_val = static_cast<float>(std::atof(args.argv(3)));
                    trigger_preview_restart = update_preview;
                } else {
                    console::message("%s %s depthVal <fValue>\nCurrent value: %f\n", arg0, name, st.depth_val);
                    return;
                }
            } else if (iequals(opt, "depthValMax")) {
                if (argc >= 4) {
                    st.depth_val_max = static_cast<float>(std::atof(args.argv(3)));
                    trigger_preview_restart = update_preview;
                } else {
                    console::message("%s %s depthValMax <fValue>\nCurrent value: %f\n", arg0, name, st.depth_val_max);
                    return;
                }
            } else if (iequals(opt, "depthCompositeSmoke")) {
                if (argc >= 4) {
                    st.depth_composite_smoke = std::atoi(args.argv(3)) != 0;
                    trigger_preview_restart = update_preview;
                } else {
                    console::message("%s %s depthCompositeSmoke 0|1 - Whether to composite smoke depth (1) or not (0).\nCurrent value: %d\n",
                                     arg0, name, st.depth_composite_smoke ? 1 : 0);
                    return;
                }
            } else if (iequals(opt, "autoForceFullResSmoke")) {
                if (argc >= 4) {
                    st.auto_force_full_res_smoke = std::atoi(args.argv(3)) != 0;
                    trigger_preview_restart = update_preview;
                } else {
                    console::message("%s %s autoForceFullResSmoke 0|1\nCurrent value: %d\n",
                                     arg0, name, st.auto_force_full_res_smoke ? 1 : 0);
                    return;
                }
            } else if (iequals(opt, "clear")) {
                if (argc == 4 && iequals(args.argv(3), "default")) {
                    st.pass.clear.enabled = false;
                    trigger_preview_restart = update_preview;
                } else if (argc >= 7) {
                    st.pass.clear.enabled = true;
                    st.pass.clear.rgba[0] = static_cast<float>(std::atof(args.argv(3)));
                    st.pass.clear.rgba[1] = static_cast<float>(std::atof(args.argv(4)));
                    st.pass.clear.rgba[2] = static_cast<float>(std::atof(args.argv(5)));
                    st.pass.clear.rgba[3] = static_cast<float>(std::atof(args.argv(6)));
                    trigger_preview_restart = update_preview;
                } else {
                    console::message(
                        "%s %s clear default|(<fRed> <fGreen> <fBlue> <fAlpha>) - Override main render target clear color ([0.0, 1.0]).\n",
                        arg0, name);
                    if (!st.pass.clear.enabled) {
                        console::message("Current value: default\n");
                    } else {
                        console::message("Current value: %f %f %f %f\n",
                                         st.pass.clear.rgba[0], st.pass.clear.rgba[1],
                                         st.pass.clear.rgba[2], st.pass.clear.rgba[3]);
                    }
                    return;
                }
            } else if (iequals(opt, "clearBeforeUI")) {
                if (argc == 4 && iequals(args.argv(3), "none")) {
                    st.pass.clear_before_ui.enabled = false;
                    trigger_preview_restart = update_preview;
                } else if (argc >= 7) {
                    st.pass.clear_before_ui.enabled = true;
                    st.pass.clear_before_ui.rgba[0] = static_cast<float>(std::atof(args.argv(3)));
                    st.pass.clear_before_ui.rgba[1] = static_cast<float>(std::atof(args.argv(4)));
                    st.pass.clear_before_ui.rgba[2] = static_cast<float>(std::atof(args.argv(5)));
                    st.pass.clear_before_ui.rgba[3] = static_cast<float>(std::atof(args.argv(6)));
                    trigger_preview_restart = update_preview;
                } else {
                    console::message(
                        "%s %s clearBeforeUI none|(<fRed> <fGreen> <fBlue> <fAlpha>) - Clear color before Panorama UI ([0.0, 1.0]).\n",
                        arg0, name);
                    if (!st.pass.clear_before_ui.enabled) {
                        console::message("Current value: none\n");
                    } else {
                        console::message("Current value: %f %f %f %f\n",
                                         st.pass.clear_before_ui.rgba[0], st.pass.clear_before_ui.rgba[1],
                                         st.pass.clear_before_ui.rgba[2], st.pass.clear_before_ui.rgba[3]);
                    }
                    return;
                }
            } else if (iequals(opt, "beforeCommands")) {
                SubCommandArgs sub(args, 3);
                edit_commands_subcmd(st.before_commands, sub);
                trigger_preview_restart = update_preview;
            } else if (iequals(opt, "afterCommands")) {
                SubCommandArgs sub(args, 3);
                edit_commands_subcmd(st.after_commands, sub);
                trigger_preview_restart = update_preview;
            } else if (iequals(opt, "actionFilter")) {
                SubCommandArgs sub(args, 3);
                auto copy = st.pass.action_filter
                    ? std::make_shared<SceneActionFilterList>(*st.pass.action_filter)
                    : std::make_shared<SceneActionFilterList>();
                if (copy->console(sub)) {
                    st.pass.action_filter = std::move(copy);
                    trigger_preview_restart = update_preview;
                }
            } else if (iequals(opt, "viewModelAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.view_model_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "particlesAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.particles_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "firstPersonLegsAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.first_person_legs_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "shellsAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.shells_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "weaponsAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.weapons_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "playersAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.players_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "worldAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.world_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "skyAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.sky_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "smokeAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.smoke_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "overlaysAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.overlays_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "scopeAction")) { SubCommandArgs sub(args, 3); edit_action_subcmd(st.pass.scope_action, sub); st.pass.sync_flags_from_actions(); trigger_preview_restart = update_preview; }
            else if (iequals(opt, "drawCampath")) {
                if (argc >= 4) {
                    st.pass.do_campath_draw = std::atoi(args.argv(3)) != 0;
                    trigger_preview_restart = update_preview;
                } else {
                    console::message("%s %s drawCampath 0|1\nCurrent value: %d\n", arg0, name, st.pass.do_campath_draw ? 1 : 0);
                    return;
                }
            } else {
                goto print_all_options;
            }
            goto finish_edit;
        }

    print_all_options:
        // Exact 1-to-1 per-line help output matching HLAE AfxHookSource2
        console::message("%s %s record [...] - Whether to record.\n", arg0, name);
        console::message("%s %s capture [...] - When to capture.\n", arg0, name);
        console::message("%s %s settings [...] - Output settings to use.\n", arg0, name);
        console::message("%s %s captureType [...] - The type of capture.\n", arg0, name);
        console::message("%s %s depthCompositeSmoke [...] - If depth capture whether or not to composite smoke.\n", arg0, name);
        console::message("%s %s depthVal [...] - Minimum depth value.\n", arg0, name);
        console::message("%s %s depthValMax [...] - Maximum depth value.\n", arg0, name);
        console::message("%s %s depthChannels [...] - How to transform depth into color channels.\n", arg0, name);
        console::message("%s %s depthMode [...] - How to transform the depth view.\n", arg0, name);
        console::message("%s %s clear [...] - Override main render target clear (stream background).\n", arg0, name);
        console::message("%s %s clearBeforeUI [...] - Override clear color before Panorama UI.\n", arg0, name);
        console::message("%s %s autoForceFullResSmoke [...] - Force full resolution smoke passes for depth.\n", arg0, name);
        console::message("%s %s beforeCommands [...] - Commands to execute before the stream is rendered.\n", arg0, name);
        console::message("%s %s afterCommands [...] - Commands to execute after the stream is rendered.\n", arg0, name);
        console::message("%s %s actionFilter [...] - Filters applied first (by material name / entity handle / view).\n", arg0, name);
        console::message("%s %s viewModelAction [...]\n", arg0, name);
        console::message("%s %s particlesAction [...]\n", arg0, name);
        console::message("%s %s firstPersonLegsAction [...]\n", arg0, name);
        console::message("%s %s shellsAction [...]\n", arg0, name);
        console::message("%s %s weaponsAction [...]\n", arg0, name);
        console::message("%s %s playersAction [...]\n", arg0, name);
        console::message("%s %s worldAction [...]\n", arg0, name);
        console::message("%s %s skyAction [...]\n", arg0, name);
        console::message("%s %s smokeAction [...]\n", arg0, name);
        console::message("%s %s overlaysAction [...]\n", arg0, name);
        console::message("%s %s scopeAction [...]\n", arg0, name);
        console::message("%s %s drawCampath [...] - Whether to draw campath overlay in this stream.\n", arg0, name);
        return;
    }

finish_edit:
    if (trigger_preview_restart) {
        record_start(true);
    }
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
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!streams_.count(name)) {
            console::warning("AFXERROR: No stream named \"%s\" exists.\n", name);
            return;
        }
    }
    preview_name_ = name;
    preview_active_.store(true, std::memory_order_release);
    record_start(true);
}

void StreamsManager::console_preview_end() {
    if (recording_.load()) {
        console::warning("AFXERROR: can not be changed during recording.\n");
        return;
    }
    if (!preview_name_.empty()) {
        preview_name_.clear();
        preview_active_.store(false, std::memory_order_release);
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

HINAWW_CON_COMMAND_COMPLETER(mirv_streams) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1,
            {"add", "edit", "remove", "print", "preview", "previewEnd", "picker", "record", "settings"},
            out_suggestions);
        return;
    }

    const char* cmd1 = args.argv(1);
    if (iequals(cmd1, "add")) {
        console::suggest_candidates(ctx, 2,
            {"normal", "depth", "hudBlack", "hudWhite", "world",
             "playersMatte", "weaponsMatte", "viewModelMatte", "particlesBlack", "particlesWhite",
             "baseFx", "depthWorld", "matteEntity", "matteWorld", "alphaEntity", "alphaWorld"},
            out_suggestions);
        return;
    }

    if (iequals(cmd1, "remove") || iequals(cmd1, "preview")) {
        console::suggest_candidates(ctx, 2, StreamsManager::instance().list_stream_names(), out_suggestions);
        return;
    }

    if (iequals(cmd1, "edit")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2, StreamsManager::instance().list_stream_names(), out_suggestions);
            return;
        }
        if (ctx.active_arg == 3) {
            console::suggest_candidates(ctx, 3,
                {"record", "capture", "settings", "captureType", "depthCompositeSmoke",
                 "depthVal", "depthValMax", "depthChannels", "depthMode",
                 "clear", "clearBeforeUI", "autoForceFullResSmoke",
                 "beforeCommands", "afterCommands", "actionFilter",
                 "viewModelAction", "particlesAction", "firstPersonLegsAction", "shellsAction",
                 "weaponsAction", "playersAction", "worldAction", "skyAction",
                 "smokeAction", "overlaysAction", "scopeAction", "drawCampath"},
                out_suggestions);
            return;
        }
        const char* opt = args.argv(3);
        if (ctx.active_arg == 4) {
            if (iequals(opt, "record") || iequals(opt, "depthCompositeSmoke") ||
                iequals(opt, "autoForceFullResSmoke") || iequals(opt, "drawCampath")) {
                console::suggest_candidates(ctx, 4, {"0", "1"}, out_suggestions);
            } else if (iequals(opt, "capture")) {
                console::suggest_candidates(ctx, 4, {"beforePresent", "beforeUi"}, out_suggestions);
            } else if (iequals(opt, "settings")) {
                console::suggest_candidates(ctx, 4, RecordingSettingsManager::instance().list_names(), out_suggestions);
            } else if (iequals(opt, "captureType")) {
                console::suggest_candidates(ctx, 4,
                    {"rgb", "rgba", "depthRgb", "depth24", "depth24ZIP", "depthF", "depthFZIP", "alpha"},
                    out_suggestions);
            } else if (iequals(opt, "depthChannels")) {
                console::suggest_candidates(ctx, 4, {"gray", "splitRgb", "dithered"}, out_suggestions);
            } else if (iequals(opt, "depthMode")) {
                console::suggest_candidates(ctx, 4,
                    {"inverse", "linear", "logE", "pyramidalLinear", "pyramidalLogE"},
                    out_suggestions);
            } else if (iequals(opt, "clear")) {
                console::suggest_candidates(ctx, 4, {"default"}, out_suggestions);
            } else if (iequals(opt, "clearBeforeUI")) {
                console::suggest_candidates(ctx, 4, {"none"}, out_suggestions);
            } else if (iequals(opt, "beforeCommands") || iequals(opt, "afterCommands")) {
                console::suggest_candidates(ctx, 4, {"add", "print", "clear"}, out_suggestions);
            } else if (iequals(opt, "actionFilter")) {
                console::suggest_candidates(ctx, 4, {"addEx", "print", "remove", "move", "clear"}, out_suggestions);
            } else if (iequals(opt, "viewModelAction") || iequals(opt, "particlesAction") ||
                       iequals(opt, "firstPersonLegsAction") || iequals(opt, "shellsAction") ||
                       iequals(opt, "weaponsAction") || iequals(opt, "playersAction") ||
                       iequals(opt, "worldAction") || iequals(opt, "skyAction") ||
                       iequals(opt, "smokeAction") || iequals(opt, "overlaysAction") ||
                       iequals(opt, "scopeAction")) {
                console::suggest_candidates(ctx, 4, {"draw", "noDraw", "zOnly"}, out_suggestions);
            }
            return;
        }
        if (ctx.active_arg >= 5 && iequals(opt, "actionFilter") && iequals(args.argv(4), "addEx")) {
            bool has_action = false;
            bool has_scope = false;
            for (int i = 5; i < ctx.active_arg && i < args.argc(); ++i) {
                if (istarts_with(args.argv(i), "action=")) has_action = true;
                if (istarts_with(args.argv(i), "scope=")) has_scope = true;
            }
            std::vector<std::string> opts;
            if (!has_action) {
                opts.insert(opts.end(), {"action=draw", "action=noDraw", "action=zOnly"});
            }
            if (!has_scope) {
                opts.insert(opts.end(), {"scope=object", "scope=pass"});
            }
            opts.insert(opts.end(),
                {"name=", "modelName=", "className=", "viewName=", "viewPass=",
                 "handle=", "parentHandle=", "rootHandle="});
            console::suggest_candidates(ctx, ctx.active_arg, opts, out_suggestions);
            return;
        }
        return;
    }

    if (iequals(cmd1, "picker")) {
        console::suggest_candidates(ctx, 2,
            {"pickEntity", "pickMaterial", "visible", "hidden", "print", "stop"},
            out_suggestions);
        return;
    }

    if (iequals(cmd1, "record")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2,
                {"start", "end", "name", "take", "format", "fps", "screen",
                 "startMovieWav", "startMovieWavPath", "cam", "campath"},
                out_suggestions);
            return;
        }
        const char* cmd2 = args.argv(2);
        if (ctx.active_arg == 3) {
            if (iequals(cmd2, "format")) {
                console::suggest_candidates(ctx, 3, {"tga", "bmp"}, out_suggestions);
            } else if (iequals(cmd2, "fps")) {
                console::suggest_candidates(ctx, 3, {"default", "30", "60", "120", "240", "300", "600"}, out_suggestions);
            } else if (iequals(cmd2, "startMovieWav")) {
                console::suggest_candidates(ctx, 3, {"0", "1"}, out_suggestions);
            } else if (iequals(cmd2, "startMovieWavPath")) {
                console::suggest_candidates(ctx, 3, {"default"}, out_suggestions);
            } else if (iequals(cmd2, "screen")) {
                console::suggest_candidates(ctx, 3, {"enabled", "settings"}, out_suggestions);
            } else if (iequals(cmd2, "cam") || iequals(cmd2, "campath")) {
                console::suggest_candidates(ctx, 3, {"enabled", "path"}, out_suggestions);
            }
            return;
        }
        if (ctx.active_arg == 4) {
            const char* cmd3 = args.argv(3);
            if (iequals(cmd2, "screen")) {
                if (iequals(cmd3, "enabled")) {
                    console::suggest_candidates(ctx, 4, {"0", "1"}, out_suggestions);
                } else if (iequals(cmd3, "settings")) {
                    console::suggest_candidates(ctx, 4, RecordingSettingsManager::instance().list_names(), out_suggestions);
                }
            } else if (iequals(cmd2, "cam") || iequals(cmd2, "campath")) {
                if (iequals(cmd3, "enabled")) {
                    console::suggest_candidates(ctx, 4, {"0", "1"}, out_suggestions);
                } else if (iequals(cmd3, "path")) {
                    console::suggest_candidates(ctx, 4, {"default"}, out_suggestions);
                }
            }
            return;
        }
        return;
    }

    if (iequals(cmd1, "settings")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2, {"print", "edit", "remove", "add"}, out_suggestions);
            return;
        }
        const char* cmd2 = args.argv(2);
        if (ctx.active_arg == 3) {
            if (iequals(cmd2, "edit")) {
                console::suggest_candidates(ctx, 3, RecordingSettingsManager::instance().list_names(), out_suggestions);
            } else if (iequals(cmd2, "remove")) {
                console::suggest_candidates(ctx, 3, RecordingSettingsManager::instance().list_removable_names(), out_suggestions);
            } else if (iequals(cmd2, "add")) {
                console::suggest_candidates(ctx, 3, {"ffmpeg", "ffmpegEx", "sampler", "multi", "interleave"}, out_suggestions);
            }
            return;
        }
        if (iequals(cmd2, "edit")) {
            auto s = RecordingSettingsManager::instance().get_by_name(args.argv(3));
            if (!s) return;
            const auto subcmds = s->edit_subcommands();
            if (ctx.active_arg == 4) {
                console::suggest_candidates(ctx, 4, subcmds, out_suggestions);
                return;
            }
            if (ctx.active_arg == 5) {
                const char* opt = args.argv(4);
                bool valid_opt = false;
                for (const auto& sc : subcmds) {
                    if (iequals(sc, opt)) { valid_opt = true; break; }
                }
                if (!valid_opt) return;
                if (iequals(opt, "format")) {
                    console::suggest_candidates(ctx, 5, {"tga", "bmp"}, out_suggestions);
                } else if (iequals(opt, "method")) {
                    console::suggest_candidates(ctx, 5, {"rectangle", "trapezoid"}, out_suggestions);
                } else if (iequals(opt, "settings") || iequals(opt, "add") || iequals(opt, "remove")) {
                    console::suggest_candidates(ctx, 5, RecordingSettingsManager::instance().list_names(), out_suggestions);
                } else if (iequals(opt, "path") || iequals(opt, "ffmpegPath")) {
                    console::suggest_candidates(ctx, 5, {"default"}, out_suggestions);
                }
                return;
            }
        }
        return;
    }
}

} // namespace hinaww
