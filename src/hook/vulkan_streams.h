#pragma once

#include "hook/console.h"
#include "hook/image_output.h"
#include "hook/output_path.h"
#include "hook/stream_settings.h"

#include <vulkan/vulkan.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hinaww {

// ---------------------------------------------------------------------------
// Vulkan Dispatch Interception Entrypoints (wired from dlsym hook in main.cpp)
// ---------------------------------------------------------------------------
PFN_vkVoidFunction hook_vkGetInstanceProcAddr(VkInstance instance, const char* name,
                                              PFN_vkGetInstanceProcAddr real_fn);
PFN_vkVoidFunction hook_vkGetDeviceProcAddr(VkDevice device, const char* name,
                                            PFN_vkGetDeviceProcAddr real_fn);

struct VulkanHookStatus {
    bool device_hooked = false;
    bool swapchain_hooked = false;
    uint32_t swapchain_width = 0;
    uint32_t swapchain_height = 0;
    bool depth_tracked = false;
};
VulkanHookStatus vulkan_streams_get_status();

// ---------------------------------------------------------------------------
// Depth linearization (exact 1-to-1 formulas from shaders/afx_depth_ps_5_0.fxc)
// ---------------------------------------------------------------------------
void linearize_depth_buffer(const float* raw_depth, int width, int height,
                            float near_z, float far_z,
                            const StreamSettings& stream,
                            ImageBuffer& out_img);

// ---------------------------------------------------------------------------
// StreamsManager — 1-to-1 parity with HLAE CAfxStreams (Vulkan native backend)
// ---------------------------------------------------------------------------
class StreamsManager {
public:
    static StreamsManager& instance();

    bool is_recording() const { return recording_.load(std::memory_order_acquire); }
    bool has_preview() const { return !preview_name_.empty(); }
    const std::string& preview_name() const { return preview_name_; }

    // Multi-pass lifecycle driven by render_service.cpp
    size_t prepare_frame_passes();
    void begin_render_pass(size_t pass_index);
    void end_render_pass(size_t pass_index);
    void finish_frame();

    // Called from Vulkan present hook when a pass finishes rendering into swapchain_image
    bool on_vulkan_present(VkDevice device, VkPhysicalDevice phys_dev,
                           VkQueue queue, uint32_t queue_family,
                           VkImage swapchain_image, VkFormat swapchain_format,
                           uint32_t width, uint32_t height,
                           VkImage main_depth_image, VkFormat main_depth_format);

    // Record control
    bool record_start(bool preview_only = false);
    void record_end(bool preview_only = false);

    // Record configuration accessors
    void set_record_name(const std::string& name) { record_name_ = name; }
    const std::string& record_name() const { return record_name_; }
    void set_take(const std::string& t) { take_name_ = t; }
    const std::string& take() const { return take_name_; }
    void set_override_fps(bool en, float fps = 0.0f) { override_fps_ = en; if (en) override_fps_val_ = fps; }
    bool override_fps() const { return override_fps_; }
    float override_fps_val() const { return override_fps_val_; }
    void set_start_movie_wav(bool en) { start_movie_wav_ = en; }
    bool start_movie_wav() const { return start_movie_wav_; }
    void set_campath_autosave(bool en) { campath_autosave_ = en; }
    bool campath_autosave() const { return campath_autosave_; }
    void set_cam_export(bool en) { cam_export_ = en; }
    bool cam_export() const { return cam_export_; }
    void set_format_bmp(bool bmp) { format_bmp_ = bmp; }
    bool format_bmp() const { return format_bmp_; }

    OutputPathSetting& wav_path() { return wav_path_; }
    OutputPathSetting& campath_path() { return campath_path_; }
    OutputPathSetting& cam_path() { return cam_path_; }

    // Console handlers (1-to-1 with mirv_streams)
    void console_add(const CommandArgs& args);
    void console_edit(const CommandArgs& args);
    void console_remove(const CommandArgs& args);
    void console_print();
    void console_preview(const CommandArgs& args);
    void console_preview_end();
    void console_record_screen(const CommandArgs& args);
    void console_picker(const CommandArgs& args);

    // Shutdown cleanly on game exit
    void shutdown();

private:
    StreamsManager();

    struct ActivePass {
        std::vector<StreamSettings> streams;
        std::vector<std::shared_ptr<OutVideoStream>> outputs;
        RenderPassSettings pass_settings;
        bool is_preview = false;
        bool has_depth = false;
    };

    bool init_output_path_values();
    std::string expand_record_path(const OutputPathSetting& setting) const;

    // Vulkan staging readback helper
    bool readback_vk_image(VkDevice device, VkPhysicalDevice phys_dev,
                           VkQueue queue, uint32_t queue_family,
                           VkImage image, VkImageAspectFlags aspect,
                           VkImageLayout initial_layout,
                           uint32_t width, uint32_t height, size_t bpp,
                           std::vector<uint8_t>& out_data);
    bool upload_vk_image(VkDevice device, VkPhysicalDevice phys_dev,
                         VkQueue queue, uint32_t queue_family,
                         VkImage image, VkImageLayout layout,
                         uint32_t width, uint32_t height,
                         const uint8_t* data, size_t byte_size);
    void ensure_vk_helpers(VkDevice device, VkPhysicalDevice phys_dev, uint32_t queue_family, size_t min_bytes);
    void release_vk_helpers();

    struct CI_Less {
        bool operator()(const std::string& a, const std::string& b) const;
    };

    mutable std::mutex mutex_;
    std::map<std::string, StreamSettings, CI_Less> streams_;
    StreamSettings screen_stream_;
    bool screen_enabled_ = false;
    std::string preview_name_;

    std::atomic<bool> recording_{false};
    std::string record_name_;
    std::string take_name_ = "take";
    bool format_bmp_ = false;
    bool override_fps_ = false;
    float override_fps_val_ = 60.0f;
    float start_fps_ = 60.0f;
    bool start_movie_wav_ = true;
    bool start_movie_wav_used_ = false;
    bool campath_autosave_ = true;
    bool cam_export_ = false;
    bool cam_export_used_ = false;

    // Saved engine ConVars restored on record end
    float old_host_framerate_ = 0.0f;
    int old_no_focus_sleep_ = 50;
    bool old_always_render_ = false;
    bool old_wait_on_present_ = false;
    bool saved_host_framerate_ = false;

    OutputPathSetting wav_path_;
    OutputPathSetting campath_path_;
    OutputPathSetting cam_path_;
    OutputPathValues path_values_;
    std::string take_dir_;

    std::shared_ptr<WorkerPool> worker_pool_;
    std::vector<ActivePass> frame_passes_;
    size_t current_pass_idx_ = 0;

    // Persistent Vulkan staging resources for fast readback
    VkDevice vk_device_ = VK_NULL_HANDLE;
    VkCommandPool vk_cmd_pool_ = VK_NULL_HANDLE;
    VkCommandBuffer vk_cmd_buf_ = VK_NULL_HANDLE;
    VkFence vk_fence_ = VK_NULL_HANDLE;
    VkBuffer vk_staging_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory vk_staging_mem_ = VK_NULL_HANDLE;
    void* vk_staging_mapped_ = nullptr;
    size_t vk_staging_size_ = 0;
};

} // namespace hinaww
