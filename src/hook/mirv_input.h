#pragma once

#include "hook/mirv_campath.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace hinaww {

// ---------------------------------------------------------------------------
// MirvInput — 1-to-1 parity with HLAE mirv_input (adapted natively for SDL3)
// ---------------------------------------------------------------------------
class MirvInput {
public:
    struct SavedState {
        double origin[3] = {};
        double angles[3] = {}; // pitch, yaw, roll
        double fov = 90.0;
    };

    bool camera_mode() const { return camera_mode_; }
    void set_camera_mode(bool enable);
    void reset_keys();

    // Called from SDL3 hooks when events arrive (returns true if event should be consumed)
    bool on_sdl_key_event(bool down, uint32_t scancode, uint32_t keycode, bool repeat);
    bool on_sdl_mouse_motion(float xrel, float yrel);
    bool on_sdl_mouse_button(bool down, uint8_t button);
    bool on_sdl_mouse_wheel(float y);

    // Called each frame before view setup to apply free-camera movement if active
    bool apply_camera_override(double dt, CameraState& in_out_cam);

    // Direct position/angles/fov setters (mirv_input position / angles / fov)
    void set_tx(double v) { tx_ = v; has_tx_ = true; }
    void set_ty(double v) { ty_ = v; has_ty_ = true; }
    void set_tz(double v) { tz_ = v; has_tz_ = true; }
    void set_rx(double v) { rx_ = v; has_rx_ = true; }
    void set_ry(double v) { ry_ = v; has_ry_ = true; }
    void set_rz(double v) { rz_ = v; has_rz_ = true; }
    void set_fov(double v) { fov_ = v; has_fov_ = true; }

    // Mem sub-feature (mirv_input mem ...)
    void mem_store(const std::string& name, const CameraState& cam);
    bool mem_use(const std::string& name, bool use_origin, bool use_angles, bool use_fov);
    bool mem_remove(const std::string& name);
    void mem_print() const;
    void mem_clear() {
        std::lock_guard<std::mutex> lk(mem_mutex_);
        mem_.clear();
    }
    bool mem_save(const std::string& path) const;
    bool mem_load(const std::string& path);
    std::vector<std::string> mem_list_names() const;

    // Config accessors
    double kbd_sens = 1.0;
    double mouse_sens = 0.1;
    double speed_basis = 2.0;
    double kbd_forward_speed = 320.0;
    double kbd_backward_speed = 320.0;
    double kbd_left_speed = 320.0;
    double kbd_right_speed = 320.0;
    double kbd_up_speed = 320.0;
    double kbd_down_speed = 320.0;
    double kbd_pitch_pos_speed = 180.0;
    double kbd_pitch_neg_speed = 180.0;
    double kbd_yaw_pos_speed = 180.0;
    double kbd_yaw_neg_speed = 180.0;
    double kbd_roll_pos_speed = 180.0;
    double kbd_roll_neg_speed = 180.0;
    double kbd_fov_pos_speed = 10.0;
    double kbd_fov_neg_speed = 10.0;
    double mouse_yaw_speed = 180.0;
    double mouse_pitch_speed = 180.0;
    double mouse_fov_pos_speed = 45.0;
    double mouse_fov_neg_speed = 45.0;
    bool mouse_move_enabled = true;

private:
    void speed_increase();
    void speed_decrease();

    bool camera_mode_ = false;
    bool cam_initialized_ = false;
    bool reset_view_ = false;
    double cam_speed_ = 1.0;

    // Live camera state while in camera mode
    double cx_ = 0.0, cy_ = 0.0, cz_ = 0.0;
    double cpitch_ = 0.0, cyaw_ = 0.0, croll_ = 0.0;
    double cfov_ = 90.0;

    // Explicit teleport/set overrides
    bool has_tx_ = false, has_ty_ = false, has_tz_ = false;
    bool has_rx_ = false, has_ry_ = false, has_rz_ = false;
    bool has_fov_ = false;
    double tx_ = 0.0, ty_ = 0.0, tz_ = 0.0;
    double rx_ = 0.0, ry_ = 0.0, rz_ = 0.0;
    double fov_ = 90.0;

    // Held key velocities
    double forward_ = 0.0, backward_ = 0.0;
    double left_ = 0.0, right_ = 0.0;
    double up_ = 0.0, down_ = 0.0;
    double pitch_pos_ = 0.0, pitch_neg_ = 0.0;
    double yaw_pos_ = 0.0, yaw_neg_ = 0.0;
    double roll_pos_ = 0.0, roll_neg_ = 0.0;
    double fov_pos_ = 0.0, fov_neg_ = 0.0;

    // Accumulated mouse deltas
    double mouse_dx_ = 0.0;
    double mouse_dy_ = 0.0;
    double mouse_wheel_ = 0.0;
    bool lmb_down_ = false;
    bool rmb_down_ = false;

    mutable std::mutex mem_mutex_;
    std::map<std::string, SavedState> mem_;
};

extern MirvInput g_mirv_input;

// Hook SDL3 functions (via dlsym interposition or inline fallback)
void hook_sdl3(void* sdl_handle);
void* sdl3_intercept_dlsym(const char* symbol, void* real_sym);

// Console visibility helper (implemented in main.cpp using CGameUIService::Con_IsVisible)
bool is_console_visible();

} // namespace hinaww
