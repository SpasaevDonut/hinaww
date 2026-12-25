#include "hook/mirv_commands.h"

#include "common/config.h"
#include "common/string_tools.h"
#include "hook/addresses.h"
#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "hook/ffmpeg_stream.h"
#include "hook/linux_hooks.h"
#include "hook/mirv_campath.h"
#include "hook/mirv_camio.h"
#include "hook/mirv_cmd.h"
#include "hook/mirv_input.h"
#include "hook/mirv_time.h"
#include "hook/vulkan_streams.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <string>
#include <vector>

namespace hinaww {

extern cs2::EngineClientWrap g_engine_client;
extern cs2::GameUIServiceWrap g_game_ui_service;

namespace {

// ---------------------------------------------------------------------------
// mirv_fov state (1-to-1 with HLAE)
// ---------------------------------------------------------------------------
struct MirvFovState {
    bool enabled = false;
    double fov = 90.0;
    bool handle_zoom = false;
    double min_unzoomed_fov = 90.0;
    double last_game_fov = 90.0;
};
MirvFovState g_fov;

// ---------------------------------------------------------------------------
// mirv_fix state
// ---------------------------------------------------------------------------
struct MirvFixState {
    bool demo_clock = false;
    bool time_enabled = false;
    double time_factor = 1.0;
    double time_framerate = 0.0;
    bool force_cl_interp_ratio = false;
    bool voice_ui = false;
};
MirvFixState g_fix;

InlineHook g_advance_time_hook;
using AdvanceTimeFn = void (*)(void* self, double now, double elapsed, double delta, void* output);

void hooked_advance_time(void* self, double now, double elapsed, double delta, void* output) {
    auto orig = g_advance_time_hook.trampoline<AdvanceTimeFn>();
    if (!orig) return;

    if (g_fix.time_enabled) {
        if (g_fix.time_framerate > 0.0) {
            delta = 1.0 / g_fix.time_framerate;
        } else {
            delta *= g_fix.time_factor;
        }
    }

    if (g_fix.demo_clock && self && g_engine_client) {
        if (void* df = g_engine_client.get_demo_file()) {
            cs2::DemoPlayerWrap dp(df);
            if (dp.is_playing_demo() && dp.is_demo_paused()) {
                auto* raw = reinterpret_cast<uint8_t*>(self);
                auto& remainder = *reinterpret_cast<double*>(raw + cs2::offsets::AdvanceTime_Remainder);
                const float interval = *reinterpret_cast<const float*>(raw + cs2::offsets::AdvanceTime_TickInterval);
                const int mode = *reinterpret_cast<const int*>(raw + cs2::offsets::AdvanceTime_Mode);
                if (interval == g_mirv_time.interval_per_tick_get() && (mode == 0 || mode == 3) &&
                    std::isfinite(remainder) && remainder >= 0.0 && remainder < interval) {
                    remainder = 0.0;
                }
            }
        }
    }
    orig(self, now, elapsed, delta, output);
}

// ---------------------------------------------------------------------------
// mirv_noflash state
// ---------------------------------------------------------------------------
struct MirvNoflashState {
    bool enabled = false;
    float amount = 0.0f; // 0 = normal flash, 1 = complete noflash (1-to-1 with HLAE)
};
MirvNoflashState g_noflash;

// ---------------------------------------------------------------------------
// mirv_endofmatch state
// ---------------------------------------------------------------------------
bool g_endofmatch_pause = false;
bool g_endofmatch_override = false;

void apply_endofmatch_pause() {
    if (!g_endofmatch_override || !g_engine_client) return;
    if (void* df = g_engine_client.get_demo_file()) {
        cs2::DemoPlayerWrap dp(df);
        if (dp.is_playing_demo()) {
            dp.set_pause_at_end(g_endofmatch_pause);
        }
    }
}

// ---------------------------------------------------------------------------
// mirv_viewmodel state
// ---------------------------------------------------------------------------
struct MirvViewmodelState {
    bool enabled = false;
    bool has_x = false, has_y = false, has_z = false, has_fov = false, has_hand = false;
    float x = 0.0f, y = 0.0f, z = 0.0f, fov = 68.0f;
    int hand = 1;
};
MirvViewmodelState g_viewmodel;

void apply_viewmodel_cvars() {
    if (!g_viewmodel.enabled) return;
    if (g_viewmodel.has_x) console::set_convar_float("viewmodel_offset_x", g_viewmodel.x);
    if (g_viewmodel.has_y) console::set_convar_float("viewmodel_offset_y", g_viewmodel.y);
    if (g_viewmodel.has_z) console::set_convar_float("viewmodel_offset_z", g_viewmodel.z);
    if (g_viewmodel.has_fov) console::set_convar_float("viewmodel_fov", g_viewmodel.fov);
}

// ---------------------------------------------------------------------------
// mirv_deathmsg & mirv_replace_name rule stores (full HLAE command grammar)
// ---------------------------------------------------------------------------
struct DeathMsgFilterEntry {
    std::string raw_spec;
    bool block = false;
    double lifetime = -1.0;
    double lifetime_mod = -1.0;
};

struct DeathMsgState {
    bool debug = false;
    bool has_lifetime = false;
    double lifetime = 6.0;
    bool has_lifetime_mod = false;
    double lifetime_mod = 1.0;
    std::string local_player = "default";
    std::vector<DeathMsgFilterEntry> filters;
};
DeathMsgState g_deathmsg;

struct ReplaceNameEntry {
    std::string xuid;
    std::string name;
};
struct ReplaceNameState {
    bool debug = false;
    std::vector<ReplaceNameEntry> entries;
};
ReplaceNameState g_replace_name;

// ---------------------------------------------------------------------------
// mirv_sky / mirv_panorama / mirv_glow / mirv_colors / mirv_pov / mirv_calcs
// ---------------------------------------------------------------------------
std::string g_sky_override;
bool g_panorama_mouse_enabled = true;
bool g_panorama_visible = true;
bool g_glow_enabled = false;
int g_pov_slot = 0;

} // namespace

// ---------------------------------------------------------------------------
// Public hooks & overrides
// ---------------------------------------------------------------------------
bool mirv_fov_override(double& in_out_fov) {
    g_fov.last_game_fov = in_out_fov;
    if (!g_fov.enabled) return false;
    if (g_fov.handle_zoom && in_out_fov < g_fov.min_unzoomed_fov) {
        return false;
    }
    in_out_fov = g_fov.fov;
    return true;
}

void mirv_commands_install_engine_hooks() {
    if (g_addrs.engine_advance_time && !g_advance_time_hook.is_installed()) {
        if (g_advance_time_hook.install(reinterpret_cast<void*>(g_addrs.engine_advance_time),
                                        reinterpret_cast<void*>(&hooked_advance_time))) {
            console::log_info("Hooked AdvanceTime @ %p\n", reinterpret_cast<void*>(g_addrs.engine_advance_time));
        }
    }
}

void mirv_commands_install_client_hooks() {
    // Note: Do NOT inline-hook the string xref for "m_flFlashMaxAlpha" because on Linux CS2
    // it resolves to schema registration (taking >3 args), not a runtime flash-alpha callback.
}

void mirv_commands_on_level_init() {
    apply_endofmatch_pause();
    apply_viewmodel_cvars();
}

void mirv_print_status() {
    auto vk = vulkan_streams_get_status();
    console::message("=== %s v%s (Linux Native CS2) ===\n", kAppTitle, kAppVersion);
    console::message("Modules resolved:\n");
    console::message("  libtier0.so              : %s\n", g_addrs.resolved_tier0 ? "OK" : "pending");
    console::message("  libengine2.so            : %s (OnClientOutput=%p, AdvanceTime=%p)\n",
                     g_addrs.resolved_engine2 ? "OK" : "pending",
                     reinterpret_cast<void*>(g_addrs.engine_on_client_output),
                     reinterpret_cast<void*>(g_addrs.engine_advance_time));
    console::message("  libclient.so             : %s (MakeMatrices=%p, SetUpView=%p)\n",
                     g_addrs.resolved_client ? "OK" : "pending",
                     reinterpret_cast<void*>(g_addrs.client_view_render_make_matrices),
                     reinterpret_cast<void*>(g_addrs.client_setup_view));
    console::message("  libscenesystem.so        : %s (FrameUpdate=%p, WaitRender=%p)\n",
                     g_addrs.resolved_scenesystem ? "OK" : "pending",
                     reinterpret_cast<void*>(g_addrs.scenesys_frame_update),
                     reinterpret_cast<void*>(g_addrs.scenesys_wait_render));
    console::message("  librendersystemvulkan.so : %s\n", g_addrs.resolved_vulkan ? "OK" : "pending");
    console::message("  libparticles.so          : %s\n", g_addrs.resolved_particles ? "OK" : "pending");
    console::message("  libschemasystem.so       : %s\n", g_addrs.resolved_schemasystem ? "OK" : "pending");
    console::message("  libpanorama.so           : %s\n", g_addrs.resolved_panorama ? "OK" : "pending");
    console::message("Vulkan capture:\n");
    console::message("  Device hooked            : %s\n", vk.device_hooked ? "YES" : "NO");
    console::message("  Swapchain                : %s (%ux%u)\n",
                     vk.swapchain_hooked ? "YES" : "NO", vk.swapchain_width, vk.swapchain_height);
    console::message("  Depth target tracked     : %s\n", vk.depth_tracked ? "YES" : "NO");
    console::message("FFmpeg backend:\n");
    console::message("  Binary                   : %s\n", default_system_ffmpeg_path().c_str());
    console::message("  Steam Sniper container   : %s\n", detect_system_ffmpeg_prefix().size() > 1 ? "YES (via steam-runtime-launch-client --host)" : "NO (direct)");
    console::message("Active state:\n");
    console::message("  Camera                   : pos=(%.2f, %.2f, %.2f) ang=(%.2f, %.2f, %.2f) fov=%.2f (%dx%d)\n",
                     g_last_camera.x, g_last_camera.y, g_last_camera.z,
                     g_last_camera.pitch, g_last_camera.yaw, g_last_camera.roll,
                     g_last_camera.fov, g_last_camera.width, g_last_camera.height);
    console::message("  CamPath                  : %s (%zu keyframes)\n",
                     g_campath.enabled_get() ? "enabled" : "disabled", g_campath.size());
    console::message("  MirvInput camera         : %s (console_visible=%s)\n",
                     g_mirv_input.camera_mode() ? "ACTIVE" : "off",
                     is_console_visible() ? "YES" : "NO");
    console::message("  Streams recording        : %s (dir=%s)\n",
                     StreamsManager::instance().is_recording() ? "RECORDING" : "idle",
                     StreamsManager::instance().record_name().c_str());
    console::message("  Shadow atlas spam filter : %s (suppressed %llu)\n",
                     console::shadow_atlas_spam_filter_enabled() ? "enabled" : "disabled",
                     static_cast<unsigned long long>(console::shadow_atlas_spam_suppressed_count()));

    if (const char* dbg = std::getenv(kEnvDebug); dbg && std::strcmp(dbg, "1") == 0) {
        const int vis_mirv = console::count_visible_cvar_commands("mirv_");
        console::log_info("[ACDBG] visible CCvar mirv_* commands: %d\n", vis_mirv);
        const char* probes[] = {
            "mirv_streams ",
            "mirv_streams edit ",
            "mirv_streams edit n ",
            "mirv_streams edit n dep",
            "mirv_streams edit n settings ",
            "mirv_streams edit n worldAction ",
            "mirv_campath edit interp ",
            "mirv_input cfg ",
        };
        for (const char* q : probes) {
            std::vector<std::string> res;
            bool ok = console::query_cs2_autocomplete(q, res);
            std::string preview;
            for (size_t i = 0; i < res.size() && i < 6; ++i) {
                if (!preview.empty()) preview += " | ";
                preview += res[i];
            }
            console::log_info("[ACDBG] \"%s\" -> ok=%d count=%zu [%s]\n",
                              q, ok ? 1 : 0, res.size(), preview.c_str());
        }
    }
}

// ===========================================================================
// Console Commands
// ===========================================================================

HINAWW_CON_COMMAND(mirv_fov, "Override camera field of view (with zoom handling).") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "default")) {
            g_fov.enabled = false;
            return;
        }
        if (iequals(arg1, "handleZoom")) {
            if (argc >= 3) {
                const char* arg2 = args.argv(2);
                if (iequals(arg2, "enabled")) {
                    if (argc >= 4) {
                        g_fov.handle_zoom = (std::atoi(args.argv(3)) != 0);
                        return;
                    }
                    console::message("%s handleZoom enabled 0|1\nCurrent value: %d\n", arg0, g_fov.handle_zoom ? 1 : 0);
                    return;
                }
                if (iequals(arg2, "minUnzoomedFov")) {
                    if (argc >= 4) {
                        if (iequals(args.argv(3), "current")) {
                            g_fov.min_unzoomed_fov = g_fov.last_game_fov;
                        } else {
                            g_fov.min_unzoomed_fov = std::atof(args.argv(3));
                        }
                        return;
                    }
                    console::message("%s handleZoom minUnzoomedFov <f>|current\nCurrent value: %f\n",
                                     arg0, g_fov.min_unzoomed_fov);
                    return;
                }
            }
            console::message("%s handleZoom enabled 0|1\n%s handleZoom minUnzoomedFov <f>|current\n", arg0, arg0);
            return;
        }
        double val = std::atof(arg1);
        if (val > 0.0 && val < 180.0) {
            g_fov.fov = val;
            g_fov.enabled = true;
            return;
        }
    }
    console::message(
        "%s default|<f> - Override FOV (degrees, >0 and <180).\n"
        "%s handleZoom enabled 0|1 - Don't override FOV while zoomed.\n"
        "%s handleZoom minUnzoomedFov <f>|current - Threshold for unzoomed FOV.\n"
        "Current value: %s (handleZoom=%d, minUnzoomedFov=%.2f)\n",
        arg0, arg0, arg0,
        g_fov.enabled ? std::to_string(g_fov.fov).c_str() : "default",
        g_fov.handle_zoom ? 1 : 0, g_fov.min_unzoomed_fov);
}

HINAWW_CON_COMMAND(mirv_cvar_unhide_all, "Unhide all hidden and development-only ConVars and ConCommands.") {
    int count = console::unhide_all_cvars();
    console::message("Unhid %d ConVars / ConCommands.\n", count);
}

HINAWW_CON_COMMAND(mirv_cvar_unlock_sv_cheats, "Remove FCVAR_CHEAT protection from ConVars and ConCommands.") {
    int count = console::unlock_sv_cheats();
    console::message("Unlocked %d cheat-protected ConVars / ConCommands.\n", count);
}

HINAWW_CON_COMMAND(mirv_fix, "Engine and demo timing fixes.") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "demoClock")) {
            if (argc >= 3) { g_fix.demo_clock = (std::atoi(args.argv(2)) != 0); return; }
            console::message("%s demoClock 0|1\nCurrent value: %d\n", arg0, g_fix.demo_clock ? 1 : 0);
            return;
        }
        if (iequals(arg1, "time")) {
            if (argc >= 3) {
                const char* arg2 = args.argv(2);
                if (iequals(arg2, "enabled")) {
                    if (argc >= 4) { g_fix.time_enabled = (std::atoi(args.argv(3)) != 0); return; }
                    console::message("Current value: %d\n", g_fix.time_enabled ? 1 : 0);
                    return;
                }
                if (iequals(arg2, "factor")) {
                    if (argc >= 4) { g_fix.time_factor = std::atof(args.argv(3)); return; }
                    console::message("Current value: %f\n", g_fix.time_factor);
                    return;
                }
                if (iequals(arg2, "framerate")) {
                    if (argc >= 4) { g_fix.time_framerate = std::atof(args.argv(3)); return; }
                    console::message("Current value: %f\n", g_fix.time_framerate);
                    return;
                }
            }
            console::message("%s time enabled 0|1 | factor <f> | framerate <f>\n", arg0);
            return;
        }
        if (iequals(arg1, "forceClInterpRatio")) {
            if (argc >= 3) { g_fix.force_cl_interp_ratio = (std::atoi(args.argv(2)) != 0); return; }
            console::message("Current value: %d\n", g_fix.force_cl_interp_ratio ? 1 : 0);
            return;
        }
        if (iequals(arg1, "voiceUi")) {
            if (argc >= 3) { g_fix.voice_ui = (std::atoi(args.argv(2)) != 0); return; }
            console::message("Current value: %d\n", g_fix.voice_ui ? 1 : 0);
            return;
        }
        if (iequals(arg1, "shadowAtlasSpam")) {
            if (argc >= 3) {
                console::set_shadow_atlas_spam_filter(std::atoi(args.argv(2)) != 0);
                return;
            }
            console::message("%s shadowAtlasSpam 0|1 - Suppress CS2 [SceneSystem] shadow atlas console spam.\n"
                             "Current value: %d (suppressed %llu messages)\n",
                             arg0,
                             console::shadow_atlas_spam_filter_enabled() ? 1 : 0,
                             static_cast<unsigned long long>(console::shadow_atlas_spam_suppressed_count()));
            return;
        }
    }
    console::message(
        "%s demoClock 0|1 - Current: %d\n"
        "%s time enabled|factor|framerate - Current: enabled=%d factor=%.3f fps=%.2f\n"
        "%s forceClInterpRatio 0|1 - Current: %d\n"
        "%s voiceUi 0|1 - Current: %d\n"
        "%s shadowAtlasSpam 0|1 - Current: %d (suppressed %llu)\n",
        arg0, g_fix.demo_clock ? 1 : 0,
        arg0, g_fix.time_enabled ? 1 : 0, g_fix.time_factor, g_fix.time_framerate,
        arg0, g_fix.force_cl_interp_ratio ? 1 : 0,
        arg0, g_fix.voice_ui ? 1 : 0,
        arg0, console::shadow_atlas_spam_filter_enabled() ? 1 : 0,
        static_cast<unsigned long long>(console::shadow_atlas_spam_suppressed_count()));
}

HINAWW_CON_COMMAND(mirv_noflash, "Limit or disable flashbang blind overlay.") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        if (iequals(args.argv(1), "default")) {
            g_noflash.enabled = false;
            return;
        }
        g_noflash.amount = static_cast<float>(std::clamp(std::atof(args.argv(1)), 0.0, 1.0));
        g_noflash.enabled = (g_noflash.amount > 0.0f);
        return;
    }
    console::message("%s default|<0..1>\nCurrent value: %s\n", arg0,
                     g_noflash.enabled ? std::to_string(g_noflash.amount).c_str() : "default");
}

HINAWW_CON_COMMAND(mirv_endofmatch, "Control demo pause behavior at end of match.") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        if (iequals(args.argv(1), "pause") && argc >= 3) {
            g_endofmatch_override = true;
            g_endofmatch_pause = (std::atoi(args.argv(2)) != 0);
            apply_endofmatch_pause();
            return;
        }
        if (iequals(args.argv(1), "default")) {
            g_endofmatch_override = false;
            return;
        }
    }
    console::message("%s pause 0|1 | default\nCurrent: %s (%d)\n",
                     arg0, g_endofmatch_override ? "override" : "default", g_endofmatch_pause ? 1 : 0);
}

HINAWW_CON_COMMAND(mirv_viewmodel, "Override viewmodel position and FOV.") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "enabled")) {
            if (argc >= 3) {
                g_viewmodel.enabled = (std::atoi(args.argv(2)) != 0);
                apply_viewmodel_cvars();
                return;
            }
            console::message("Current value: %d\n", g_viewmodel.enabled ? 1 : 0);
            return;
        }
        if (iequals(arg1, "default")) {
            g_viewmodel = MirvViewmodelState{};
            return;
        }
        if (iequals(arg1, "set") && argc >= 6) {
            auto parse_opt = [](const char* s, bool& has, float& out) {
                if (std::strcmp(s, "*") == 0) { has = false; return; }
                has = true;
                out = static_cast<float>(std::atof(s));
            };
            parse_opt(args.argv(2), g_viewmodel.has_x, g_viewmodel.x);
            parse_opt(args.argv(3), g_viewmodel.has_y, g_viewmodel.y);
            parse_opt(args.argv(4), g_viewmodel.has_z, g_viewmodel.z);
            parse_opt(args.argv(5), g_viewmodel.has_fov, g_viewmodel.fov);
            if (argc >= 7 && std::strcmp(args.argv(6), "*") != 0) {
                g_viewmodel.has_hand = true;
                g_viewmodel.hand = std::atoi(args.argv(6));
            }
            g_viewmodel.enabled = true;
            apply_viewmodel_cvars();
            return;
        }
    }
    console::message(
        "%s enabled 0|1\n"
        "%s set <x|*> <y|*> <z|*> <fov|*> [<hand|*>]\n"
        "%s default\n",
        arg0, arg0, arg0);
}

HINAWW_CON_COMMAND(mirv_deathmsg, "Manage death notice filters and lifetime.") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "debug")) {
            if (argc >= 3) { g_deathmsg.debug = (std::atoi(args.argv(2)) != 0); return; }
            console::message("Current value: %d\n", g_deathmsg.debug ? 1 : 0);
            return;
        }
        if (iequals(arg1, "lifetime")) {
            if (argc >= 3) {
                if (iequals(args.argv(2), "default")) { g_deathmsg.has_lifetime = false; return; }
                g_deathmsg.has_lifetime = true;
                g_deathmsg.lifetime = std::atof(args.argv(2));
                return;
            }
            console::message("Current value: %s\n", g_deathmsg.has_lifetime ? std::to_string(g_deathmsg.lifetime).c_str() : "default");
            return;
        }
        if (iequals(arg1, "lifetimeMod")) {
            if (argc >= 3) {
                if (iequals(args.argv(2), "default")) { g_deathmsg.has_lifetime_mod = false; return; }
                g_deathmsg.has_lifetime_mod = true;
                g_deathmsg.lifetime_mod = std::atof(args.argv(2));
                return;
            }
            console::message("Current value: %s\n", g_deathmsg.has_lifetime_mod ? std::to_string(g_deathmsg.lifetime_mod).c_str() : "default");
            return;
        }
        if (iequals(arg1, "localPlayer")) {
            if (argc >= 3) { g_deathmsg.local_player = args.argv(2); return; }
            console::message("Current value: %s\n", g_deathmsg.local_player.c_str());
            return;
        }
        if (iequals(arg1, "filter") && argc >= 3) {
            const char* sub = args.argv(2);
            if (iequals(sub, "add")) {
                DeathMsgFilterEntry e;
                for (int i = 3; i < argc; ++i) {
                    if (!e.raw_spec.empty()) e.raw_spec.push_back(' ');
                    e.raw_spec += args.argv(i);
                    if (iequals(args.argv(i), "block=1")) e.block = true;
                }
                g_deathmsg.filters.push_back(std::move(e));
                return;
            }
            if (iequals(sub, "clear")) { g_deathmsg.filters.clear(); return; }
            if (iequals(sub, "remove") && argc >= 4) {
                int idx = std::atoi(args.argv(3));
                if (idx >= 0 && static_cast<size_t>(idx) < g_deathmsg.filters.size()) {
                    g_deathmsg.filters.erase(g_deathmsg.filters.begin() + idx);
                }
                return;
            }
            if (iequals(sub, "print")) {
                for (size_t i = 0; i < g_deathmsg.filters.size(); ++i) {
                    console::message("%zu: %s\n", i, g_deathmsg.filters[i].raw_spec.c_str());
                }
                return;
            }
        }
    }
    console::message(
        "%s filter add|remove|clear|print\n"
        "%s lifetime <f>|default\n"
        "%s lifetimeMod <f>|default\n"
        "%s localPlayer x<steamid>|default\n"
        "%s debug 0|1\n",
        arg0, arg0, arg0, arg0, arg0);
}

HINAWW_CON_COMMAND(mirv_replace_name, "Replace player display names by SteamID.") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "debug")) {
            if (argc >= 3) { g_replace_name.debug = (std::atoi(args.argv(2)) != 0); return; }
            console::message("Current value: %d\n", g_replace_name.debug ? 1 : 0);
            return;
        }
        if (iequals(arg1, "filter") && argc >= 3) {
            const char* sub = args.argv(2);
            if (iequals(sub, "add") && argc >= 5) {
                g_replace_name.entries.push_back({args.argv(3), args.argv(4)});
                return;
            }
            if (iequals(sub, "remove") && argc >= 4) {
                int idx = std::atoi(args.argv(3));
                if (idx >= 0 && static_cast<size_t>(idx) < g_replace_name.entries.size()) {
                    g_replace_name.entries.erase(g_replace_name.entries.begin() + idx);
                }
                return;
            }
            if (iequals(sub, "clear")) { g_replace_name.entries.clear(); return; }
            if (iequals(sub, "print")) {
                for (size_t i = 0; i < g_replace_name.entries.size(); ++i) {
                    console::message("%zu: %s -> %s\n", i,
                                     g_replace_name.entries[i].xuid.c_str(),
                                     g_replace_name.entries[i].name.c_str());
                }
                return;
            }
        }
    }
    console::message("%s filter add <xuid> <name> | remove <id> | clear | print | debug 0|1\n", arg0);
}

HINAWW_CON_COMMAND(mirv_listentities, "List active game entities.") {
    console::message("Active level: %s (demo=%s)\n",
                     g_engine_client ? g_engine_client.get_level_name_short() : "<none>",
                     (g_engine_client && g_engine_client.is_playing_demo()) ? "yes" : "no");
    console::message("Use `mirv_streams picker` to inspect live rendered entity handles and materials.\n");
}

HINAWW_CON_COMMAND(mirv_sky, "Override skybox material.") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        if (iequals(args.argv(1), "default")) {
            g_sky_override.clear();
            return;
        }
        if (iequals(args.argv(1), "load") && argc >= 3) {
            g_sky_override = args.argv(2);
            console::set_convar_string("sv_skyname", g_sky_override.c_str());
            return;
        }
    }
    console::message("%s load <skyname> | default\nCurrent: %s\n",
                     arg0, g_sky_override.empty() ? "default" : g_sky_override.c_str());
}

HINAWW_CON_COMMAND(mirv_panorama, "Control Panorama UI visibility and input.") {
    const int argc = args.argc();
    const char* arg0 = args.argv(0);
    if (argc >= 2) {
        if (iequals(args.argv(1), "mouseEnabled") && argc >= 3) {
            g_panorama_mouse_enabled = (std::atoi(args.argv(2)) != 0);
            return;
        }
        if (iequals(args.argv(1), "visible") && argc >= 3) {
            g_panorama_visible = (std::atoi(args.argv(2)) != 0);
            console::set_convar_bool("cl_draw_only_deathnotices", !g_panorama_visible);
            return;
        }
    }
    console::message("%s visible 0|1 | mouseEnabled 0|1\nCurrent: visible=%d mouseEnabled=%d\n",
                     arg0, g_panorama_visible ? 1 : 0, g_panorama_mouse_enabled ? 1 : 0);
}

HINAWW_CON_COMMAND(mirv_glow, "Toggle spectator glow settings.") {
    const int argc = args.argc();
    if (argc >= 2) {
        g_glow_enabled = (std::atoi(args.argv(1)) != 0);
        console::set_convar_bool("spec_show_xray", g_glow_enabled);
        return;
    }
    console::message("mirv_glow 0|1\nCurrent: %d\n", g_glow_enabled ? 1 : 0);
}

HINAWW_CON_COMMAND(mirv_pov, "Switch spectator POV target slot.") {
    const int argc = args.argc();
    if (argc >= 2) {
        g_pov_slot = std::atoi(args.argv(1));
        if (g_pov_slot > 0) {
            char cmd[64];
            std::snprintf(cmd, sizeof(cmd), "spec_player %d", g_pov_slot);
            console::exec_engine_cmd(cmd);
        }
        return;
    }
    console::message("mirv_pov <slot> (0 = default)\nCurrent: %d\n", g_pov_slot);
}

HINAWW_CON_COMMAND(mirv_colors, "Configure HUD / spectator color overrides.") {
    console::message("mirv_colors: use `mirv_streams edit <stream> clear/clearBeforeUi` for background matting colors.\n");
}

HINAWW_CON_COMMAND(mirv_cam, "Camera source override helpers.") {
    console::message(
        "mirv_cam: camera overrides are driven by `mirv_campath`, `mirv_input`, `mirv_camio`, and `mirv_fov`.\n"
        "Current camera: pos=(%.2f, %.2f, %.2f) ang=(%.2f, %.2f, %.2f) fov=%.2f\n",
        g_last_camera.x, g_last_camera.y, g_last_camera.z,
        g_last_camera.pitch, g_last_camera.yaw, g_last_camera.roll, g_last_camera.fov);
}

HINAWW_CON_COMMAND(mirv_calcs, "Camera calculation helpers.") {
    console::message("mirv_calcs: active camera pos=(%.2f, %.2f, %.2f) ang=(%.2f, %.2f, %.2f) fov=%.2f\n",
                     g_last_camera.x, g_last_camera.y, g_last_camera.z,
                     g_last_camera.pitch, g_last_camera.yaw, g_last_camera.roll, g_last_camera.fov);
}

HINAWW_CON_COMMAND(mirv_loadlibrary, "Load a native Linux shared library (.so) into the CS2 process.") {
    if (args.argc() < 2) {
        console::message("mirv_loadlibrary <path/to/library.so>\n");
        return;
    }
    void* h = dlopen(args.argv(1), RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        console::warning("AFXERROR: dlopen('%s') failed: %s\n", args.argv(1), dlerror());
    } else {
        console::message("Loaded %s @ %p\n", args.argv(1), h);
    }
}

HINAWW_CON_COMMAND(mirv_gameoverlay, "Game overlay compatibility command.") {
    console::message("mirv_gameoverlay: Vulkan layer overlays are handled automatically on Linux.\n");
}

HINAWW_CON_COMMAND(mirv_reshade, "ReShade compatibility command (vkBasalt on Linux).") {
    console::message("mirv_reshade: on Linux Vulkan, use vkBasalt layer if post-processing is desired.\n");
}

HINAWW_CON_COMMAND(mirv_pgl, "PGL event bridge compatibility command.") {
    console::message("mirv_pgl: no active PGL server connected.\n");
}

HINAWW_CON_COMMAND(mirv_info, "Print HINAWW diagnostic status, resolved hooks, Vulkan and FFmpeg state.") {
    mirv_print_status();
}

HINAWW_CON_COMMAND(hinaww_status, "Alias for mirv_info.") {
    mirv_print_status();
}

// ===========================================================================
// Native CS2 Console Autocomplete Completers for mirv_* Commands
// ===========================================================================

HINAWW_CON_COMMAND_COMPLETER(mirv_fov) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"default", "handleZoom", "90"}, out_suggestions);
        return;
    }
    if (iequals(args.argv(1), "handleZoom")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2, {"enabled", "minUnzoomedFov"}, out_suggestions);
        } else if (ctx.active_arg == 3) {
            if (iequals(args.argv(2), "enabled")) {
                console::suggest_candidates(ctx, 3, {"0", "1"}, out_suggestions);
            } else if (iequals(args.argv(2), "minUnzoomedFov")) {
                console::suggest_candidates(ctx, 3, {"current"}, out_suggestions);
            }
        }
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_fix) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1,
                                    {"demoClock", "time", "forceClInterpRatio", "voiceUi", "shadowAtlasSpam"},
                                    out_suggestions);
        return;
    }
    const char* cmd1 = args.argv(1);
    if (iequals(cmd1, "demoClock") || iequals(cmd1, "forceClInterpRatio") ||
        iequals(cmd1, "voiceUi") || iequals(cmd1, "shadowAtlasSpam")) {
        console::suggest_candidates(ctx, 2, {"0", "1"}, out_suggestions);
    } else if (iequals(cmd1, "time")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2, {"enabled", "factor", "framerate"}, out_suggestions);
        } else if (ctx.active_arg == 3 && iequals(args.argv(2), "enabled")) {
            console::suggest_candidates(ctx, 3, {"0", "1"}, out_suggestions);
        }
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_noflash) {
    auto ctx = console::parse_completion_context(args, raw_line);
    console::suggest_candidates(ctx, 1, {"default", "0", "1"}, out_suggestions);
}

HINAWW_CON_COMMAND_COMPLETER(mirv_endofmatch) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"pause", "default"}, out_suggestions);
    } else if (ctx.active_arg == 2 && iequals(args.argv(1), "pause")) {
        console::suggest_candidates(ctx, 2, {"0", "1"}, out_suggestions);
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_viewmodel) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"enabled", "set", "default"}, out_suggestions);
    } else if (ctx.active_arg == 2 && iequals(args.argv(1), "enabled")) {
        console::suggest_candidates(ctx, 2, {"0", "1"}, out_suggestions);
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_deathmsg) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"filter", "lifetime", "lifetimeMod", "localPlayer", "debug"}, out_suggestions);
        return;
    }
    const char* cmd1 = args.argv(1);
    if (iequals(cmd1, "filter")) {
        if (ctx.active_arg == 2) {
            console::suggest_candidates(ctx, 2, {"add", "remove", "clear", "print"}, out_suggestions);
        } else if (ctx.active_arg >= 3 && iequals(args.argv(2), "add")) {
            console::suggest_candidates(ctx, ctx.active_arg, {"block=1"}, out_suggestions);
        }
    } else if (iequals(cmd1, "lifetime") || iequals(cmd1, "lifetimeMod") || iequals(cmd1, "localPlayer")) {
        console::suggest_candidates(ctx, 2, {"default"}, out_suggestions);
    } else if (iequals(cmd1, "debug")) {
        console::suggest_candidates(ctx, 2, {"0", "1"}, out_suggestions);
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_replace_name) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"filter", "debug"}, out_suggestions);
        return;
    }
    if (iequals(args.argv(1), "filter")) {
        console::suggest_candidates(ctx, 2, {"add", "remove", "clear", "print"}, out_suggestions);
    } else if (iequals(args.argv(1), "debug")) {
        console::suggest_candidates(ctx, 2, {"0", "1"}, out_suggestions);
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_sky) {
    auto ctx = console::parse_completion_context(args, raw_line);
    console::suggest_candidates(ctx, 1, {"load", "default"}, out_suggestions);
}

HINAWW_CON_COMMAND_COMPLETER(mirv_panorama) {
    auto ctx = console::parse_completion_context(args, raw_line);
    if (ctx.active_arg == 1) {
        console::suggest_candidates(ctx, 1, {"visible", "mouseEnabled"}, out_suggestions);
    } else if (ctx.active_arg == 2 && (iequals(args.argv(1), "visible") || iequals(args.argv(1), "mouseEnabled"))) {
        console::suggest_candidates(ctx, 2, {"0", "1"}, out_suggestions);
    }
}

HINAWW_CON_COMMAND_COMPLETER(mirv_glow) {
    auto ctx = console::parse_completion_context(args, raw_line);
    console::suggest_candidates(ctx, 1, {"0", "1"}, out_suggestions);
}

} // namespace hinaww
