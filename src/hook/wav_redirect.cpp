#include "hook/wav_redirect.h"
#include "common/string_tools.h"

#include <cstring>
#include <mutex>

namespace hinaww {

namespace {
std::mutex g_wav_mutex;
std::string g_wav_target;
} // namespace

void wav_redirect_set_target(const std::string& dest_path) {
    std::lock_guard<std::mutex> lk(g_wav_mutex);
    g_wav_target = dest_path;
    if (!dest_path.empty()) {
        std::string dir = parent_directory(dest_path);
        if (!dir.empty()) ensure_directories(dir);
    }
}

void wav_redirect_clear() {
    std::lock_guard<std::mutex> lk(g_wav_mutex);
    g_wav_target.clear();
}

std::string wav_redirect_rewrite(const char* path) {
    if (!path) return {};
    if (!std::strstr(path, "__afx_wav__")) return {};
    std::lock_guard<std::mutex> lk(g_wav_mutex);
    return g_wav_target;
}

} // namespace hinaww
