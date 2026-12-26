#pragma once

#include "hook/console.h"
#include "hook/image_output.h"
#include "hook/mirv_campath.h"
#include "hook/output_path.h"
#include "hook/stream_settings.h"

#include <vulkan/vulkan.h>

#include <atomic>
#include <chrono>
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
void vulkan_streams_on_level_init();

// Exact per-frame / per-pass multi-threaded Vulkan software command stream tagging
// (wired from MakeMatrices, SWCL::Commit, and CRenderThreadVulkan::ExecuteCommandStream)
struct FrameCameraTag {
    int pass_idx = -1;
    bool has_cam = false;
    CameraState cam{};
    double cur_time = 0.0;
    uint64_t frame_id = 0;
};

int vulkan_streams_get_engine_pass_idx();
void vulkan_streams_set_engine_camera(const CameraState& cam, double cur_time);
void vulkan_streams_tag_command_stream(void* cmd_stream, int pass_idx);
FrameCameraTag vulkan_streams_consume_command_stream(void* cmd_stream);
FrameCameraTag vulkan_streams_swap_tls_frame_tag(const FrameCameraTag& new_tag);

// ---------------------------------------------------------------------------
// Depth linearization (exact 1-to-1 formulas from shaders/afx_depth_ps_5_0.fxc)
// ---------------------------------------------------------------------------
void linearize_depth_buffer(const float* raw_depth, int width, int height,
                            float near_z, float far_z,
                            const StreamSettings& stream,
                            ImageBuffer& out_img,
                            float normal_near = 0.0f,
                            float normal_far = 1.0f);

// ---------------------------------------------------------------------------
// StreamsManager — 1-to-1 parity with HLAE CAfxStreams (Vulkan native backend)
// ---------------------------------------------------------------------------
class StreamsManager {
public:
    static StreamsManager& instance();

    bool is_recording() const { return recording_.load(std::memory_order_acquire); }
    bool has_preview() const { return preview_active_.load(std::memory_order_acquire); }
    bool need_before_ui_snapshot() const { return need_before_ui_snapshot_.load(std::memory_order_acquire); }
    bool need_after_ui_snapshot() const { return need_after_ui_snapshot_.load(std::memory_order_acquire); }
    const std::string& preview_name() const { return preview_name_; }

    // Multi-pass lifecycle driven by render_service.cpp
    size_t prepare_frame_passes();
    size_t active_pass_count() const;
    void begin_render_pass(size_t pass_index);
    void end_render_pass(size_t pass_index);
    void finish_frame();

    // Called from Vulkan present hook when a pass finishes rendering into swapchain_image
    bool on_vulkan_present(VkDevice device, VkPhysicalDevice phys_dev,
                           VkQueue queue, uint32_t queue_family,
                           VkImage swapchain_image, VkFormat swapchain_format,
                           uint32_t width, uint32_t height,
                           VkImage main_depth_image, VkFormat main_depth_format,
                           uint32_t depth_width, uint32_t depth_height,
                           VkImageLayout main_depth_layout,
                           float depth_normal_near, float depth_normal_far);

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
    std::vector<std::string> list_stream_names() const;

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
        bool logged_first_frame = false;
    };

    static constexpr size_t kReadbackRingSlots = 2;

    struct ReadbackJob {
        std::shared_ptr<OutVideoStream> output;
        size_t offset = 0;
        size_t bytes = 0;
        uint32_t src_w = 0;
        uint32_t src_h = 0;
        uint32_t out_w = 0;
        uint32_t out_h = 0;
        VkFormat src_fmt = VK_FORMAT_UNDEFINED;
        bool is_gpu_depth = false;
        bool is_cpu_depth = false;
        bool is_alpha = false;
        bool draw_campath = false;
        int share_job_idx = -1;
        CameraState cam{};
        double cam_time = 0.0;
        float vp_min_d = 0.0f;
        float vp_max_d = 1.0f;
        StreamSettings stream_cfg{};
    };

    struct ReadbackSlot {
        VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* mapped = nullptr;
        size_t capacity = 0;
        bool coherent = true;
        bool pending = false;
        std::vector<ReadbackJob> jobs;
    };

    struct RecordingPerfStats {
        bool active = false;
        bool has_last_frame_tp = false;
        std::chrono::steady_clock::time_point start_tp{};
        std::chrono::steady_clock::time_point last_frame_tp{};
        uint64_t frames_submitted = 0;
        uint64_t frames_delivered = 0;
        uint64_t gpu_depth_jobs = 0;
        uint64_t cpu_depth_jobs = 0;
        double wait_fence_ms = 0.0;
        double submit_ms = 0.0;
        double cpu_prep_ms = 0.0;
        double enqueue_ms = 0.0;
        double max_interval_ms = 0.0;

        void reset() { *this = RecordingPerfStats{}; }
    };

    bool init_output_path_values();
    std::string expand_record_path(const OutputPathSetting& setting) const;

    void capture_pass_locked(size_t pass_index,
                             VkDevice device, VkPhysicalDevice phys_dev,
                             VkQueue queue, uint32_t queue_family,
                             VkImage present_sc_img, VkFormat present_sc_fmt,
                             uint32_t out_width, uint32_t out_height,
                             bool is_present);
    void record_frame_async_locked(VkDevice device, VkPhysicalDevice phys_dev,
                                   VkQueue queue, uint32_t queue_family,
                                   VkImage present_sc_img, VkFormat present_sc_fmt,
                                   uint32_t out_width, uint32_t out_height);
    bool ensure_ring_slot_buffer(VkDevice device, VkPhysicalDevice phys_dev,
                                 ReadbackSlot& slot, size_t min_bytes);
    bool ensure_depth_out_target(VkDevice device, VkPhysicalDevice phys_dev,
                                 uint32_t width, uint32_t height);
    bool ensure_depth_resolve_target(VkDevice device, VkPhysicalDevice phys_dev,
                                     uint32_t width, uint32_t height);
    void drain_ring_slot_locked(ReadbackSlot& slot);
    void flush_pending_readbacks_locked();
    void log_recording_perf_stats_locked(double capture_s, double close_s) const;

    // Vulkan staging readback helper (used for live preview CPU fallback)
    bool readback_vk_image(VkDevice device, VkPhysicalDevice phys_dev,
                           VkQueue queue, uint32_t queue_family,
                           VkImage image, VkFormat image_format,
                           VkImageAspectFlags aspect,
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
    std::atomic<bool> preview_active_{false};
    std::atomic<bool> need_before_ui_snapshot_{false};
    std::atomic<bool> need_after_ui_snapshot_{false};
    std::atomic<size_t> active_pass_count_{0};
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
    bool frame_prepared_ = false;

    // Persistent Vulkan staging resources for fast readback
    VkDevice vk_device_ = VK_NULL_HANDLE;
    VkCommandPool vk_cmd_pool_ = VK_NULL_HANDLE;
    VkCommandBuffer vk_cmd_buf_ = VK_NULL_HANDLE;
    VkFence vk_fence_ = VK_NULL_HANDLE;
    VkBuffer vk_staging_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory vk_staging_mem_ = VK_NULL_HANDLE;
    void* vk_staging_mapped_ = nullptr;
    size_t vk_staging_size_ = 0;

    // Async batched readback ring (overlaps GPU transfers with frame rendering & encoding)
    ReadbackSlot ring_slots_[kReadbackRingSlots]{};
    size_t ring_cursor_ = 0;
    VkImage vk_depth_out_img_ = VK_NULL_HANDLE;
    VkDeviceMemory vk_depth_out_mem_ = VK_NULL_HANDLE;
    VkImageView vk_depth_out_view_ = VK_NULL_HANDLE;
    uint32_t vk_depth_out_w_ = 0;
    uint32_t vk_depth_out_h_ = 0;
    VkImage vk_depth_resolve_img_ = VK_NULL_HANDLE;
    VkDeviceMemory vk_depth_resolve_mem_ = VK_NULL_HANDLE;
    VkImageView vk_depth_resolve_view_ = VK_NULL_HANDLE;
    uint32_t vk_depth_resolve_w_ = 0;
    uint32_t vk_depth_resolve_h_ = 0;
    std::vector<float> cpu_depth_scratch_;
    std::vector<float> cpu_depth_resampled_;
    RecordingPerfStats perf_stats_{};
};

} // namespace hinaww
