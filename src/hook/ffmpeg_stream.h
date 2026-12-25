#pragma once

#include "hook/image_output.h"

#include <sys/types.h>
#include <string>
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
    void close() override;

    bool has_error() const { return error_; }
    const std::string& last_cmdline() const { return last_cmdline_; }

private:
    bool start_process(const ImageDesc& desc);
    bool write_all(const uint8_t* data, size_t len);

    std::string output_file_;
    std::string stream_path_;
    std::string options_template_;
    double framerate_ = 60.0;
    std::string custom_ffmpeg_path_;
    bool is_ex_template_ = false;

    bool started_ = false;
    bool error_ = false;
    int pipe_fd_ = -1;
    pid_t child_pid_ = -1;
    ImageDesc started_desc_{};
    std::string last_cmdline_;
};

} // namespace hinaww
