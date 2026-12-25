#pragma once

#include "hook/image_output.h"

#include <sys/types.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hinaww {

// Detect system ffmpeg invocation (automatically handles SteamLinuxRuntime_sniper
// by routing through /usr/bin/steam-runtime-launch-client --host -- <ffmpeg>).
std::vector<std::string> detect_system_ffmpeg_prefix(const std::string& custom_ffmpeg_path = "");

// Resolve default system ffmpeg binary path on host (e.g. /usr/bin/ffmpeg).
std::string default_system_ffmpeg_path();

// Expand HLAE FFmpeg option template placeholders:
//   {FFMPEG_PATH}, {AFX_OUTPUT_FILE}, {AFX_STREAM_PATH}, {WIDTH}, {HEIGHT},
//   {PIXEL_FORMAT}, {FRAMERATE}, {QUOTE}, {{, }}
std::string expand_ffmpeg_template(const std::string& tmpl,
                                   const std::string& ffmpeg_path,
                                   const std::string& output_file,
                                   const std::string& stream_path,
                                   int width, int height,
                                   const std::string& pixel_format,
                                   double framerate);

// Tokenize a command-line string into argv respecting quotes.
std::vector<std::string> split_command_line(const std::string& cmdline);

// POSIX pipe-backed FFmpeg video output stream (uses system ffmpeg directly).
class OutFfmpegStream : public OutVideoStream {
public:
    OutFfmpegStream(std::string output_file,
                    std::string stream_path,
                    std::string options_template,
                    double framerate,
                    std::string custom_ffmpeg_path = "",
                    bool is_ex_template = false);
    ~OutFfmpegStream() override;

    bool supply_frame(const std::shared_ptr<ImageBuffer>& frame) override;
    void begin_close() override;
    void close() override;

    bool has_error() const { return error_.load(std::memory_order_acquire); }
    const std::string& last_cmdline() const { return last_cmdline_; }

private:
    bool start_process(const ImageDesc& desc);
    bool write_all(const uint8_t* data, size_t len);
    bool write_frame(const ImageBuffer& frame);
    void writer_loop();

    static constexpr size_t kMaxQueueBytes = 128u * 1024u * 1024u;
    static constexpr size_t kMinQueuedFrames = 2;
    static constexpr size_t kMaxQueuedFrames = 16;

    std::string output_file_;
    std::string stream_path_;
    std::string options_template_;
    double framerate_ = 60.0;
    std::string custom_ffmpeg_path_;
    bool is_ex_template_ = false;

    bool started_ = false;
    std::atomic<bool> error_{false};
    int pipe_fd_ = -1;
    pid_t child_pid_ = -1;
    ImageDesc started_desc_{};
    std::string last_cmdline_;

    std::mutex q_mutex_;
    std::condition_variable q_not_empty_;
    std::condition_variable q_not_full_;
    std::deque<std::shared_ptr<ImageBuffer>> queue_;
    size_t queue_bytes_ = 0;
    bool stopping_ = false;
    std::thread writer_thread_;
};

} // namespace hinaww
