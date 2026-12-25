#include "hook/mirv_input.h"
#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "hook/linux_hooks.h"
#include "hook/math_campath.h"
#include "common/string_tools.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <sstream>

namespace hinaww {

extern cs2::GameUIServiceWrap g_game_ui_service;

MirvInput g_mirv_input;

// Minimal SDL3 event ABI constants (verified from SDL3/SDL_events.h & SDL_scancode.h)
namespace sdl3 {
inline constexpr uint32_t EVENT_KEY_DOWN = 0x300;
inline constexpr uint32_t EVENT_KEY_UP = 0x301;
inline constexpr uint32_t EVENT_MOUSE_MOTION = 0x400;
inline constexpr uint32_t EVENT_MOUSE_BUTTON_DOWN = 0x401;
inline constexpr uint32_t EVENT_MOUSE_BUTTON_UP = 0x402;
inline constexpr uint32_t EVENT_MOUSE_WHEEL = 0x403;

// SDL3 scancodes (USB HID usage table — fixed forever)
inline constexpr uint32_t SC_A = 4;
inline constexpr uint32_t SC_D = 7;
inline constexpr uint32_t SC_F = 9;
inline constexpr uint32_t SC_R = 21;
inline constexpr uint32_t SC_S = 22;
inline constexpr uint32_t SC_W = 26;
inline constexpr uint32_t SC_X = 27;
inline constexpr uint32_t SC_Z = 29;
inline constexpr uint32_t SC_ESCAPE = 41;
inline constexpr uint32_t SC_MINUS = 45;
inline constexpr uint32_t SC_EQUALS = 46;
inline constexpr uint32_t SC_HOME = 74;
inline constexpr uint32_t SC_PAGEUP = 75;
inline constexpr uint32_t SC_PAGEDOWN = 78;
inline constexpr uint32_t SC_RIGHT = 79;
inline constexpr uint32_t SC_LEFT = 80;
inline constexpr uint32_t SC_DOWN = 81;
inline constexpr uint32_t SC_UP = 82;
inline constexpr uint32_t SC_KP_MINUS = 86;
inline constexpr uint32_t SC_KP_PLUS = 87;
inline constexpr uint32_t SC_KP_1 = 89;
inline constexpr uint32_t SC_KP_2 = 90;
inline constexpr uint32_t SC_KP_3 = 91;
inline constexpr uint32_t SC_KP_4 = 92;
inline constexpr uint32_t SC_KP_5 = 93;
inline constexpr uint32_t SC_KP_6 = 94;
inline constexpr uint32_t SC_KP_7 = 95;
inline constexpr uint32_t SC_KP_8 = 96;
inline constexpr uint32_t SC_KP_9 = 97;
inline constexpr uint32_t SC_KP_0 = 98;
inline constexpr uint32_t SC_KP_PERIOD = 99;

// SDL3 event structs (exact 64-bit Linux ABI)
struct CommonEvent {
    uint32_t type;
    uint32_t reserved;
    uint64_t timestamp;
};

struct KeyboardEvent {
    uint32_t type;
    uint32_t reserved;
    uint64_t timestamp;
    uint32_t windowID;
    uint32_t which;
    uint32_t scancode;
    uint32_t key;
    uint16_t mod;
    uint16_t raw;
    bool down;
    bool repeat;
};

struct MouseMotionEvent {
    uint32_t type;
    uint32_t reserved;
    uint64_t timestamp;
    uint32_t windowID;
    uint32_t which;
    uint32_t state;
    float x;
    float y;
    float xrel;
    float yrel;
};

struct MouseButtonEvent {
    uint32_t type;
    uint32_t reserved;
    uint64_t timestamp;
    uint32_t windowID;
    uint32_t which;
    uint8_t button;
    bool down;
    uint8_t clicks;
    uint8_t padding;
    float x;
    float y;
};

struct MouseWheelEvent {
    uint32_t type;
    uint32_t reserved;
    uint64_t timestamp;
    uint32_t windowID;
    uint32_t which;
    float x;
    float y;
    uint32_t direction;
    float mouse_x;
    float mouse_y;
};

union Event {
    uint32_t type;
    CommonEvent common;
    KeyboardEvent key;
    MouseMotionEvent motion;
    MouseButtonEvent button;
    MouseWheelEvent wheel;
    uint8_t padding[128];
};

struct SdlRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

using SdlPollEventFn = bool (*)(Event*);
using SdlPeepEventsFn = int (*)(Event*, int, int, uint32_t, uint32_t);
using SdlSetRelMouseFn = bool (*)(void*, bool);
using SdlGetRelMouseFn = bool (*)(void*);
using SdlSetMouseGrabFn = bool (*)(void*, bool);
using SdlGetMouseGrabFn = bool (*)(void*);
using SdlSetMouseRectFn = bool (*)(void*, const SdlRect*);
using SdlGetWindowSizeFn = bool (*)(void*, int*, int*);
using SdlSetHintFn = bool (*)(const char*, const char*);
using SdlShowCursorFn = bool (*)();
using SdlHideCursorFn = bool (*)();
using SdlCursorVisibleFn = bool (*)();
using SdlSetCursorFn = bool (*)(void*);
using SdlWarpMouseFn = void (*)(void*, float, float);
using SdlWarpMouseGlobalFn = bool (*)(float, float);
using SdlGetFocusFn = void* (*)();
using SdlGetWindowFromIdFn = void* (*)(uint32_t);
using SdlGetVideoDriverFn = const char* (*)();

InlineHook g_hook_poll_event;
InlineHook g_hook_peep_events;
SdlPollEventFn g_dlsym_poll_event = nullptr;
SdlPeepEventsFn g_dlsym_peep_events = nullptr;
SdlSetRelMouseFn g_real_set_rel_mouse = nullptr;
SdlGetRelMouseFn g_real_get_rel_mouse = nullptr;
SdlSetMouseGrabFn g_real_set_mouse_grab = nullptr;
SdlGetMouseGrabFn g_real_get_mouse_grab = nullptr;
SdlSetMouseRectFn g_real_set_mouse_rect = nullptr;
SdlGetWindowSizeFn g_real_get_win_size = nullptr;
SdlSetHintFn g_real_set_hint = nullptr;
SdlShowCursorFn g_real_show_cursor = nullptr;
SdlHideCursorFn g_real_hide_cursor = nullptr;
SdlCursorVisibleFn g_real_cursor_visible = nullptr;
SdlSetCursorFn g_real_set_cursor = nullptr;
SdlWarpMouseFn g_real_warp_mouse = nullptr;
SdlWarpMouseGlobalFn g_real_warp_mouse_global = nullptr;
SdlGetFocusFn g_real_get_kbd_focus = nullptr;
SdlGetFocusFn g_real_get_mouse_focus = nullptr;
SdlGetWindowFromIdFn g_real_get_window_from_id = nullptr;
SdlGetVideoDriverFn g_real_get_video_driver = nullptr;

void* g_sdl_window = nullptr;
bool g_game_wants_rel_mouse = false;
bool g_game_wants_mouse_grab = false;
bool g_game_wants_cursor_visible = true;
bool g_our_capture_active = false;
bool g_ignore_first_motion = false;
float g_expect_warp_x = -1.0f;
float g_expect_warp_y = -1.0f;
int g_expect_warp_budget = 0;
float g_last_motion_x = -1.0f;
float g_last_motion_y = -1.0f;
std::chrono::steady_clock::time_point g_last_warp_tp{};
std::chrono::steady_clock::time_point g_last_lock_check_tp{};
thread_local bool g_in_sdl_filter = false;

bool is_camera_capture_wanted() {
    if (!g_mirv_input.camera_mode()) return false;
#ifndef HINAWW_UNIT_TEST
    if (is_console_visible()) return false;
#endif
    if (g_real_get_kbd_focus) {
        void* focused = g_real_get_kbd_focus();
        if (!focused) return false;
        g_sdl_window = focused;
    }
    return true;
}

void resolve_sdl_window(const Event* ev = nullptr) {
    if (g_real_get_kbd_focus) {
        if (void* w = g_real_get_kbd_focus()) { g_sdl_window = w; return; }
    }
    if (g_real_get_mouse_focus) {
        if (void* w = g_real_get_mouse_focus()) { g_sdl_window = w; return; }
    }
    if (!g_sdl_window && ev && g_real_get_window_from_id) {
        uint32_t wid = 0;
        if (ev->type == EVENT_KEY_DOWN || ev->type == EVENT_KEY_UP) wid = ev->key.windowID;
        else if (ev->type == EVENT_MOUSE_MOTION) wid = ev->motion.windowID;
        else if (ev->type == EVENT_MOUSE_BUTTON_DOWN || ev->type == EVENT_MOUSE_BUTTON_UP) wid = ev->button.windowID;
        if (wid != 0) {
            if (void* w = g_real_get_window_from_id(wid)) g_sdl_window = w;
        }
    }
}

void apply_pointer_lock(void* win) {
    if (!win) return;
    if (g_real_set_hint) {
        g_real_set_hint("SDL_MOUSE_RELATIVE_MODE_CENTER", "1");
        g_real_set_hint("SDL_MOUSE_RELATIVE_WARP_MOTION", "0");
    }
    // Hide cursor BEFORE warp/grab/barriers: XWayland requires a blank/hidden
    // X11 cursor to engage zwp_locked_pointer_v1 and to allow XWarpPointer.
    if (g_real_hide_cursor) g_real_hide_cursor();

    int w = 0, h = 0;
    const bool has_size = (g_real_get_win_size && g_real_get_win_size(win, &w, &h) && w > 32 && h > 32);
    if (has_size) {
        float cx = static_cast<float>(w / 2);
        float cy = static_cast<float>(h / 2);
        g_last_motion_x = -1.0f;
        g_last_motion_y = -1.0f;
        if (g_real_warp_mouse) {
            g_expect_warp_x = cx;
            g_expect_warp_y = cy;
            g_expect_warp_budget = 2;
            g_last_warp_tp = std::chrono::steady_clock::now();
            g_real_warp_mouse(win, cx, cy);
        }
    }
    if (g_real_set_mouse_grab) g_real_set_mouse_grab(win, true);
    if (g_real_set_rel_mouse) g_real_set_rel_mouse(win, true);
    if (has_size && g_real_set_mouse_rect) {
        // Create XFixes pointer barriers inset 8px inside the window so
        // XWayland activates pointer confinement and the pointer can never
        // touch/cross any window border, while still leaving room for
        // warp-based relative motion fallback if XInput2 is unavailable.
        SdlRect inset{8, 8, w - 16, h - 16};
        g_real_set_mouse_rect(win, &inset);
    }
    if (g_real_hide_cursor) g_real_hide_cursor();
}

bool is_pointer_lock_intact(void* win) {
    if (!win) return false;
    if (g_real_get_rel_mouse && !g_real_get_rel_mouse(win)) return false;
    if (g_real_get_mouse_grab && !g_real_get_mouse_grab(win)) return false;
    if (g_real_cursor_visible && g_real_cursor_visible()) return false;
    return true;
}

void sync_mouse_capture(const Event* ev = nullptr) {
    resolve_sdl_window(ev);
    const bool want = is_camera_capture_wanted();

    if (want && !g_our_capture_active) {
        if (g_sdl_window) {
            apply_pointer_lock(g_sdl_window);
            bool rel_ok = !g_real_get_rel_mouse || g_real_get_rel_mouse(g_sdl_window);
            bool grab_ok = !g_real_get_mouse_grab || g_real_get_mouse_grab(g_sdl_window);
            int w = 0, h = 0;
            if (g_real_get_win_size) g_real_get_win_size(g_sdl_window, &w, &h);
            if (rel_ok) {
                g_our_capture_active = true;
                g_ignore_first_motion = true;
                g_last_lock_check_tp = std::chrono::steady_clock::now();
                const char* drv = g_real_get_video_driver ? g_real_get_video_driver() : nullptr;
                console::log_info("MirvInput: relative mouse lock enabled (%dx%d, drv=%s rel=%d grab=%d rect=%d)\n",
                                  w, h, drv ? drv : "?", rel_ok ? 1 : 0, grab_ok ? 1 : 0, g_real_set_mouse_rect ? 1 : 0);
            }
        }
    } else if (want && g_our_capture_active && g_sdl_window) {
        // Periodically verify lock without stalling every input poll
        auto now = std::chrono::steady_clock::now();
        if (now - g_last_lock_check_tp >= std::chrono::milliseconds(250)) {
            g_last_lock_check_tp = now;
            if (!is_pointer_lock_intact(g_sdl_window)) {
                apply_pointer_lock(g_sdl_window);
            }
        }
    } else if (!want && g_our_capture_active) {
        g_our_capture_active = false;
        g_expect_warp_x = -1.0f;
        g_expect_warp_y = -1.0f;
        g_expect_warp_budget = 0;
        g_last_motion_x = -1.0f;
        g_last_motion_y = -1.0f;
        g_mirv_input.reset_keys();
        if (g_sdl_window) {
#ifndef HINAWW_UNIT_TEST
            const bool console_open = is_console_visible();
#else
            const bool console_open = false;
#endif
            const bool unfocused = (g_real_get_kbd_focus && g_real_get_kbd_focus() == nullptr);
            const bool restore_rel = (console_open || unfocused) ? false : g_game_wants_rel_mouse;
            const bool restore_grab = (console_open || unfocused) ? false : g_game_wants_mouse_grab;
            const bool restore_cursor = (console_open || unfocused) ? true : g_game_wants_cursor_visible;
            if (g_real_set_mouse_rect) g_real_set_mouse_rect(g_sdl_window, nullptr);
            if (g_real_set_rel_mouse) g_real_set_rel_mouse(g_sdl_window, restore_rel);
            if (g_real_set_mouse_grab) g_real_set_mouse_grab(g_sdl_window, restore_grab);
            if (restore_cursor) {
                if (g_real_show_cursor) g_real_show_cursor();
            } else {
                if (g_real_hide_cursor) g_real_hide_cursor();
            }
            console::log_info("MirvInput: relative mouse lock released (rel=%d cursor=%d)\n",
                              restore_rel ? 1 : 0, restore_cursor ? 1 : 0);
        }
    }
}

bool detour_SDL_SetWindowRelativeMouseMode(void* window, bool enabled) {
    if (window) g_sdl_window = window;
    g_game_wants_rel_mouse = enabled;
    if (is_camera_capture_wanted()) {
        void* win = window ? window : g_sdl_window;
        if (!g_our_capture_active || !is_pointer_lock_intact(win)) {
            bool was_active = g_our_capture_active;
            apply_pointer_lock(win);
            g_our_capture_active = true;
            if (!was_active) {
                g_ignore_first_motion = true;
                console::log_info("MirvInput: relative mouse lock enabled (cursor hidden & confined)\n");
            }
        }
        return true;
    }
    return g_real_set_rel_mouse ? g_real_set_rel_mouse(window, enabled) : false;
}

bool detour_SDL_SetWindowMouseGrab(void* window, bool grabbed) {
    if (window) g_sdl_window = window;
    g_game_wants_mouse_grab = grabbed;
    if (is_camera_capture_wanted()) {
        if (g_our_capture_active && g_real_get_mouse_grab && g_real_get_mouse_grab(window ? window : g_sdl_window)) {
            return true;
        }
        grabbed = true;
    }
    return g_real_set_mouse_grab ? g_real_set_mouse_grab(window, grabbed) : false;
}

bool detour_SDL_SetWindowMouseRect(void* window, const SdlRect* rect) {
    if (window) g_sdl_window = window;
    if (is_camera_capture_wanted()) {
        return true;
    }
    return g_real_set_mouse_rect ? g_real_set_mouse_rect(window, rect) : false;
}

bool detour_SDL_ShowCursor() {
    g_game_wants_cursor_visible = true;
    if (is_camera_capture_wanted()) {
        return true;
    }
    return g_real_show_cursor ? g_real_show_cursor() : true;
}

bool detour_SDL_HideCursor() {
    g_game_wants_cursor_visible = false;
    return g_real_hide_cursor ? g_real_hide_cursor() : true;
}

bool detour_SDL_SetCursor(void* cursor) {
    if (is_camera_capture_wanted()) {
        // Prevent CS2 from redefining a visible X11 cursor while camera lock is active
        return true;
    }
    return g_real_set_cursor ? g_real_set_cursor(cursor) : true;
}

void detour_SDL_WarpMouseInWindow(void* window, float x, float y) {
    if (window) g_sdl_window = window;
    if (is_camera_capture_wanted()) {
        return;
    }
    if (g_real_warp_mouse) g_real_warp_mouse(window, x, y);
}

bool detour_SDL_WarpMouseGlobal(float x, float y) {
    if (is_camera_capture_wanted()) {
        return true;
    }
    return g_real_warp_mouse_global ? g_real_warp_mouse_global(x, y) : false;
}

bool filter_event(const Event* ev) {
    if (!ev || !g_mirv_input.camera_mode()) return false;
#ifndef HINAWW_UNIT_TEST
    if (is_console_visible()) {
        // Console is open: release any held camera keys and pass ALL input through!
        g_mirv_input.reset_keys();
        return false;
    }
#endif
    switch (ev->type) {
        case EVENT_KEY_DOWN: {
            bool consumed = g_mirv_input.on_sdl_key_event(true, ev->key.scancode, ev->key.key, ev->key.repeat);
            if (!g_mirv_input.camera_mode()) sync_mouse_capture(ev);
            return consumed;
        }
        case EVENT_KEY_UP:
            return g_mirv_input.on_sdl_key_event(false, ev->key.scancode, ev->key.key, false);
        case EVENT_MOUSE_MOTION: {
            if (g_ignore_first_motion) {
                g_ignore_first_motion = false;
                return true;
            }
            // Ignore synthetic motion echo produced by our own center warp (bounded budget so it never goes stale)
            if (g_expect_warp_budget > 0) {
                --g_expect_warp_budget;
                if (std::fabs(ev->motion.x - g_expect_warp_x) < 2.0f &&
                    std::fabs(ev->motion.y - g_expect_warp_y) < 2.0f) {
                    g_expect_warp_budget = 0;
                    g_expect_warp_x = -1.0f;
                    g_expect_warp_y = -1.0f;
                    return true;
                }
            }
            bool consumed = g_mirv_input.on_sdl_mouse_motion(ev->motion.xrel, ev->motion.yrel);
            // Zero-lag border safety net for XWayland/X11 when relative mode fails to pin the cursor:
            // Only warp if the logical cursor is ACTUALLY moving AND hits the outer 24px margin,
            // throttled to <= 20Hz so a 1000Hz-8000Hz mouse never floods X11/Wayland with warp round-trips.
            if (consumed && g_sdl_window && g_real_get_win_size && g_real_warp_mouse) {
                const float x = ev->motion.x;
                const float y = ev->motion.y;
                const bool pos_moved = (g_last_motion_x >= 0.0f) &&
                                       (std::fabs(x - g_last_motion_x) > 0.5f || std::fabs(y - g_last_motion_y) > 0.5f);
                g_last_motion_x = x;
                g_last_motion_y = y;

                if (pos_moved) {
                    int w = 0, h = 0;
                    if (g_real_get_win_size(g_sdl_window, &w, &h) && w > 64 && h > 64) {
                        const bool at_border = (x < 24.0f || x > static_cast<float>(w) - 24.0f ||
                                                y < 24.0f || y > static_cast<float>(h) - 24.0f);
                        if (at_border) {
                            auto now = std::chrono::steady_clock::now();
                            if (now - g_last_warp_tp >= std::chrono::milliseconds(50)) {
                                float cx = static_cast<float>(w / 2);
                                float cy = static_cast<float>(h / 2);
                                g_expect_warp_x = cx;
                                g_expect_warp_y = cy;
                                g_expect_warp_budget = 2;
                                g_last_warp_tp = now;
                                g_last_motion_x = cx;
                                g_last_motion_y = cy;
                                g_real_warp_mouse(g_sdl_window, cx, cy);
                            }
                        }
                    }
                }
            }
            return consumed;
        }
        case EVENT_MOUSE_BUTTON_DOWN:
            return g_mirv_input.on_sdl_mouse_button(true, ev->button.button);
        case EVENT_MOUSE_BUTTON_UP:
            return g_mirv_input.on_sdl_mouse_button(false, ev->button.button);
        case EVENT_MOUSE_WHEEL:
            return g_mirv_input.on_sdl_mouse_wheel(ev->wheel.y);
        default:
            return false;
    }
}

bool detour_SDL_PollEvent(Event* event) {
    auto orig = g_dlsym_poll_event ? g_dlsym_poll_event : g_hook_poll_event.trampoline<SdlPollEventFn>();
    if (!orig) return false;
    if (g_in_sdl_filter) return orig(event);
    g_in_sdl_filter = true;
    sync_mouse_capture();
    bool res = false;
    while (orig(event)) {
        if (event) {
            if (!g_sdl_window) sync_mouse_capture(event);
            if (filter_event(event)) continue;
        }
        res = true;
        break;
    }
    g_in_sdl_filter = false;
    return res;
}

int detour_SDL_PeepEvents(Event* events, int numevents, int action, uint32_t minType, uint32_t maxType) {
    auto orig = g_dlsym_peep_events ? g_dlsym_peep_events : g_hook_peep_events.trampoline<SdlPeepEventsFn>();
    if (!orig) return 0;
    if (g_in_sdl_filter) {
        return orig(events, numevents, action, minType, maxType);
    }

    g_in_sdl_filter = true;
    sync_mouse_capture();

    // action == 2 is SDL_GETEVENT. CS2's libinputsystem.so calls SDL_PeepEvents(&ev, 1, SDL_GETEVENT, ...)
    // and exits the frame's input loop as soon as it receives 0! Therefore we MUST keep draining filtered
    // camera events in a loop until either we have an unfiltered event to return OR the SDL queue is empty.
    if (action == 2 && events && numevents > 0 && g_mirv_input.camera_mode()) {
        int total_out = 0;
        while (total_out < numevents) {
            const int req = numevents - total_out;
            const int n = orig(events + total_out, req, action, minType, maxType);
            if (n <= 0) break;
            int kept = 0;
            for (int i = 0; i < n; ++i) {
                Event& ev = events[total_out + i];
                if (!g_sdl_window) sync_mouse_capture(&ev);
                if (!filter_event(&ev)) {
                    if (kept != i) events[total_out + kept] = ev;
                    ++kept;
                }
            }
            total_out += kept;
            if (!g_mirv_input.camera_mode()) {
                sync_mouse_capture();
                break;
            }
            if (n < req) break;
        }
        g_in_sdl_filter = false;
        return total_out;
    }

    int n = orig(events, numevents, action, minType, maxType);
    g_in_sdl_filter = false;
    return n;
}

} // namespace sdl3

void* sdl3_intercept_dlsym(const char* symbol, void* real_sym) {
    if (!symbol || !real_sym) return real_sym;
    if (std::strcmp(symbol, "SDL_PollEvent") == 0) {
        sdl3::g_dlsym_poll_event = reinterpret_cast<sdl3::SdlPollEventFn>(real_sym);
        console::log_info("Intercepted SDL_PollEvent via dlsym\n");
        return reinterpret_cast<void*>(&sdl3::detour_SDL_PollEvent);
    }
    if (std::strcmp(symbol, "SDL_PeepEvents") == 0) {
        sdl3::g_dlsym_peep_events = reinterpret_cast<sdl3::SdlPeepEventsFn>(real_sym);
        console::log_info("Intercepted SDL_PeepEvents via dlsym\n");
        return reinterpret_cast<void*>(&sdl3::detour_SDL_PeepEvents);
    }
    if (std::strcmp(symbol, "SDL_SetWindowRelativeMouseMode") == 0) {
        sdl3::g_real_set_rel_mouse = reinterpret_cast<sdl3::SdlSetRelMouseFn>(real_sym);
        return reinterpret_cast<void*>(&sdl3::detour_SDL_SetWindowRelativeMouseMode);
    }
    if (std::strcmp(symbol, "SDL_SetWindowMouseGrab") == 0) {
        sdl3::g_real_set_mouse_grab = reinterpret_cast<sdl3::SdlSetMouseGrabFn>(real_sym);
        return reinterpret_cast<void*>(&sdl3::detour_SDL_SetWindowMouseGrab);
    }
    if (std::strcmp(symbol, "SDL_SetWindowMouseRect") == 0) {
        sdl3::g_real_set_mouse_rect = reinterpret_cast<sdl3::SdlSetMouseRectFn>(real_sym);
        return reinterpret_cast<void*>(&sdl3::detour_SDL_SetWindowMouseRect);
    }
    if (std::strcmp(symbol, "SDL_ShowCursor") == 0) {
        sdl3::g_real_show_cursor = reinterpret_cast<sdl3::SdlShowCursorFn>(real_sym);
        return reinterpret_cast<void*>(&sdl3::detour_SDL_ShowCursor);
    }
    if (std::strcmp(symbol, "SDL_HideCursor") == 0) {
        sdl3::g_real_hide_cursor = reinterpret_cast<sdl3::SdlHideCursorFn>(real_sym);
        return reinterpret_cast<void*>(&sdl3::detour_SDL_HideCursor);
    }
    if (std::strcmp(symbol, "SDL_SetCursor") == 0) {
        sdl3::g_real_set_cursor = reinterpret_cast<sdl3::SdlSetCursorFn>(real_sym);
        return reinterpret_cast<void*>(&sdl3::detour_SDL_SetCursor);
    }
    if (std::strcmp(symbol, "SDL_WarpMouseInWindow") == 0) {
        sdl3::g_real_warp_mouse = reinterpret_cast<sdl3::SdlWarpMouseFn>(real_sym);
        return reinterpret_cast<void*>(&sdl3::detour_SDL_WarpMouseInWindow);
    }
    if (std::strcmp(symbol, "SDL_WarpMouseGlobal") == 0) {
        sdl3::g_real_warp_mouse_global = reinterpret_cast<sdl3::SdlWarpMouseGlobalFn>(real_sym);
        return reinterpret_cast<void*>(&sdl3::detour_SDL_WarpMouseGlobal);
    }
    if (std::strcmp(symbol, "SDL_CursorVisible") == 0) {
        sdl3::g_real_cursor_visible = reinterpret_cast<sdl3::SdlCursorVisibleFn>(real_sym);
        return real_sym;
    }
    if (std::strcmp(symbol, "SDL_GetKeyboardFocus") == 0) {
        sdl3::g_real_get_kbd_focus = reinterpret_cast<sdl3::SdlGetFocusFn>(real_sym);
        return real_sym;
    }
    return real_sym;
}

void hook_sdl3(void* sdl_handle) {
    if (!sdl_handle) return;
    // Resolve non-intercepted SDL3 window/cursor helpers directly from libSDL3.so.0
    if (!sdl3::g_real_get_kbd_focus)
        sdl3::g_real_get_kbd_focus = reinterpret_cast<sdl3::SdlGetFocusFn>(dlsym(sdl_handle, "SDL_GetKeyboardFocus"));
    if (!sdl3::g_real_get_mouse_focus)
        sdl3::g_real_get_mouse_focus = reinterpret_cast<sdl3::SdlGetFocusFn>(dlsym(sdl_handle, "SDL_GetMouseFocus"));
    if (!sdl3::g_real_get_window_from_id)
        sdl3::g_real_get_window_from_id = reinterpret_cast<sdl3::SdlGetWindowFromIdFn>(dlsym(sdl_handle, "SDL_GetWindowFromID"));
    if (!sdl3::g_real_get_rel_mouse)
        sdl3::g_real_get_rel_mouse = reinterpret_cast<sdl3::SdlGetRelMouseFn>(dlsym(sdl_handle, "SDL_GetWindowRelativeMouseMode"));
    if (!sdl3::g_real_get_mouse_grab)
        sdl3::g_real_get_mouse_grab = reinterpret_cast<sdl3::SdlGetMouseGrabFn>(dlsym(sdl_handle, "SDL_GetWindowMouseGrab"));
    if (!sdl3::g_real_cursor_visible)
        sdl3::g_real_cursor_visible = reinterpret_cast<sdl3::SdlCursorVisibleFn>(dlsym(sdl_handle, "SDL_CursorVisible"));
    if (!sdl3::g_real_get_win_size)
        sdl3::g_real_get_win_size = reinterpret_cast<sdl3::SdlGetWindowSizeFn>(dlsym(sdl_handle, "SDL_GetWindowSize"));
    if (!sdl3::g_real_set_hint)
        sdl3::g_real_set_hint = reinterpret_cast<sdl3::SdlSetHintFn>(dlsym(sdl_handle, "SDL_SetHint"));
    if (!sdl3::g_real_get_video_driver)
        sdl3::g_real_get_video_driver = reinterpret_cast<sdl3::SdlGetVideoDriverFn>(dlsym(sdl_handle, "SDL_GetCurrentVideoDriver"));
    // Trigger dlsym interception to also populate real pointers for cursor/relative mode if not yet loaded
    if (!sdl3::g_real_set_rel_mouse) (void)dlsym(sdl_handle, "SDL_SetWindowRelativeMouseMode");
    if (!sdl3::g_real_set_mouse_grab) (void)dlsym(sdl_handle, "SDL_SetWindowMouseGrab");
    if (!sdl3::g_real_set_mouse_rect) (void)dlsym(sdl_handle, "SDL_SetWindowMouseRect");
    if (!sdl3::g_real_show_cursor) (void)dlsym(sdl_handle, "SDL_ShowCursor");
    if (!sdl3::g_real_hide_cursor) (void)dlsym(sdl_handle, "SDL_HideCursor");
    if (!sdl3::g_real_set_cursor) (void)dlsym(sdl_handle, "SDL_SetCursor");
    if (!sdl3::g_real_warp_mouse) (void)dlsym(sdl_handle, "SDL_WarpMouseInWindow");
    if (!sdl3::g_real_warp_mouse_global) (void)dlsym(sdl_handle, "SDL_WarpMouseGlobal");

    // Prefer dlsym interception (CS2 loads SDL_PollEvent/SDL_PeepEvents via Plat_LoadSDL -> dlsym).
    // Only install inline hooks if not already intercepted via dlsym.
    if (!sdl3::g_dlsym_poll_event && !sdl3::g_hook_poll_event.is_installed()) {
        if (void* fn = dlsym(sdl_handle, "SDL_PollEvent")) {
            if (fn != reinterpret_cast<void*>(&sdl3::detour_SDL_PollEvent)) {
                if (sdl3::g_hook_poll_event.install(fn, reinterpret_cast<void*>(&sdl3::detour_SDL_PollEvent))) {
                    console::log_info("Hooked SDL_PollEvent inline @ %p\n", fn);
                }
            }
        }
    }
    if (!sdl3::g_dlsym_peep_events && !sdl3::g_hook_peep_events.is_installed()) {
        if (void* fn = dlsym(sdl_handle, "SDL_PeepEvents")) {
            if (fn != reinterpret_cast<void*>(&sdl3::detour_SDL_PeepEvents)) {
                if (sdl3::g_hook_peep_events.install(fn, reinterpret_cast<void*>(&sdl3::detour_SDL_PeepEvents))) {
                    console::log_info("Hooked SDL_PeepEvents inline @ %p\n", fn);
                }
            }
        }
    }
}

// ===========================================================================
// MirvInput methods
// ===========================================================================
void MirvInput::set_camera_mode(bool enable) {
    camera_mode_ = enable;
    if (enable) {
        cam_initialized_ = false;
        reset_keys();
    } else {
        reset_keys();
    }
}

void MirvInput::reset_keys() {
    forward_ = backward_ = left_ = right_ = up_ = down_ = 0.0;
    pitch_pos_ = pitch_neg_ = yaw_pos_ = yaw_neg_ = roll_pos_ = roll_neg_ = 0.0;
    fov_pos_ = fov_neg_ = 0.0;
    mouse_dx_ = mouse_dy_ = mouse_wheel_ = 0.0;
    lmb_down_ = rmb_down_ = false;
}

void MirvInput::speed_increase() {
    cam_speed_ *= speed_basis;
    if (cam_speed_ > 256.0) cam_speed_ = 256.0;
}

void MirvInput::speed_decrease() {
    cam_speed_ /= speed_basis;
    if (cam_speed_ < 1.0 / 256.0) cam_speed_ = 1.0 / 256.0;
}

bool MirvInput::on_sdl_key_event(bool down, uint32_t sc, uint32_t /*key*/, bool /*repeat*/) {
    if (!camera_mode_) return false;
    switch (sc) {
        case sdl3::SC_ESCAPE:
            if (down) set_camera_mode(false);
            return true;
        case sdl3::SC_HOME:
        case sdl3::SC_KP_5:
            if (down) { reset_view_ = true; cam_speed_ = 1.0; }
            return true;
        case sdl3::SC_KP_PLUS:
        case sdl3::SC_EQUALS:
            if (down) speed_increase();
            return true;
        case sdl3::SC_KP_MINUS:
        case sdl3::SC_MINUS:
            if (down) speed_decrease();
            return true;
        case sdl3::SC_W:
        case sdl3::SC_KP_8:
            forward_ = down ? kbd_sens * kbd_forward_speed : 0.0;
            return true;
        case sdl3::SC_S:
        case sdl3::SC_KP_2:
            backward_ = down ? kbd_sens * kbd_backward_speed : 0.0;
            return true;
        case sdl3::SC_A:
        case sdl3::SC_KP_4:
            left_ = down ? kbd_sens * kbd_left_speed : 0.0;
            return true;
        case sdl3::SC_D:
        case sdl3::SC_KP_6:
            right_ = down ? kbd_sens * kbd_right_speed : 0.0;
            return true;
        case sdl3::SC_R:
        case sdl3::SC_KP_9:
            up_ = down ? kbd_sens * kbd_up_speed : 0.0;
            return true;
        case sdl3::SC_F:
        case sdl3::SC_KP_3:
            down_ = down ? kbd_sens * kbd_down_speed : 0.0;
            return true;
        case sdl3::SC_PAGEDOWN:
        case sdl3::SC_KP_1:
            fov_pos_ = down ? kbd_sens * kbd_fov_pos_speed : 0.0;
            return true;
        case sdl3::SC_PAGEUP:
        case sdl3::SC_KP_7:
            fov_neg_ = down ? kbd_sens * kbd_fov_neg_speed : 0.0;
            return true;
        case sdl3::SC_X:
        case sdl3::SC_KP_PERIOD:
            roll_pos_ = down ? kbd_sens * kbd_roll_pos_speed : 0.0;
            return true;
        case sdl3::SC_Z:
        case sdl3::SC_KP_0:
            roll_neg_ = down ? kbd_sens * kbd_roll_neg_speed : 0.0;
            return true;
        case sdl3::SC_DOWN:
            pitch_pos_ = down ? kbd_sens * kbd_pitch_pos_speed : 0.0;
            return true;
        case sdl3::SC_UP:
            pitch_neg_ = down ? kbd_sens * kbd_pitch_neg_speed : 0.0;
            return true;
        case sdl3::SC_LEFT:
            yaw_pos_ = down ? kbd_sens * kbd_yaw_pos_speed : 0.0;
            return true;
        case sdl3::SC_RIGHT:
            yaw_neg_ = down ? kbd_sens * kbd_yaw_neg_speed : 0.0;
            return true;
        default:
            return false;
    }
}

bool MirvInput::on_sdl_mouse_motion(float xrel, float yrel) {
    if (!camera_mode_ || !mouse_move_enabled) return false;
    mouse_dx_ += static_cast<double>(xrel);
    mouse_dy_ += static_cast<double>(yrel);
    return true;
}

bool MirvInput::on_sdl_mouse_button(bool down, uint8_t button) {
    if (!camera_mode_ || !mouse_move_enabled) return false;
    if (button == 1) { lmb_down_ = down; return true; }
    if (button == 3) { rmb_down_ = down; return true; }
    return false;
}

bool MirvInput::on_sdl_mouse_wheel(float y) {
    if (!camera_mode_ || !mouse_move_enabled) return false;
    mouse_wheel_ += static_cast<double>(y);
    return true;
}

bool MirvInput::apply_camera_override(double dt, CameraState& cam) {
    if (!camera_mode_) return false;

    if (!cam_initialized_ || reset_view_) {
        cx_ = cam.x; cy_ = cam.y; cz_ = cam.z;
        cpitch_ = cam.pitch; cyaw_ = cam.yaw; croll_ = cam.roll;
        cfov_ = cam.fov;
        cam_initialized_ = true;
        reset_view_ = false;
    }

    if (has_tx_) { cx_ = tx_; has_tx_ = false; }
    if (has_ty_) { cy_ = ty_; has_ty_ = false; }
    if (has_tz_) { cz_ = tz_; has_tz_ = false; }
    if (has_rx_) { cpitch_ = rx_; has_rx_ = false; }
    if (has_ry_) { cyaw_ = ry_; has_ry_ = false; }
    if (has_rz_) { croll_ = rz_; has_rz_ = false; }
    if (has_fov_) { cfov_ = fov_; has_fov_ = false; }

    dt = std::clamp(dt, 0.0, 0.25);

    double d_pitch = cam_speed_ * (pitch_pos_ - pitch_neg_) * dt + mouse_dy_ * mouse_sens * (mouse_pitch_speed / 180.0);
    double d_yaw = cam_speed_ * (yaw_pos_ - yaw_neg_) * dt - mouse_dx_ * mouse_sens * (mouse_yaw_speed / 180.0);
    double d_roll = cam_speed_ * (roll_pos_ - roll_neg_) * dt;
    double d_fov = cam_speed_ * (fov_pos_ - fov_neg_) * dt - mouse_wheel_ * 2.0;

    mouse_dx_ = mouse_dy_ = mouse_wheel_ = 0.0;

    cpitch_ = std::clamp(cpitch_ + d_pitch, -89.9, 89.9);
    cyaw_ = math::angle_mod_deg(cyaw_ + d_yaw);
    croll_ = math::angle_mod_deg(croll_ + d_roll);
    cfov_ = std::clamp(cfov_ + d_fov, 1.0, 179.0);

    double fwd[3], right[3], up[3];
    math::make_vectors(croll_, cpitch_, cyaw_, fwd, right, up);

    double d_fwd = cam_speed_ * (forward_ - backward_) * dt;
    double d_left = cam_speed_ * (left_ - right_) * dt;
    double d_up = cam_speed_ * (up_ - down_) * dt;

    cx_ += fwd[0] * d_fwd - right[0] * d_left + up[0] * d_up;
    cy_ += fwd[1] * d_fwd - right[1] * d_left + up[1] * d_up;
    cz_ += fwd[2] * d_fwd - right[2] * d_left + up[2] * d_up;

    cam.x = cx_; cam.y = cy_; cam.z = cz_;
    cam.pitch = cpitch_; cam.yaw = cyaw_; cam.roll = croll_;
    cam.fov = cfov_;
    return true;
}

void MirvInput::mem_store(const std::string& name, const CameraState& cam) {
    SavedState s;
    s.origin[0] = cam.x; s.origin[1] = cam.y; s.origin[2] = cam.z;
    s.angles[0] = cam.pitch; s.angles[1] = cam.yaw; s.angles[2] = cam.roll;
    s.fov = cam.fov;
    std::lock_guard<std::mutex> lk(mem_mutex_);
    mem_[name] = s;
}

bool MirvInput::mem_use(const std::string& name, bool use_origin, bool use_angles, bool use_fov) {
    SavedState s{};
    {
        std::lock_guard<std::mutex> lk(mem_mutex_);
        auto it = mem_.find(name);
        if (it == mem_.end()) return false;
        s = it->second;
    }
    if (use_origin) { set_tx(s.origin[0]); set_ty(s.origin[1]); set_tz(s.origin[2]); }
    if (use_angles) { set_rx(s.angles[0]); set_ry(s.angles[1]); set_rz(s.angles[2]); }
    if (use_fov) { set_fov(s.fov); }
    return true;
}

bool MirvInput::mem_remove(const std::string& name) {
    std::lock_guard<std::mutex> lk(mem_mutex_);
    return mem_.erase(name) > 0;
}

void MirvInput::mem_print() const {
    std::map<std::string, SavedState> snapshot;
    {
        std::lock_guard<std::mutex> lk(mem_mutex_);
        snapshot = mem_;
    }
    console::message("name: x y z | xRoll yPitch zYaw | fov\n");
    for (const auto& kv : snapshot) {
        const SavedState& s = kv.second;
        console::message("%s: %f %f %f | %f %f %f | %f\n",
                         kv.first.c_str(),
                         s.origin[0], s.origin[1], s.origin[2],
                         s.angles[2], s.angles[0], s.angles[1],
                         s.fov);
    }
}

bool MirvInput::mem_save(const std::string& path) const {
    std::map<std::string, SavedState> snapshot;
    {
        std::lock_guard<std::mutex> lk(mem_mutex_);
        snapshot = mem_;
    }
    XmlNode root;
    root.tag = "mirvInput";
    XmlNode states;
    states.tag = "states";
    char buf[64];
    auto fmt = [&](double v) { std::snprintf(buf, sizeof(buf), "%f", v); return std::string(buf); };
    for (const auto& kv : snapshot) {
        XmlNode n;
        n.tag = "s";
        n.attrs.emplace_back("name", kv.first);
        n.attrs.emplace_back("x", fmt(kv.second.origin[0]));
        n.attrs.emplace_back("y", fmt(kv.second.origin[1]));
        n.attrs.emplace_back("z", fmt(kv.second.origin[2]));
        n.attrs.emplace_back("rx", fmt(kv.second.angles[2]));
        n.attrs.emplace_back("ry", fmt(kv.second.angles[0]));
        n.attrs.emplace_back("rz", fmt(kv.second.angles[1]));
        n.attrs.emplace_back("fov", fmt(kv.second.fov));
        states.children.push_back(std::move(n));
    }
    root.children.push_back(std::move(states));

    std::string dir = parent_directory(path);
    if (!dir.empty()) ensure_directories(dir);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << xml_serialize(root);
    return ofs.good();
}

bool MirvInput::mem_load(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    XmlNode root;
    if (!xml_parse(oss.str(), root) || root.tag != "mirvInput") return false;
    const XmlNode* states = root.find_child("states");
    if (!states) return false;
    std::lock_guard<std::mutex> lk(mem_mutex_);
    for (const auto& n : states->children) {
        if (n.tag != "s") continue;
        auto* name = n.find_attr("name");
        if (!name) continue;
        SavedState s;
        if (auto* a = n.find_attr("x")) s.origin[0] = std::atof(a->c_str());
        if (auto* a = n.find_attr("y")) s.origin[1] = std::atof(a->c_str());
        if (auto* a = n.find_attr("z")) s.origin[2] = std::atof(a->c_str());
        if (auto* a = n.find_attr("ry")) s.angles[0] = std::atof(a->c_str());
        if (auto* a = n.find_attr("rz")) s.angles[1] = std::atof(a->c_str());
        if (auto* a = n.find_attr("rx")) s.angles[2] = std::atof(a->c_str());
        if (auto* a = n.find_attr("fov")) s.fov = std::atof(a->c_str());
        mem_[*name] = s;
    }
    return true;
}

std::vector<std::string> MirvInput::mem_list_names() const {
    std::lock_guard<std::mutex> lk(mem_mutex_);
    std::vector<std::string> names;
    names.reserve(mem_.size());
    for (const auto& kv : mem_) {
        names.push_back(kv.first);
    }
    return names;
}

// ---------------------------------------------------------------------------
// mirv_input console command (1-to-1 with HLAE)
// ---------------------------------------------------------------------------
HINAWW_CON_COMMAND(mirv_input, "Free camera input mode and saved camera states") {
    int argc = args.argc();
    const char* cmd0 = args.argv(0);
    if (argc >= 2) {
        const char* cmd1 = args.argv(1);
        if (iequals(cmd1, "camera")) {
            g_mirv_input.set_camera_mode(true);
            return;
        } else if (iequals(cmd1, "end")) {
            g_mirv_input.set_camera_mode(false);
            return;
        } else if (iequals(cmd1, "position") && argc >= 5) {
            if (std::strcmp(args.argv(2), "*") != 0) g_mirv_input.set_tx(std::atof(args.argv(2)));
            if (std::strcmp(args.argv(3), "*") != 0) g_mirv_input.set_ty(std::atof(args.argv(3)));
            if (std::strcmp(args.argv(4), "*") != 0) g_mirv_input.set_tz(std::atof(args.argv(4)));
            return;
        } else if (iequals(cmd1, "angles") && argc >= 5) {
            if (std::strcmp(args.argv(2), "*") != 0) g_mirv_input.set_rx(std::atof(args.argv(2)));
            if (std::strcmp(args.argv(3), "*") != 0) g_mirv_input.set_ry(std::atof(args.argv(3)));
            if (std::strcmp(args.argv(4), "*") != 0) g_mirv_input.set_rz(std::atof(args.argv(4)));
            return;
        } else if (iequals(cmd1, "fov") && argc >= 3) {
            g_mirv_input.set_fov(std::atof(args.argv(2)));
            return;
        } else if (iequals(cmd1, "cfg")) {
            if (argc >= 3) {
                const char* key = args.argv(2);
                if (iequals(key, "kSens") && argc >= 4) { g_mirv_input.kbd_sens = std::atof(args.argv(3)); return; }
                if (iequals(key, "mSens") && argc >= 4) { g_mirv_input.mouse_sens = std::atof(args.argv(3)); return; }
                if (iequals(key, "kMoveSpeed") && argc >= 4) {
                    double v = std::atof(args.argv(3));
                    g_mirv_input.kbd_forward_speed = g_mirv_input.kbd_backward_speed =
                        g_mirv_input.kbd_left_speed = g_mirv_input.kbd_right_speed =
                        g_mirv_input.kbd_up_speed = g_mirv_input.kbd_down_speed = v;
                    return;
                }
                if (iequals(key, "mMove") && argc >= 4) { g_mirv_input.mouse_move_enabled = std::atoi(args.argv(3)) != 0; return; }
                if (iequals(key, "speedBasis") && argc >= 4) { g_mirv_input.speed_basis = std::atof(args.argv(3)); return; }
            }
            console::message(
                "%s cfg kSens <f> (current: %f)\n"
                "%s cfg mSens <f> (current: %f)\n"
                "%s cfg kMoveSpeed <f> (current: %f)\n"
                "%s cfg mMove 0|1 (current: %d)\n"
                "%s cfg speedBasis <f> (current: %f)\n",
                cmd0, g_mirv_input.kbd_sens,
                cmd0, g_mirv_input.mouse_sens,
                cmd0, g_mirv_input.kbd_forward_speed,
                cmd0, g_mirv_input.mouse_move_enabled ? 1 : 0,
                cmd0, g_mirv_input.speed_basis);
            return;
        } else if (iequals(cmd1, "mem")) {
            if (argc >= 3) {
                const char* m = args.argv(2);
                if (iequals(m, "store") && argc >= 4) {
                    g_mirv_input.mem_store(args.argv(3), g_last_camera);
                    return;
                } else if (iequals(m, "use") && argc >= 4) {
                    bool uo = false, ua = false, uf = false;
                    for (int i = 4; i < argc; ++i) {
                        if (iequals(args.argv(i), "origin")) uo = true;
                        if (iequals(args.argv(i), "angles")) ua = true;
                        if (iequals(args.argv(i), "fov")) uf = true;
                    }
                    if (!(uo || ua || uf)) uo = ua = uf = true;
                    if (!g_mirv_input.mem_use(args.argv(3), uo, ua, uf)) {
                        console::message("Error: There is no state with name %s.\n", args.argv(3));
                    }
                    return;
                } else if (iequals(m, "remove") && argc >= 4) {
                    if (!g_mirv_input.mem_remove(args.argv(3))) {
                        console::message("Error: There is no state with name %s.\n", args.argv(3));
                    }
                    return;
                } else if (iequals(m, "print")) {
                    g_mirv_input.mem_print();
                    return;
                } else if (iequals(m, "clear")) {
                    g_mirv_input.mem_clear();
                    return;
                } else if (iequals(m, "save") && argc >= 4) {
                    console::message("Saving: %s.\n", g_mirv_input.mem_save(args.argv(3)) ? "OK" : "ERROR");
                    return;
                } else if (iequals(m, "load") && argc >= 4) {
                    console::message("Loading: %s.\n", g_mirv_input.mem_load(args.argv(3)) ? "OK" : "ERROR");
                    return;
                }
            }
            console::message(
                "%s mem store <name>\n"
                "%s mem use <name> [origin] [angles] [fov]\n"
                "%s mem remove <name>\n"
                "%s mem print\n"
                "%s mem clear\n"
                "%s mem save <fileName>\n"
                "%s mem load <fileName>\n",
                cmd0, cmd0, cmd0, cmd0, cmd0, cmd0, cmd0);
            return;
        }
    }

    console::message(
        "%s camera - Enter camera control mode (WASD/RF move, mouse look, Z/X roll, PgUp/PgDn FOV, +/- speed, Home reset, Esc exit).\n"
        "%s end - Exit camera control mode.\n"
        "%s position <x|*> <y|*> <z|*> - Set camera position.\n"
        "%s angles <pitch|*> <yaw|*> <roll|*> - Set camera angles.\n"
        "%s fov <f> - Set camera FOV.\n"
        "%s cfg [...] - Configure speeds & sensitivities.\n"
        "%s mem [...] - Store / recall / save / load camera states.\n",
        cmd0, cmd0, cmd0, cmd0, cmd0, cmd0, cmd0);
}

HINAWW_CON_COMMAND_COMPLETER(mirv_input) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1,
            {"camera", "end", "position", "angles", "fov", "cfg", "mem"},
            out_suggestions);
        return;
    }

    const char* cmd1 = args.argv(1);
    if (iequals(cmd1, "cfg")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2,
                {"kSens", "mSens", "kMoveSpeed", "mMove", "speedBasis"},
                out_suggestions);
        } else if (ctx.active_arg == 3 && iequals(args.argv(2), "mMove")) {
            console::suggest_candidates(ctx, 3, {"0", "1"}, out_suggestions);
        }
    } else if (iequals(cmd1, "mem")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2,
                {"store", "use", "remove", "print", "clear", "save", "load"},
                out_suggestions);
            return;
        }
        const char* cmd2 = args.argv(2);
        if (ctx.active_arg == 3 && (iequals(cmd2, "use") || iequals(cmd2, "remove"))) {
            console::suggest_candidates(ctx, 3, g_mirv_input.mem_list_names(), out_suggestions);
        } else if (ctx.active_arg >= 4 && ctx.active_arg <= 6 && iequals(cmd2, "use")) {
            std::vector<std::string> remaining;
            for (const char* flag : {"origin", "angles", "fov"}) {
                bool used = false;
                for (int i = 4; i < ctx.active_arg && i < args.argc(); ++i) {
                    if (iequals(args.argv(i), flag)) { used = true; break; }
                }
                if (!used) remaining.emplace_back(flag);
            }
            console::suggest_candidates(ctx, ctx.active_arg, remaining, out_suggestions);
        }
    }
}

} // namespace hinaww
