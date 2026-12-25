#pragma once

#include <string>

namespace hinaww {

// Set redirect target for CS2 `startmovie __afx_wav__ wav` -> `<dest_path>` (e.g. take0000/audio.wav).
void wav_redirect_set_target(const std::string& dest_path);
void wav_redirect_clear();

// Rewrite path if it matches __afx_wav__*.wav
std::string wav_redirect_rewrite(const char* path);

} // namespace hinaww
