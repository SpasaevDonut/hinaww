#pragma once

#include "hook/math_campath.h"

namespace hinaww {

struct CameraState {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
    double pitch = 0.0;
    double yaw = 0.0;
    double roll = 0.0;
    double fov = 90.0;         // 4:3 base FOV (1-to-1 with HLAE)
    double aspect_ratio = 0.0; // CS2 CViewSetup::m_flAspectRatio (0 => width / height)
    int width = 1920;
    int height = 1080;
    float near_z = 7.0f;
    float far_z = 28000.0f;
    bool has_w2s = false;
    double w2s[4][4] = {};     // Exact CS2 WorldToScreenMatrix from CViewRender::MakeMatrices
    bool has_proj = false;
    double proj[4][4] = {};    // Exact CS2 ProjectionMatrix from CViewRender::MakeMatrices
};

struct CampathDrawSettings {
    bool enabled = false;
    bool key_axis = false;
    bool key_cam = false;
    float key_index = 24.0f;
};

// Global active campath + draw settings + last camera state
extern CamPath g_campath;
extern CampathDrawSettings g_campath_draw;
extern CameraState g_last_camera;
extern double g_test_time_override;
extern bool g_use_test_time;

// Evaluate campath override for the current frame (returns true if camera was overridden).
// Follows HLAE's exact rules (enabled, can_eval, time - offset in [lower, upper] or hold=1).
bool campath_eval_override(double time, CameraState& in_out_cam);

// Save a copy of current campath to XML (used by `mirv_streams record campath`).
bool campath_save_copy(const std::string& file_path);

} // namespace hinaww
