#pragma once

#include <memory>
#include <string>
#include <vector>

namespace hinaww {

class SceneActionFilterList;
class RecordingSetting;

enum class StreamCaptureType {
    Normal = 0,
    Depth24 = 1,
    Depth24ZIP = 2,
    DepthF = 3,
    DepthFZIP = 4,
    DepthRgb = 5,
    Alpha = 6,
};

enum class StreamCapturePoint {
    Normal = 0,      // before present (full frame incl. UI)
    BeforeUi = 1,    // before Panorama HUD/UI
};

enum class StreamDepthMode {
    Inverse = 0,
    Linear = 1,
    LogE = 2,
    PyramidalLinear = 3,
    PyramidalLogE = 4,
};

enum class StreamDepthChannels {
    Gray = 0,
    Rgb = 1,
    Dithered = 2,
};

enum class StreamObjectAction {
    Draw = 0,
    NoDraw = 1,
    ZOnly = 2,
};

struct ClearColorSetting {
    bool enabled = false;
    float rgba[4] = {0.0f, 1.0f, 0.0f, 1.0f};
};

// 1-to-1 parity with AfxHookSource2/StreamSettings.h
struct RenderPassSettings {
    StreamObjectAction view_model_action = StreamObjectAction::Draw;
    StreamObjectAction particles_action = StreamObjectAction::Draw;
    StreamObjectAction first_person_legs_action = StreamObjectAction::Draw;
    StreamObjectAction shells_action = StreamObjectAction::Draw;
    StreamObjectAction weapons_action = StreamObjectAction::Draw;
    StreamObjectAction players_action = StreamObjectAction::Draw;
    StreamObjectAction world_action = StreamObjectAction::Draw;
    StreamObjectAction sky_action = StreamObjectAction::Draw;
    StreamObjectAction smoke_action = StreamObjectAction::Draw;
    StreamObjectAction overlays_action = StreamObjectAction::Draw;
    StreamObjectAction scope_action = StreamObjectAction::Draw;

    // Convenience bool mirrors for coarse filter checks
    bool do_view_models = true;
    bool do_player_models = true;
    bool do_weapons = true;
    bool do_world = true;
    bool do_sky = true;
    bool do_particles = true;
    bool do_decals = true;
    bool do_smoke_volumes = true;
    bool do_post_processing = true;
    bool do_bloom_and_tonemapping = true;
    bool do_hud = true;
    bool do_scope = true;
    bool do_campath_draw = false;

    ClearColorSetting clear;
    ClearColorSetting clear_before_ui;
    std::shared_ptr<const SceneActionFilterList> action_filter;

    void sync_flags_from_actions() {
        do_view_models = (view_model_action != StreamObjectAction::NoDraw);
        do_particles = (particles_action != StreamObjectAction::NoDraw);
        do_weapons = (weapons_action != StreamObjectAction::NoDraw);
        do_player_models = (players_action != StreamObjectAction::NoDraw);
        do_world = (world_action != StreamObjectAction::NoDraw);
        do_sky = (sky_action != StreamObjectAction::NoDraw);
        do_smoke_volumes = (smoke_action != StreamObjectAction::NoDraw);
        do_decals = (overlays_action != StreamObjectAction::NoDraw);
        do_scope = (scope_action != StreamObjectAction::NoDraw);
    }

    bool is_default_pass() const {
        return view_model_action == StreamObjectAction::Draw &&
               particles_action == StreamObjectAction::Draw &&
               first_person_legs_action == StreamObjectAction::Draw &&
               shells_action == StreamObjectAction::Draw &&
               weapons_action == StreamObjectAction::Draw &&
               players_action == StreamObjectAction::Draw &&
               world_action == StreamObjectAction::Draw &&
               sky_action == StreamObjectAction::Draw &&
               smoke_action == StreamObjectAction::Draw &&
               overlays_action == StreamObjectAction::Draw &&
               scope_action == StreamObjectAction::Draw &&
               !clear.enabled && !clear_before_ui.enabled &&
               !action_filter;
    }
};

struct StreamSettings {
    std::string name;
    bool record = true;
    StreamCapturePoint capture_point = StreamCapturePoint::Normal;
    StreamCaptureType capture_type = StreamCaptureType::Normal;

    // Depth parameters (exact HLAE defaults)
    StreamDepthMode depth_mode = StreamDepthMode::Inverse;
    StreamDepthChannels depth_channels = StreamDepthChannels::Gray;
    float depth_val = 7.0f;
    float depth_val_max = 2100.0f;
    bool depth_composite_smoke = true;
    bool auto_force_full_res_smoke = true;

    std::vector<std::string> before_commands;
    std::vector<std::string> after_commands;

    RenderPassSettings pass;
    std::shared_ptr<RecordingSetting> recording_settings;

    bool is_depth() const {
        return capture_type == StreamCaptureType::Depth24 ||
               capture_type == StreamCaptureType::Depth24ZIP ||
               capture_type == StreamCaptureType::DepthF ||
               capture_type == StreamCaptureType::DepthFZIP ||
               capture_type == StreamCaptureType::DepthRgb;
    }

    bool is_exr_depth() const {
        return capture_type == StreamCaptureType::Depth24 ||
               capture_type == StreamCaptureType::Depth24ZIP ||
               capture_type == StreamCaptureType::DepthF ||
               capture_type == StreamCaptureType::DepthFZIP;
    }
};

} // namespace hinaww
