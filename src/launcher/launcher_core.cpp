#include "launcher/launcher_core.h"

#include "common/config.h"
#include "common/string_tools.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <limits.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace hinaww {

namespace {

bool file_exists(const std::string& p) {
    struct stat st{};
    return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool is_exec_file(const std::string& p) {
    return !p.empty() && access(p.c_str(), X_OK) == 0 && file_exists(p);
}

bool is_dir(const std::string& p) {
    struct stat st{};
    return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string get_home_dir() {
    if (const char* h = std::getenv("HOME"); h && *h) return h;
    return ".";
}

std::string get_self_dir() {
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    return parent_directory(buf);
}

std::string realpath_or_self(const std::string& p) {
    if (p.empty()) return {};
    char buf[PATH_MAX];
    if (realpath(p.c_str(), buf)) return buf;
    return p;
}

void parse_vdf_library_paths(const std::string& vdf_path, std::vector<std::string>& out_libs) {
    std::ifstream ifs(vdf_path);
    if (!ifs.is_open()) return;
    std::string line;
    while (std::getline(ifs, line)) {
        // Match lines like:  "path"   "/mnt/filedump/SteamLibrary"
        size_t pos = line.find("\"path\"");
        if (pos == std::string::npos) continue;
        size_t q1 = line.find('"', pos + 6);
        if (q1 == std::string::npos) continue;
        size_t q2 = line.find('"', q1 + 1);
        if (q2 == std::string::npos) continue;
        std::string p = line.substr(q1 + 1, q2 - q1 - 1);
        if (is_dir(p)) out_libs.push_back(p);
    }
}

std::vector<std::string> discover_steam_libraries() {
    std::vector<std::string> libs;
    std::string home = get_home_dir();

    std::vector<std::string> roots = {
        home + "/.local/share/Steam",
        home + "/.steam/steam",
        home + "/.steam/root",
        home + "/.var/app/com.valvesoftware.Steam/.local/share/Steam",
    };

    for (const auto& r : roots) {
        if (is_dir(r)) {
            libs.push_back(r);
            parse_vdf_library_paths(r + "/steamapps/libraryfolders.vdf", libs);
            parse_vdf_library_paths(r + "/config/libraryfolders.vdf", libs);
        }
    }

    // Also scan top-level /mnt/* and /media/*/* for SteamLibrary directories
    auto scan_mount = [&](const std::string& base) {
        DIR* d = opendir(base.c_str());
        if (!d) return;
        while (struct dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::string sub = base + "/" + e->d_name;
            if (is_dir(sub + "/SteamLibrary")) libs.push_back(sub + "/SteamLibrary");
            if (is_dir(sub + "/steamapps")) libs.push_back(sub);
        }
        closedir(d);
    };
    scan_mount("/mnt");

    // Deduplicate by realpath
    std::vector<std::string> unique;
    for (const auto& l : libs) {
        std::string rp = realpath_or_self(l);
        if (std::find(unique.begin(), unique.end(), rp) == unique.end()) {
            unique.push_back(rp);
        }
    }
    return unique;
}

std::string find_in_path(const std::string& bin) {
    const char* path_env = std::getenv("PATH");
    if (!path_env) return {};
    std::stringstream ss(path_env);
    std::string item;
    while (std::getline(ss, item, ':')) {
        if (item.empty()) continue;
        std::string full = item + "/" + bin;
        if (is_exec_file(full)) return full;
    }
    return {};
}

std::string detect_hook_so() {
    std::string self_dir = get_self_dir();
    std::vector<std::string> candidates = {
        self_dir + "/libhinaww.so",
        self_dir + "/../lib/hinaww/libhinaww.so",
        self_dir + "/../lib64/hinaww/libhinaww.so",
        "/usr/local/lib/hinaww/libhinaww.so",
        "/usr/lib/hinaww/libhinaww.so",
        "./build/libhinaww.so",
        "./libhinaww.so",
    };
    for (const auto& c : candidates) {
        if (file_exists(c)) return realpath_or_self(c);
    }
    return {};
}

std::string detect_ffmpeg() {
    if (const char* env = std::getenv(kEnvFfmpegPath); env && *env && is_exec_file(env)) {
        return env;
    }
    if (is_exec_file("/usr/bin/ffmpeg")) return "/usr/bin/ffmpeg";
    if (is_exec_file("/usr/local/bin/ffmpeg")) return "/usr/local/bin/ffmpeg";
    return find_in_path("ffmpeg");
}

} // namespace

std::string default_config_path() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::string(xdg) + "/hinaww/config.ini";
    }
    return get_home_dir() + "/.config/hinaww/config.ini";
}

std::string query_ffmpeg_version(const std::string& ffmpeg_path) {
    if (!is_exec_file(ffmpeg_path)) return {};
    int pfd[2];
    if (pipe(pfd) != 0) return {};

    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        execl(ffmpeg_path.c_str(), ffmpeg_path.c_str(), "-version", static_cast<char*>(nullptr));
        _exit(127);
    }
    close(pfd[1]);
    if (pid < 0) {
        close(pfd[0]);
        return {};
    }

    char buf[256];
    ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
    close(pfd[0]);
    int status = 0;
    waitpid(pid, &status, 0);

    if (n <= 0) return {};
    buf[n] = '\0';
    std::string line(buf);
    size_t nl = line.find('\n');
    if (nl != std::string::npos) line.resize(nl);
    // Extract concise version token from "ffmpeg version n9.1 Copyright ..."
    size_t vpos = line.find("version ");
    if (vpos != std::string::npos) {
        std::string rest = line.substr(vpos + 8);
        size_t sp = rest.find(' ');
        if (sp != std::string::npos) rest.resize(sp);
        return rest;
    }
    return trim_whitespace(line);
}

LauncherConfig detect_default_config() {
    LauncherConfig cfg;
    auto libs = discover_steam_libraries();

    for (const auto& lib : libs) {
        if (cfg.cs2_dir.empty()) {
            std::string cs2 = lib + "/steamapps/common/Counter-Strike Global Offensive";
            if (is_exec_file(cs2 + "/game/cs2.sh") || is_exec_file(cs2 + "/game/bin/linuxsteamrt64/cs2")) {
                cfg.cs2_dir = cs2;
            }
        }
        if (cfg.sniper_run.empty()) {
            std::string sniper = lib + "/steamapps/common/SteamLinuxRuntime_sniper/run";
            if (is_exec_file(sniper)) {
                cfg.sniper_run = sniper;
            }
        }
    }

    cfg.hook_so = detect_hook_so();
    cfg.ffmpeg_path = detect_ffmpeg();
    cfg.ffmpeg_version = query_ffmpeg_version(cfg.ffmpeg_path);
    cfg.record_dir = get_home_dir() + "/Videos/hinaww";
    cfg.log_path = get_home_dir() + "/.cache/hinaww/hinaww.log";
    cfg.mmcfg_enabled = true;
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        cfg.mmcfg_dir = std::string(xdg) + "/hinaww/cs2";
    } else {
        cfg.mmcfg_dir = get_home_dir() + "/.config/hinaww/cs2";
    }
    return cfg;
}

bool load_launcher_config(LauncherConfig& cfg, const std::string& path) {
    std::string file = path.empty() ? default_config_path() : path;
    std::ifstream ifs(file);
    if (!ifs.is_open()) return false;

    std::string line;
    while (std::getline(ifs, line)) {
        line = trim_whitespace(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_whitespace(line.substr(0, eq));
        std::string v = trim_whitespace(line.substr(eq + 1));

        if (k == "cs2_dir" && !v.empty()) cfg.cs2_dir = v;
        else if (k == "sniper_run" && !v.empty()) cfg.sniper_run = v;
        else if (k == "hook_so" && !v.empty() && file_exists(v)) cfg.hook_so = v;
        else if (k == "ffmpeg_path" && !v.empty()) cfg.ffmpeg_path = v;
        else if (k == "record_dir" && !v.empty()) cfg.record_dir = v;
        else if (k == "log_path" && !v.empty()) cfg.log_path = v;
        else if (k == "mmcfg_enabled") cfg.mmcfg_enabled = (v == "1" || iequals(v, "true"));
        else if (k == "mmcfg_dir" && !v.empty()) cfg.mmcfg_dir = v;
        else if (k == "width") cfg.width = std::clamp(std::atoi(v.c_str()), 320, 7680);
        else if (k == "height") cfg.height = std::clamp(std::atoi(v.c_str()), 240, 4320);
        else if (k == "windowed") cfg.windowed = (v == "1" || iequals(v, "true"));
        else if (k == "console") cfg.console = (v == "1" || iequals(v, "true"));
        else if (k == "novid") cfg.novid = (v == "1" || iequals(v, "true"));
        else if (k == "extra_args") cfg.extra_args = v;
    }
    return true;
}

bool save_launcher_config(const LauncherConfig& cfg, const std::string& path) {
    std::string file = path.empty() ? default_config_path() : path;
    ensure_directories(parent_directory(file));
    std::ofstream ofs(file, std::ios::trunc);
    if (!ofs.is_open()) return false;

    ofs << "# HINAWW Launcher Configuration\n";
    ofs << "cs2_dir=" << cfg.cs2_dir << "\n";
    ofs << "sniper_run=" << cfg.sniper_run << "\n";
    ofs << "hook_so=" << cfg.hook_so << "\n";
    ofs << "ffmpeg_path=" << cfg.ffmpeg_path << "\n";
    ofs << "record_dir=" << cfg.record_dir << "\n";
    ofs << "log_path=" << cfg.log_path << "\n";
    ofs << "mmcfg_enabled=" << (cfg.mmcfg_enabled ? 1 : 0) << "\n";
    ofs << "mmcfg_dir=" << cfg.mmcfg_dir << "\n";
    ofs << "width=" << cfg.width << "\n";
    ofs << "height=" << cfg.height << "\n";
    ofs << "windowed=" << (cfg.windowed ? 1 : 0) << "\n";
    ofs << "console=" << (cfg.console ? 1 : 0) << "\n";
    ofs << "novid=" << (cfg.novid ? 1 : 0) << "\n";
    ofs << "extra_args=" << cfg.extra_args << "\n";
    return ofs.good();
}

EnvironmentCheck check_environment(LauncherConfig& cfg) {
    EnvironmentCheck chk;
    chk.cs2_ok = is_exec_file(cfg.cs2_dir + "/game/cs2.sh") &&
                 is_exec_file(cfg.cs2_dir + "/game/bin/linuxsteamrt64/cs2");
    chk.sniper_ok = is_exec_file(cfg.sniper_run);
    chk.hook_ok = file_exists(cfg.hook_so);
    chk.ffmpeg_ok = is_exec_file(cfg.ffmpeg_path);
    if (chk.ffmpeg_ok) {
        cfg.ffmpeg_version = query_ffmpeg_version(cfg.ffmpeg_path);
    } else {
        cfg.ffmpeg_version.clear();
    }
    return chk;
}

std::vector<std::string> split_launch_args(const std::string& args_str) {
    std::vector<std::string> out;
    std::string cur;
    bool in_quote = false;
    char quote_ch = 0;

    for (size_t i = 0; i < args_str.size(); ++i) {
        char c = args_str[i];
        if (in_quote) {
            if (c == quote_ch) {
                in_quote = false;
            } else {
                cur.push_back(c);
            }
        } else {
            if (c == '"' || c == '\'') {
                in_quote = true;
                quote_ch = c;
            } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                if (!cur.empty()) {
                    out.push_back(std::move(cur));
                    cur.clear();
                }
            } else {
                cur.push_back(c);
            }
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

std::vector<std::string> build_launch_argv(const LauncherConfig& cfg) {
    std::vector<std::string> argv;
    std::string hook_abs = realpath_or_self(cfg.hook_so);
    std::string cs2_sh = realpath_or_self(cfg.cs2_dir + "/game/cs2.sh");

    argv.push_back(cfg.sniper_run);
    argv.push_back("--");
    argv.push_back("env");
    argv.push_back("LD_PRELOAD=" + hook_abs);
    if (!cfg.ffmpeg_path.empty()) {
        argv.push_back(std::string(kEnvFfmpegPath) + "=" + cfg.ffmpeg_path);
    }
    if (!cfg.record_dir.empty()) {
        argv.push_back(std::string(kEnvRecordDir) + "=" + cfg.record_dir);
    }
    if (!cfg.log_path.empty()) {
        argv.push_back(std::string(kEnvLogPath) + "=" + cfg.log_path);
    }
    if (cfg.mmcfg_enabled && !cfg.mmcfg_dir.empty()) {
        argv.push_back(std::string(kEnvUsrLocalCsgo) + "=" + realpath_or_self(cfg.mmcfg_dir));
    }
    argv.push_back("SteamAppId=730");
    argv.push_back("SteamGameId=730");

    argv.push_back(cs2_sh);

    // Strictly enforce -insecure for VAC safety
    argv.push_back("-insecure");

    if (cfg.mmcfg_enabled && !cfg.mmcfg_dir.empty()) {
        argv.push_back("-afxDisableSteamStorage");
    }

    if (cfg.windowed) {
        argv.push_back("-windowed");
    } else {
        argv.push_back("-fullscreen");
    }
    if (cfg.width > 0 && cfg.height > 0) {
        argv.push_back("-w");
        argv.push_back(std::to_string(cfg.width));
        argv.push_back("-h");
        argv.push_back(std::to_string(cfg.height));
    }
    if (cfg.console) argv.push_back("-console");
    if (cfg.novid) argv.push_back("-novid");

    // Append user extra args, stripping any accidental -secure
    auto extras = split_launch_args(cfg.extra_args);
    for (const auto& tok : extras) {
        if (iequals(tok, "-secure") || iequals(tok, "-insecure")) continue;
        argv.push_back(tok);
    }
    return argv;
}

std::string format_launch_command(const LauncherConfig& cfg) {
    auto argv = build_launch_argv(cfg);
    std::string out;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0) out.push_back(' ');
        if (argv[i].find(' ') != std::string::npos) {
            out += '"' + argv[i] + '"';
        } else {
            out += argv[i];
        }
    }
    return out;
}

bool launch_cs2_process(const LauncherConfig& cfg, pid_t& out_pid, std::string& out_error) {
    LauncherConfig copy = cfg;
    auto chk = check_environment(copy);
    if (!chk.cs2_ok) {
        out_error = "CS2 installation not found at: " + cfg.cs2_dir;
        return false;
    }
    if (!chk.sniper_ok) {
        out_error = "SteamLinuxRuntime_sniper/run not found at: " + cfg.sniper_run;
        return false;
    }
    if (!chk.hook_ok) {
        out_error = "libhinaww.so not found at: " + cfg.hook_so;
        return false;
    }

    if (!cfg.record_dir.empty()) ensure_directories(cfg.record_dir);
    if (cfg.mmcfg_enabled && !cfg.mmcfg_dir.empty()) {
        // CS2 writes user settings and searches `exec` configs inside <USRLOCALCSGO>/cfg
        ensure_directories(cfg.mmcfg_dir + "/cfg");
    }
    if (!cfg.log_path.empty()) {
        ensure_directories(parent_directory(cfg.log_path));
        // Truncate previous log file for a clean session view
        std::ofstream trunc(cfg.log_path, std::ios::trunc);
    }

    auto argv = build_launch_argv(cfg);
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (auto& s : argv) cargv.push_back(s.data());
    cargv.push_back(nullptr);

    // Ensure pressure-vessel exposes libhinaww.so directory, record_dir, mmcfg_dir, and log directory
    std::string rw_fs;
    auto add_fs = [&](const std::string& dir) {
        if (dir.empty()) return;
        std::string rp = realpath_or_self(dir);
        if (!rw_fs.empty()) rw_fs.push_back(':');
        rw_fs += rp;
    };
    add_fs(parent_directory(realpath_or_self(cfg.hook_so)));
    if (!cfg.record_dir.empty()) add_fs(cfg.record_dir);
    if (cfg.mmcfg_enabled && !cfg.mmcfg_dir.empty()) add_fs(cfg.mmcfg_dir);
    if (!cfg.log_path.empty()) add_fs(parent_directory(cfg.log_path));
    if (const char* existing = std::getenv("PRESSURE_VESSEL_FILESYSTEMS_RW"); existing && *existing) {
        if (!rw_fs.empty()) rw_fs.push_back(':');
        rw_fs += existing;
    }

    pid_t pid = fork();
    if (pid < 0) {
        out_error = "fork() failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (pid == 0) {
        setsid();
        if (!rw_fs.empty()) {
            setenv("PRESSURE_VESSEL_FILESYSTEMS_RW", rw_fs.c_str(), 1);
        }
        setenv("SteamAppId", "730", 1);
        setenv("SteamGameId", "730", 1);
        execvp(cargv[0], cargv.data());
        std::fprintf(stderr, "[HINAWW] execvp(%s) failed: %s\n", cargv[0], std::strerror(errno));
        _exit(127);
    }

    out_pid = pid;
    return true;
}

} // namespace hinaww
