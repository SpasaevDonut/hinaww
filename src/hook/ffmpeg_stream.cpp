#include "hook/ffmpeg_stream.h"
#include "hook/console.h"
#include "common/config.h"
#include "common/string_tools.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace hinaww {

namespace {

bool file_is_executable(const char* path) {
    return path && *path && access(path, X_OK) == 0;
}

bool running_in_steam_runtime() {
    // Inside SteamLinuxRuntime_sniper pressure-vessel container,
    // /usr/bin/steam-runtime-launch-client exists and /run/host exists.
    struct stat st{};
    return file_is_executable("/usr/bin/steam-runtime-launch-client") &&
           stat("/run/host/usr/bin", &st) == 0;
}

const char* image_format_to_ffmpeg_pixfmt(ImageFormat fmt) {
    switch (fmt) {
        case ImageFormat::BGR: return "bgr24";
        case ImageFormat::BGRA: return "bgra";
        case ImageFormat::RGBA: return "rgba";
        case ImageFormat::A: return "gray";
        case ImageFormat::ZFloat: return "grayf32le";
        default: return "bgra";
    }
}

} // namespace

std::string default_system_ffmpeg_path() {
    if (const char* env = std::getenv(kEnvFfmpegPath)) {
        if (*env) return env;
    }
    if (running_in_steam_runtime()) {
        // Executed on host via steam-runtime-launch-client --host --
        return "/usr/bin/ffmpeg";
    }
    if (file_is_executable("/usr/bin/ffmpeg")) return "/usr/bin/ffmpeg";
    if (file_is_executable("/usr/local/bin/ffmpeg")) return "/usr/local/bin/ffmpeg";
    return "ffmpeg";
}

std::vector<std::string> detect_system_ffmpeg_prefix(const std::string& custom_ffmpeg_path) {
    std::string bin = custom_ffmpeg_path.empty() ? default_system_ffmpeg_path() : custom_ffmpeg_path;
    if (running_in_steam_runtime()) {
        return {"/usr/bin/steam-runtime-launch-client", "--host", "--", bin};
    }
    return {bin};
}

std::string expand_ffmpeg_template(const std::string& tmpl,
                                   const std::string& ffmpeg_path,
                                   const std::string& output_file,
                                   const std::string& stream_path,
                                   int width, int height,
                                   const std::string& pixel_format,
                                   double framerate) {
    std::string out;
    out.reserve(tmpl.size() + 128);

    char fps_buf[64];
    std::snprintf(fps_buf, sizeof(fps_buf), "%.6f", framerate);
    // Strip trailing zeros after decimal point for clean ffmpeg args
    std::string fps_str(fps_buf);
    if (fps_str.find('.') != std::string::npos) {
        while (!fps_str.empty() && fps_str.back() == '0') fps_str.pop_back();
        if (!fps_str.empty() && fps_str.back() == '.') fps_str.pop_back();
    }

    size_t i = 0;
    const size_t n = tmpl.size();
    while (i < n) {
        if (tmpl[i] == '{') {
            if (i + 1 < n && tmpl[i + 1] == '{') {
                out.push_back('{');
                i += 2;
                continue;
            }
            size_t end = tmpl.find('}', i + 1);
            if (end != std::string::npos) {
                std::string key = tmpl.substr(i + 1, end - i - 1);
                if (iequals(key, "FFMPEG_PATH")) { out += ffmpeg_path; i = end + 1; continue; }
                if (iequals(key, "AFX_OUTPUT_FILE")) { out += output_file; i = end + 1; continue; }
                if (iequals(key, "AFX_STREAM_PATH")) { out += stream_path; i = end + 1; continue; }
                if (iequals(key, "WIDTH")) { out += std::to_string(width); i = end + 1; continue; }
                if (iequals(key, "HEIGHT")) { out += std::to_string(height); i = end + 1; continue; }
                if (iequals(key, "PIXEL_FORMAT")) { out += pixel_format; i = end + 1; continue; }
                if (iequals(key, "FRAMERATE")) { out += fps_str; i = end + 1; continue; }
                if (iequals(key, "QUOTE")) { out.push_back('"'); i = end + 1; continue; }
            }
        } else if (tmpl[i] == '}' && i + 1 < n && tmpl[i + 1] == '}') {
            out.push_back('}');
            i += 2;
            continue;
        }
        out.push_back(tmpl[i++]);
    }
    return out;
}

std::vector<std::string> split_command_line(const std::string& cmdline) {
    std::vector<std::string> args;
    size_t i = 0;
    const size_t n = cmdline.size();
    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(cmdline[i]))) ++i;
        if (i >= n) break;
        std::string cur;
        bool in_quote = false;
        char qchar = 0;
        while (i < n) {
            char c = cmdline[i];
            if (in_quote) {
                if (c == qchar) {
                    in_quote = false;
                    ++i;
                } else {
                    cur.push_back(c);
                    ++i;
                }
            } else {
                if (std::isspace(static_cast<unsigned char>(c))) break;
                if (c == '"' || c == '\'') {
                    in_quote = true;
                    qchar = c;
                    ++i;
                } else {
                    cur.push_back(c);
                    ++i;
                }
            }
        }
        args.push_back(std::move(cur));
    }
    return args;
}

OutFfmpegStream::OutFfmpegStream(std::string output_file,
                                 std::string stream_path,
                                 std::string options_template,
                                 double framerate,
                                 std::string custom_ffmpeg_path,
                                 bool is_ex_template)
    : output_file_(std::move(output_file)),
      stream_path_(std::move(stream_path)),
      options_template_(std::move(options_template)),
      framerate_(framerate > 0.0 ? framerate : 60.0),
      custom_ffmpeg_path_(std::move(custom_ffmpeg_path)),
      is_ex_template_(is_ex_template) {}

OutFfmpegStream::~OutFfmpegStream() {
    close();
}

bool OutFfmpegStream::start_process(const ImageDesc& desc) {
    std::string out_dir = parent_directory(output_file_);
    if (!out_dir.empty()) ensure_directories(out_dir);
    if (!stream_path_.empty()) ensure_directories(stream_path_);

    const std::string pixfmt = image_format_to_ffmpeg_pixfmt(desc.format);
    const std::string bin = custom_ffmpeg_path_.empty() ? default_system_ffmpeg_path() : custom_ffmpeg_path_;

    std::vector<std::string> argv_str;
    if (is_ex_template_) {
        // Full template (ffmpegEx): expand everything; if in sniper and argv[0] is ffmpeg, wrap with host launcher
        std::string expanded = expand_ffmpeg_template(
            options_template_, bin, output_file_, stream_path_,
            desc.width, desc.height, pixfmt, framerate_);
        auto parsed = split_command_line(expanded);
        if (parsed.empty()) {
            error_.store(true, std::memory_order_release);
            return false;
        }
        if (running_in_steam_runtime()) {
            argv_str = {"/usr/bin/steam-runtime-launch-client", "--host", "--"};
            argv_str.insert(argv_str.end(), parsed.begin(), parsed.end());
        } else {
            argv_str = std::move(parsed);
        }
    } else {
        // Standard HLAE ffmpeg template: prepend input rawvideo args, then user options
        argv_str = detect_system_ffmpeg_prefix(custom_ffmpeg_path_);

        char fps_buf[64], size_buf[64];
        std::snprintf(fps_buf, sizeof(fps_buf), "%.6f", framerate_);
        std::snprintf(size_buf, sizeof(size_buf), "%dx%d", desc.width, desc.height);

        argv_str.push_back("-y");
        argv_str.push_back("-f");
        argv_str.push_back("rawvideo");
        argv_str.push_back("-pixel_format");
        argv_str.push_back(pixfmt);
        argv_str.push_back("-video_size");
        argv_str.push_back(size_buf);
        argv_str.push_back("-framerate");
        argv_str.push_back(fps_buf);
        argv_str.push_back("-i");
        argv_str.push_back("pipe:0");

        if (desc.origin == ImageOrigin::BottomLeft) {
            argv_str.push_back("-vf");
            argv_str.push_back("vflip");
        }

        std::string expanded = expand_ffmpeg_template(
            options_template_, bin, output_file_, stream_path_,
            desc.width, desc.height, pixfmt, framerate_);
        auto extra = split_command_line(expanded);
        argv_str.insert(argv_str.end(), extra.begin(), extra.end());
    }

    last_cmdline_.clear();
    for (const auto& a : argv_str) {
        if (!last_cmdline_.empty()) last_cmdline_.push_back(' ');
        last_cmdline_ += a;
    }

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) {
        console::warning("AFXERROR: Failed to create pipe for ffmpeg: %s\n", std::strerror(errno));
        error_.store(true, std::memory_order_release);
        return false;
    }

#ifdef F_SETPIPE_SZ
    // Enlarge pipe buffer (default Linux pipe is 64 KiB) to smooth out encoder bursts.
    if (fcntl(fds[1], F_SETPIPE_SZ, 4 * 1024 * 1024) < 0) {
        (void)fcntl(fds[1], F_SETPIPE_SZ, 1 * 1024 * 1024);
    }
#endif

    // Ignore SIGPIPE in parent so closed ffmpeg pipe returns EPIPE instead of killing CS2
    signal(SIGPIPE, SIG_IGN);

    pid_t pid = fork();
    if (pid < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        console::warning("AFXERROR: fork() failed for ffmpeg: %s\n", std::strerror(errno));
        error_.store(true, std::memory_order_release);
        return false;
    }

    if (pid == 0) {
        // Child process
        dup2(fds[0], STDIN_FILENO);
        ::close(fds[0]);
        ::close(fds[1]);

        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            // Redirect stderr to ffmpeg.log inside stream_path_ if available, else /dev/null
            std::string log_path = !stream_path_.empty() ? (stream_path_ + "/ffmpeg.log") : "";
            int errfd = !log_path.empty() ? open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
            if (errfd >= 0) {
                dup2(errfd, STDERR_FILENO);
                ::close(errfd);
            } else {
                dup2(devnull, STDERR_FILENO);
            }
            ::close(devnull);
        }

        std::vector<char*> cargv;
        cargv.reserve(argv_str.size() + 1);
        for (auto& s : argv_str) cargv.push_back(s.data());
        cargv.push_back(nullptr);

        execvp(cargv[0], cargv.data());
        _exit(127);
    }

    // Parent
    ::close(fds[0]);
    pipe_fd_ = fds[1];
    child_pid_ = pid;
    started_ = true;
    started_desc_ = desc;
    stopping_ = false;
    writer_thread_ = std::thread(&OutFfmpegStream::writer_loop, this);
    console::log_info("Started system ffmpeg (pid=%d): %s\n", static_cast<int>(pid), last_cmdline_.c_str());
    return true;
}

bool OutFfmpegStream::write_all(const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = ::write(pipe_fd_, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            error_.store(true, std::memory_order_release);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    return true;
}

bool OutFfmpegStream::write_frame(const ImageBuffer& frame) {
    const size_t row_bytes = static_cast<size_t>(frame.desc.width) * frame.desc.pixel_bytes();
    if (frame.desc.pitch == row_bytes) {
        return write_all(frame.data.data(), frame.data.size());
    }
    for (int y = 0; y < frame.desc.height; ++y) {
        const uint8_t* row = frame.data.data() + static_cast<size_t>(y) * frame.desc.pitch;
        if (!write_all(row, row_bytes)) return false;
    }
    return true;
}

void OutFfmpegStream::writer_loop() {
    while (true) {
        std::shared_ptr<ImageBuffer> frame;
        {
            std::unique_lock<std::mutex> lk(q_mutex_);
            q_not_empty_.wait(lk, [this]() { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) break;
            frame = std::move(queue_.front());
            queue_.pop_front();
            if (frame && queue_bytes_ >= frame->data.size()) {
                queue_bytes_ -= frame->data.size();
            } else if (queue_.empty()) {
                queue_bytes_ = 0;
            }
            q_not_full_.notify_one();
        }
        if (frame && !error_.load(std::memory_order_acquire)) {
            if (!write_frame(*frame)) {
                std::lock_guard<std::mutex> lk(q_mutex_);
                queue_.clear();
                queue_bytes_ = 0;
                q_not_full_.notify_all();
                break;
            }
        }
    }
    if (pipe_fd_ >= 0) {
        ::close(pipe_fd_);
        pipe_fd_ = -1;
    }
}

bool OutFfmpegStream::supply_frame(const std::shared_ptr<ImageBuffer>& frame) {
    if (!frame || error_.load(std::memory_order_acquire)) return false;
    if (!started_) {
        if (!start_process(frame->desc)) return false;
    }
    const size_t frame_bytes = frame->data.size();
    const size_t max_frames = std::clamp<size_t>(
        frame_bytes > 0 ? (kMaxQueueBytes / frame_bytes) : kMaxQueuedFrames,
        kMinQueuedFrames, kMaxQueuedFrames);

    std::unique_lock<std::mutex> lk(q_mutex_);
    q_not_full_.wait(lk, [this, max_frames]() {
        return stopping_ || error_.load(std::memory_order_acquire) || queue_.size() < max_frames;
    });
    if (stopping_ || error_.load(std::memory_order_acquire)) return false;
    queue_.push_back(frame);
    queue_bytes_ += frame_bytes;
    q_not_empty_.notify_one();
    return true;
}

void OutFfmpegStream::begin_close() {
    std::lock_guard<std::mutex> lk(q_mutex_);
    stopping_ = true;
    q_not_empty_.notify_all();
    q_not_full_.notify_all();
}

void OutFfmpegStream::close() {
    begin_close();
    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }
    if (pipe_fd_ >= 0) {
        ::close(pipe_fd_);
        pipe_fd_ = -1;
    }
    if (child_pid_ > 0) {
        int status = 0;
        waitpid(child_pid_, &status, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            console::warning("AFXWARNING: ffmpeg exited with status %d (cmd: %s)\n",
                             WIFEXITED(status) ? WEXITSTATUS(status) : -1, last_cmdline_.c_str());
            error_.store(true, std::memory_order_release);
        }
        child_pid_ = -1;
    }
    {
        std::lock_guard<std::mutex> lk(q_mutex_);
        queue_.clear();
        queue_bytes_ = 0;
        stopping_ = false;
    }
    started_ = false;
}

} // namespace hinaww
