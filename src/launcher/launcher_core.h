#pragma once

#include <sys/types.h>
#include <string>
#include <vector>

namespace hinaww {

struct LauncherConfig {
    std::string cs2_dir;
    std::string sniper_run;
    std::string hook_so;
    std::string ffmpeg_path;
    std::string ffmpeg_version;
    std::string record_dir;
    std::string log_path;
    bool mmcfg_enabled = true;
    std::string mmcfg_dir;

    int width = 1920;
    int height = 1080;
    bool windowed = true;
    bool console = true;
    bool novid = true;
    std::string extra_args;
};

struct EnvironmentCheck {
    bool cs2_ok = false;
    bool sniper_ok = false;
    bool hook_ok = false;
    bool ffmpeg_ok = false;

    bool all_ok() const { return cs2_ok && sniper_ok && hook_ok; }
};

std::string default_config_path();
LauncherConfig detect_default_config();
bool load_launcher_config(LauncherConfig& cfg, const std::string& path = {});
bool save_launcher_config(const LauncherConfig& cfg, const std::string& path = {});

EnvironmentCheck check_environment(LauncherConfig& cfg);
std::string query_ffmpeg_version(const std::string& ffmpeg_path);

// Split shell-style extra arguments (supports quotes)
std::vector<std::string> split_launch_args(const std::string& args_str);

// Build final argv executed via execvp (sniper/run -- env ... cs2.sh -insecure ...)
std::vector<std::string> build_launch_argv(const LauncherConfig& cfg);
std::string format_launch_command(const LauncherConfig& cfg);

// Spawn CS2 asynchronously (returns child PID in out_pid)
bool launch_cs2_process(const LauncherConfig& cfg, pid_t& out_pid, std::string& out_error);

} // namespace hinaww
