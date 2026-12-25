#pragma once

namespace hinaww {

inline constexpr const char* kAppName = "hinaww";
inline constexpr const char* kAppTitle = "HinaWW (HinaWW Is Not A Wine Wrapper)";
inline constexpr const char* kAppVersion = "1.0.0";

// Environment variables passed from launcher to libhinaww.so / CS2
inline constexpr const char* kEnvFfmpegPath = "HINAWW_FFMPEG_PATH";
inline constexpr const char* kEnvLogPath = "HINAWW_LOG_PATH";
inline constexpr const char* kEnvRecordDir = "HINAWW_RECORD_DIR";
inline constexpr const char* kEnvDebug = "HINAWW_DEBUG";
inline constexpr const char* kEnvUsrLocalCsgo = "USRLOCALCSGO";

} // namespace hinaww
