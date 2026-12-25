#include "common/config.h"
#include "common/string_tools.h"
#include "hook/addresses.h"
#include "hook/campath_drawer.h"
#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "hook/ffmpeg_stream.h"
#include "hook/linux_hooks.h"
#include "hook/mirv_campath.h"
#include "hook/mirv_camio.h"
#include "hook/mirv_cmd.h"
#include "hook/mirv_commands.h"
#include "hook/mirv_input.h"
#include "hook/mirv_time.h"
#include "hook/render_service.h"
#include "hook/scene_filter.h"
#include "hook/vulkan_streams.h"
#include "hook/wav_redirect.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace hinaww {

// Global CS2 engine/UI wrappers referenced by mirv_time, mirv_skip, mirv_commands, etc.
cs2::EngineClientWrap g_engine_client;
cs2::GameUIServiceWrap g_game_ui_service;

} // namespace hinaww

namespace {

using namespace hinaww;

// ---------------------------------------------------------------------------
// Real libc / libdl function pointers (resolved via dlvsym without recursion)
// ---------------------------------------------------------------------------
using DlsymFn = void* (*)(void*, const char*);
using DlopenFn = void* (*)(const char*, int);
using OpenFn = int (*)(const char*, int, ...);
using FopenFn = FILE* (*)(const char*, const char*);

DlsymFn g_real_dlsym = nullptr;
DlopenFn g_real_dlopen = nullptr;
OpenFn g_real_open = nullptr;
OpenFn g_real_open64 = nullptr;
FopenFn g_real_fopen = nullptr;
FopenFn g_real_fopen64 = nullptr;

std::atomic<bool> g_active{false};
std::atomic<bool> g_cvar_attached{false};
std::atomic<bool> g_commands_registered{false};
std::atomic<bool> g_client_iface_hooked{false};
std::atomic<bool> g_view_render_hooked{false};
std::atomic<bool> g_sdl_hooked{false};
std::atomic<bool> g_scenesys_iface_hooked{false};
std::atomic<bool> g_engine_hooks_installed{false};
std::atomic<bool> g_client_hooks_installed{false};
std::atomic<bool> g_scenesys_hooks_installed{false};
std::atomic<bool> g_particles_hooks_installed{false};
std::atomic<bool> g_fs_hooked{false};
std::atomic<bool> g_steam_storage_hooked{false};

std::mutex g_cvar_mutex;
void* g_tier0_handle = nullptr;
void* g_engine2_handle = nullptr;
void* g_filesystem_iface = nullptr;

std::string g_usrlocal_csgo;
bool g_disable_steam_storage = false;
std::atomic<bool> g_mmcfg_game_path_added{false};
std::atomic<bool> g_steam_storage_logged{false};

// Vulkan trampoline pointers (populated from dlsym)
std::atomic<PFN_vkGetInstanceProcAddr> g_real_vk_gipa{nullptr};
std::atomic<PFN_vkGetDeviceProcAddr> g_real_vk_gdpa{nullptr};

void ensure_real_syms() {
    if (!g_real_dlsym) {
        void* sym = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
        if (!sym) sym = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
        g_real_dlsym = reinterpret_cast<DlsymFn>(sym);
    }
    if (g_real_dlsym) {
        if (!g_real_dlopen) g_real_dlopen = reinterpret_cast<DlopenFn>(g_real_dlsym(RTLD_NEXT, "dlopen"));
        if (!g_real_open) g_real_open = reinterpret_cast<OpenFn>(g_real_dlsym(RTLD_NEXT, "open"));
        if (!g_real_open64) g_real_open64 = reinterpret_cast<OpenFn>(g_real_dlsym(RTLD_NEXT, "open64"));
        if (!g_real_fopen) g_real_fopen = reinterpret_cast<FopenFn>(g_real_dlsym(RTLD_NEXT, "fopen"));
        if (!g_real_fopen64) g_real_fopen64 = reinterpret_cast<FopenFn>(g_real_dlsym(RTLD_NEXT, "fopen64"));
    }
}

std::string basename_of(const char* path) {
    if (!path) return {};
    const char* slash = std::strrchr(path, '/');
    return slash ? std::string(slash + 1) : std::string(path);
}

bool is_vulkan_loader_symbol(void* sym) {
    Dl_info info{};
    if (!dladdr(sym, &info) || !info.dli_fname) return false;
    std::string base = basename_of(info.dli_fname);
    return base == "libvulkan.so" || starts_with(base.c_str(), "libvulkan.so.");
}

bool is_sdl3_symbol(void* sym) {
    Dl_info info{};
    if (!dladdr(sym, &info) || !info.dli_fname) return false;
    std::string base = basename_of(info.dli_fname);
    return base == "libSDL3.so" || starts_with(base.c_str(), "libSDL3.so.");
}

// ---------------------------------------------------------------------------
// Vulkan dlsym trampolines
// ---------------------------------------------------------------------------
PFN_vkVoidFunction VKAPI_CALL hinaww_vkGetInstanceProcAddr(VkInstance instance, const char* name) {
    auto real_fn = g_real_vk_gipa.load(std::memory_order_acquire);
    return hook_vkGetInstanceProcAddr(instance, name, real_fn);
}

PFN_vkVoidFunction VKAPI_CALL hinaww_vkGetDeviceProcAddr(VkDevice device, const char* name) {
    auto real_fn = g_real_vk_gdpa.load(std::memory_order_acquire);
    return hook_vkGetDeviceProcAddr(device, name, real_fn);
}

// ---------------------------------------------------------------------------
// Source2Client vtable hooks (SetGlobals, LevelInitPreEntity, FrameStageNotify)
// ---------------------------------------------------------------------------
VTableHook g_client_vt_set_globals;
VTableHook g_client_vt_level_init;
VTableHook g_client_vt_frame_stage;

using SetGlobalsFn = void* (*)(void*, void*);
using LevelInitPreEntityFn = void* (*)(void*, void*, void*);
using FrameStageNotifyFn = void (*)(void*, int);

std::chrono::steady_clock::time_point g_last_frame_tp;
bool g_has_frame_tp = false;

void* hooked_set_globals(void* self, void* globals) {
    g_mirv_time.set_globals(globals);
    if (auto orig = g_client_vt_set_globals.original<SetGlobalsFn>()) {
        return orig(self, globals);
    }
    return nullptr;
}

void* hooked_level_init_pre_entity(void* self, void* unk1, void* unk2) {
    console::log_info("LevelInitPreEntity\n");
    vulkan_streams_on_level_init();
    g_ent_mat_picker.stop();
    g_mirv_time.on_level_init();
    void* res = nullptr;
    if (auto orig = g_client_vt_level_init.original<LevelInitPreEntityFn>()) {
        res = orig(self, unk1, unk2);
    }
    g_mirv_cmd.on_level_init();
    mirv_commands_on_level_init();
    return res;
}

void hooked_frame_stage_notify(void* self, int stage) {
    if (stage == cs2::FRAME_RENDER_START) {
        auto now = std::chrono::steady_clock::now();
        double real_dt = 0.0;
        if (g_has_frame_tp) {
            real_dt = std::chrono::duration<double>(now - g_last_frame_tp).count();
            real_dt = std::clamp(real_dt, 0.0, 0.25);
        }
        g_last_frame_tp = now;
        g_has_frame_tp = true;

        g_mirv_time.on_frame(real_dt);

        int demo_tick = 0;
        bool has_tick = g_mirv_time.get_current_demo_tick(demo_tick);
        g_mirv_cmd.on_frame(has_tick, demo_tick, g_mirv_time.get_time());
    }
    if (auto orig = g_client_vt_frame_stage.original<FrameStageNotifyFn>()) {
        orig(self, stage);
    }
}

// ---------------------------------------------------------------------------
// Isolated moviemaking config folder (USRLOCALCSGO) & Steam Cloud isolation
// Matches HLAE (AfxHookSource2): redirects USRLOCAL to USRLOCALCSGO, mounts
// USRLOCALCSGO at the head of GAME search paths so `exec` finds <dir>/cfg/*.cfg,
// and disables Steam Remote Storage so Steam Cloud never overwrites settings.
// ---------------------------------------------------------------------------
VTableHook g_fs_vt_add_search_path;
using AddSearchPathFn = void (*)(void* self, const char* pPath, const char* pathID,
                                 int addType, int priority, int unk);
thread_local bool g_in_add_search_path = false;

void ensure_mmcfg_game_search_path(void* fs_iface) {
    if (!fs_iface || g_usrlocal_csgo.empty()) return;
    if (g_mmcfg_game_path_added.exchange(true)) return;
    auto orig = g_fs_vt_add_search_path.original<AddSearchPathFn>();
    if (!orig) {
        void** vt = *reinterpret_cast<void***>(fs_iface);
        if (vt) orig = reinterpret_cast<AddSearchPathFn>(vt[cs2::vidx::IFileSystem_AddSearchPath]);
    }
    if (!orig) {
        g_mmcfg_game_path_added.store(false);
        return;
    }
    ensure_directories(g_usrlocal_csgo + "/cfg");
    g_in_add_search_path = true;
    // PATH_ADD_TO_HEAD (0) so moviemaking configs in <USRLOCALCSGO>/cfg override stock CS2 cfg/
    orig(fs_iface, g_usrlocal_csgo.c_str(), "GAME", 0, 0, 0);
    g_in_add_search_path = false;
    console::log_info("Added moviemaking config folder to GAME search path: %s\n", g_usrlocal_csgo.c_str());
}

void hooked_add_search_path(void* self, const char* pPath, const char* pathID,
                            int addType, int priority, int unk) {
    auto orig = g_fs_vt_add_search_path.original<AddSearchPathFn>();
    if (!orig) return;
    if (g_in_add_search_path || g_usrlocal_csgo.empty() || !pathID) {
        orig(self, pPath, pathID, addType, priority, unk);
        return;
    }

    if (std::strcmp(pathID, "USRLOCAL") == 0) {
        ensure_directories(g_usrlocal_csgo + "/cfg");
        g_in_add_search_path = true;
        orig(self, g_usrlocal_csgo.c_str(), pathID, addType, priority, unk);
        g_in_add_search_path = false;
        console::log_info("Redirected USRLOCAL config path -> %s\n", g_usrlocal_csgo.c_str());
        ensure_mmcfg_game_search_path(self);
        return;
    }

    orig(self, pPath, pathID, addType, priority, unk);

    // If CS2 mounts the base csgo GAME path later, ensure our moviemaking folder stays at HEAD
    if (std::strcmp(pathID, "GAME") == 0 && pPath && std::strcmp(pPath, g_usrlocal_csgo.c_str()) != 0) {
        if (!g_mmcfg_game_path_added.load()) {
            ensure_mmcfg_game_search_path(self);
        }
    }
}

void install_filesystem_hooks(void* fs_iface) {
    if (!fs_iface) return;
    g_filesystem_iface = fs_iface;
    if (g_usrlocal_csgo.empty()) return;
    if (g_fs_hooked.exchange(true)) return;
    void** vt = *reinterpret_cast<void***>(fs_iface);
    if (!vt) return;
    if (g_fs_vt_add_search_path.install(vt, cs2::vidx::IFileSystem_AddSearchPath,
                                        reinterpret_cast<void*>(&hooked_add_search_path))) {
        console::log_info("Hooked VFileSystem017::AddSearchPath @ %p\n",
                          g_fs_vt_add_search_path.original<void*>());
    }
}

void probe_filesystem_interface(void* fs_handle) {
    if (g_filesystem_iface || !g_real_dlsym) return;
    if (!fs_handle && g_real_dlopen) {
        fs_handle = g_real_dlopen("libfilesystem_stdio.so", RTLD_NOLOAD | RTLD_NOW);
    }
    if (!fs_handle) return;
    if (auto ci = reinterpret_cast<cs2::CreateInterfaceFn>(g_real_dlsym(fs_handle, "CreateInterface"))) {
        if (void* ptr = ci("VFileSystem017", nullptr)) {
            install_filesystem_hooks(ptr);
        }
    }
}

InlineHook g_hook_steam_find_iface;
using SteamFindUserIfaceFn = void* (*)(int hSteamUser, const char* pszVersion);

void* hooked_steam_find_user_interface(int hSteamUser, const char* pszVersion) {
    if (g_disable_steam_storage && pszVersion &&
        std::strncmp(pszVersion, "STEAMREMOTESTORAGE_INTERFACE_VERSION", 36) == 0) {
        if (!g_steam_storage_logged.exchange(true)) {
            console::log_info("Disabled Steam Remote Storage (%s) for isolated config folder\n", pszVersion);
        }
        return nullptr;
    }
    auto orig = g_hook_steam_find_iface.trampoline<SteamFindUserIfaceFn>();
    return orig ? orig(hSteamUser, pszVersion) : nullptr;
}

void try_hook_steam_storage(void* steam_handle = nullptr) {
    if (!g_disable_steam_storage || g_steam_storage_hooked.load()) return;
    if (!g_real_dlsym) return;
    if (!steam_handle && g_real_dlopen) {
        steam_handle = g_real_dlopen("libsteam_api.so", RTLD_NOLOAD | RTLD_NOW);
    }
    if (!steam_handle) return;
    if (g_steam_storage_hooked.exchange(true)) return;
    if (void* fn = g_real_dlsym(steam_handle, "SteamInternal_FindOrCreateUserInterface")) {
        if (g_hook_steam_find_iface.install(fn, reinterpret_cast<void*>(&hooked_steam_find_user_interface))) {
            console::log_info("Hooked SteamInternal_FindOrCreateUserInterface @ %p\n", fn);
        }
    }
}

void install_source2client_hooks(void* client_iface) {
    if (!client_iface || g_client_iface_hooked.exchange(true)) return;
    void** vt = *reinterpret_cast<void***>(client_iface);
    if (!vt) return;

    g_client_vt_set_globals.install(vt, cs2::vidx::CSource2Client_SetGlobals,
                                    reinterpret_cast<void*>(&hooked_set_globals));
    g_client_vt_level_init.install(vt, cs2::vidx::CSource2Client_LevelInitPreEntity,
                                   reinterpret_cast<void*>(&hooked_level_init_pre_entity));
    g_client_vt_frame_stage.install(vt, cs2::vidx::CSource2Client_FrameStageNotify,
                                    reinterpret_cast<void*>(&hooked_frame_stage_notify));
    console::log_info("Hooked Source2Client002 vtable (SetGlobals, LevelInitPreEntity, FrameStageNotify)\n");

    // Ensure moviemaking config folder is mounted on GAME even if VFileSystem017 initialized before our hook
    if (!g_usrlocal_csgo.empty()) {
        probe_filesystem_interface(nullptr);
        if (g_filesystem_iface) {
            ensure_mmcfg_game_search_path(g_filesystem_iface);
        }
    }
}

// ---------------------------------------------------------------------------
// ClientModeShared::OverrideView + CViewRender::MakeMatrices hooks
// - Primary camera overrides (mirv_campath, mirv_camio, mirv_fov, mirv_input)
//   run at the IsPlayingDemo() site inside OverrideView (matching upstream
//   HLAE's CSetupView trampoline): CViewSetup::m_flFov (+0x498) is still
//   unscaled 4:3 base FOV, and CS2 then computes m_flFovViewmodel (+0x49C)
//   from it and applies Hor+ ScaleFOVByWidthRatio to both fields natively.
// - OverrideView's entry/exit hook updates g_last_camera, Vulkan stream camera
//   state, and cam export (and acts as a fallback if the demo site mismatches).
// - MakeMatrices captures CS2's exact ProjectionMatrix (+0x218) and
//   WorldToScreenMatrix (+0x298) immediately after CS2 builds them.
// ---------------------------------------------------------------------------
InlineHook g_override_view_hook;
InlineHook g_make_matrices_hook;
using OverrideViewFn = void (*)(void* self, void* view_setup);
using MakeMatricesFn = void (*)(void* self);

bool g_demo_site_hooked = false;
void** g_pp_engine_to_client = nullptr;

struct PendingOverrideView {
    bool valid = false;
    void* view_setup = nullptr;
    bool modified = false;
    double fov_43 = 90.0;
};
thread_local PendingOverrideView g_pending_override_view;

std::chrono::steady_clock::time_point g_last_cam_tp;
bool g_has_cam_tp = false;

bool call_orig_is_playing_demo() {
    if (g_engine_client) {
        return g_engine_client.is_playing_demo();
    }
    if (g_pp_engine_to_client && *g_pp_engine_to_client) {
        cs2::EngineClientWrap ec(*g_pp_engine_to_client);
        return ec.is_playing_demo();
    }
    return false;
}

bool apply_camera_overrides(CameraState& cam, bool& out_block_demo_override) {
    auto now = std::chrono::steady_clock::now();
    double cam_dt = 0.0;
    if (g_has_cam_tp) {
        cam_dt = std::chrono::duration<double>(now - g_last_cam_tp).count();
        cam_dt = std::clamp(cam_dt, 0.0, 0.1);
    }
    if (!render_service_in_extra_pass()) {
        g_last_cam_tp = now;
        g_has_cam_tp = true;
    }

    // Apply overrides in exact upstream HLAE order (AfxHookSource2/main.cpp):
    // 1. mirv_campath (camera spline)
    // 2. mirv_camio (imported .cam file)
    // 3. mirv_fov (FOV override)
    // 4. mirv_input (free camera — takes over when camera mode active)
    bool modified = false;
    bool block_demo_override = false;
    if (campath_eval_override(g_mirv_time.get_time(), cam)) {
        modified = true;
        block_demo_override = true;
    }
    if (auto* imp = g_mirv_camio.cam_import()) {
        CamData cd{};
        if (imp->get_cam_data(g_mirv_time.get_time(), cam.width, cam.height, cd)) {
            cam.x = cd.x_pos;
            cam.y = cd.y_pos;
            cam.z = cd.z_pos;
            cam.roll = cd.x_rot;
            cam.pitch = cd.y_rot;
            cam.yaw = cd.z_rot;
            cam.fov = cd.fov;
            modified = true;
            block_demo_override = true;
        }
    }
    if (mirv_fov_override(cam.fov)) {
        modified = true;
    }
    if (g_mirv_input.apply_camera_override(render_service_in_extra_pass() ? 0.0 : cam_dt, cam)) {
        modified = true;
        block_demo_override = true;
    }
    out_block_demo_override = block_demo_override;
    return modified;
}

bool hooked_override_view_demo_site(void* view_setup) {
    if (!view_setup) return call_orig_is_playing_demo();

    auto* vs = reinterpret_cast<uint8_t*>(view_setup);
    const int32_t w = *reinterpret_cast<const int32_t*>(vs + cs2::offsets::CViewSetup_Width);
    const int32_t h = *reinterpret_cast<const int32_t*>(vs + cs2::offsets::CViewSetup_Height);
    const float raw_fov = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_Fov);
    auto* origin = reinterpret_cast<float*>(vs + cs2::offsets::CViewSetup_Origin);
    auto* angles = reinterpret_cast<float*>(vs + cs2::offsets::CViewSetup_Angles);
    const float near_z = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_NearZ);
    const float far_z = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_FarZ);
    const float raw_aspect = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_AspectRatio);

    // Viewport width/height can be filled later in OverrideView; reject explicitly tiny
    // auxiliary views while still running when width/height are unset (0).
    if ((w > 0 && w < 320) || (h > 0 && h < 240) ||
        !std::isfinite(raw_fov) || raw_fov <= 1.0f || raw_fov >= 179.0f ||
        !std::isfinite(origin[0]) || !std::isfinite(origin[1]) || !std::isfinite(origin[2])) {
        return call_orig_is_playing_demo();
    }

    const int eff_w = (w >= 320) ? w : (g_last_camera.width >= 320 ? g_last_camera.width : 1920);
    const int eff_h = (h >= 240) ? h : (g_last_camera.height >= 240 ? g_last_camera.height : 1080);
    const double aspect = (raw_aspect > 0.01f && std::isfinite(raw_aspect))
                              ? static_cast<double>(raw_aspect)
                              : (static_cast<double>(eff_w) / static_cast<double>(eff_h));

    CameraState cam;
    cam.x = origin[0];
    cam.y = origin[1];
    cam.z = origin[2];
    cam.pitch = angles[0];
    cam.yaw = angles[1];
    cam.roll = angles[2];
    cam.fov = static_cast<double>(raw_fov);
    cam.aspect_ratio = aspect;
    cam.width = eff_w;
    cam.height = eff_h;
    if (near_z > 0.01f && std::isfinite(near_z)) cam.near_z = near_z;
    if (far_z > near_z && std::isfinite(far_z)) cam.far_z = far_z;

    bool block_demo_override = false;
    const bool modified = apply_camera_overrides(cam, block_demo_override);
    if (modified) {
        origin[0] = static_cast<float>(cam.x);
        origin[1] = static_cast<float>(cam.y);
        origin[2] = static_cast<float>(cam.z);
        angles[0] = static_cast<float>(cam.pitch);
        angles[1] = static_cast<float>(cam.yaw);
        angles[2] = static_cast<float>(cam.roll);
        *reinterpret_cast<float*>(vs + cs2::offsets::CViewSetup_Fov) =
            static_cast<float>(std::clamp(cam.fov, 1.0, 179.0));
    }

    g_pending_override_view.valid = true;
    g_pending_override_view.view_setup = view_setup;
    g_pending_override_view.modified = modified;
    g_pending_override_view.fov_43 = std::clamp(cam.fov, 1.0, 179.0);

    // Match upstream HLAE: block cl_demoviewoverride while a camera override owns the view.
    return block_demo_override ? false : call_orig_is_playing_demo();
}

void hooked_override_view(void* self, void* view_setup) {
    g_pending_override_view.valid = false;

    // 1. Let CS2 compute the complete player/demo/spectator camera into CViewSetup.
    //    With g_demo_site_hooked active, overrides run inside orig() before CS2
    //    derives m_flFovViewmodel and applies Hor+ scaling.
    if (auto orig = g_override_view_hook.trampoline<OverrideViewFn>()) {
        orig(self, view_setup);
    }

    const PendingOverrideView pending = g_pending_override_view;
    g_pending_override_view.valid = false;

    if (!view_setup) return;

    auto* vs = reinterpret_cast<uint8_t*>(view_setup);
    const int32_t w = *reinterpret_cast<const int32_t*>(vs + cs2::offsets::CViewSetup_Width);
    const int32_t h = *reinterpret_cast<const int32_t*>(vs + cs2::offsets::CViewSetup_Height);
    const float raw_fov = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_Fov);
    auto* origin = reinterpret_cast<float*>(vs + cs2::offsets::CViewSetup_Origin);
    auto* angles = reinterpret_cast<float*>(vs + cs2::offsets::CViewSetup_Angles);
    const float near_z = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_NearZ);
    const float far_z = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_FarZ);
    const float raw_aspect = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_AspectRatio);
    const uint8_t flags = *(vs + cs2::offsets::CViewSetup_Flags);

    // Guard against auxiliary/mini views or uninitialized setup
    if (w < 320 || h < 240 || raw_fov <= 1.0f || raw_fov >= 179.0f ||
        !std::isfinite(origin[0]) || !std::isfinite(origin[1]) || !std::isfinite(origin[2])) {
        return;
    }

    // CS2 runs ScaleFOVByWidthRatio(fov_43, aspect * 0.75) right before returning from
    // OverrideView whenever (m_nFlags & 2) == 0. Convert to 4:3 base FOV here when needed.
    const double aspect = (raw_aspect > 0.01f && std::isfinite(raw_aspect))
                              ? static_cast<double>(raw_aspect)
                              : (static_cast<double>(w) / static_cast<double>(h));
    const bool fov_was_scaled = ((flags & 0x2u) == 0);
    const bool used_pending = pending.valid && pending.view_setup == view_setup;
    const double fov_43 = (used_pending && pending.modified)
                              ? pending.fov_43
                              : (fov_was_scaled
                                     ? alien_swarm_inverse_fov_scaling(aspect, 1.0, static_cast<double>(raw_fov))
                                     : static_cast<double>(raw_fov));

    CameraState cam;
    cam.x = origin[0];
    cam.y = origin[1];
    cam.z = origin[2];
    cam.pitch = angles[0];
    cam.yaw = angles[1];
    cam.roll = angles[2];
    cam.fov = fov_43;
    cam.aspect_ratio = aspect;
    cam.width = w;
    cam.height = h;
    if (near_z > 0.01f && std::isfinite(near_z)) cam.near_z = near_z;
    if (far_z > near_z && std::isfinite(far_z)) cam.far_z = far_z;

    static std::atomic<bool> s_logged_view_setup{false};
    if (!s_logged_view_setup.exchange(true)) {
        const char* dbg = std::getenv(kEnvDebug);
        if (dbg && std::strcmp(dbg, "1") == 0) {
            const float raw_vm_fov = *reinterpret_cast<const float*>(vs + cs2::offsets::CViewSetup_FovViewmodel);
            console::log_info("[VIEWDBG] w=%d h=%d raw_fov=%.2f raw_vm_fov=%.2f fov43=%.2f aspect=%.4f flags=0x%02x demo_site=%d near=%.2f far=%.1f\n",
                              w, h, raw_fov, raw_vm_fov, fov_43, aspect, static_cast<unsigned>(flags),
                              g_demo_site_hooked ? 1 : 0, cam.near_z, cam.far_z);
        }
    }

    // Fallback path only if the IsPlayingDemo() call site patch did not install.
    if (!g_demo_site_hooked) {
        bool block_demo_override = false;
        if (apply_camera_overrides(cam, block_demo_override)) {
            origin[0] = static_cast<float>(cam.x);
            origin[1] = static_cast<float>(cam.y);
            origin[2] = static_cast<float>(cam.z);
            angles[0] = static_cast<float>(cam.pitch);
            angles[1] = static_cast<float>(cam.yaw);
            angles[2] = static_cast<float>(cam.roll);
            const double out_fov = fov_was_scaled
                                       ? alien_swarm_fov_scaling(aspect, 1.0, cam.fov)
                                       : cam.fov;
            *reinterpret_cast<float*>(vs + cs2::offsets::CViewSetup_Fov) =
                static_cast<float>(std::clamp(out_fov, 1.0, 179.0));

            // Keep viewmodel FOV tracking camera FOV delta (matching CS2's max(vmFov - (pawnFov - fov), 5)).
            auto* vm_fov_ptr = reinterpret_cast<float*>(vs + cs2::offsets::CViewSetup_FovViewmodel);
            const float raw_vm_fov = *vm_fov_ptr;
            if (std::isfinite(raw_vm_fov) && raw_vm_fov > 0.0f && raw_vm_fov < 179.0f) {
                const double vm_fov_43 = fov_was_scaled
                                             ? alien_swarm_inverse_fov_scaling(aspect, 1.0, static_cast<double>(raw_vm_fov))
                                             : static_cast<double>(raw_vm_fov);
                const double new_vm_fov_43 = std::max(vm_fov_43 + (cam.fov - fov_43), 5.0);
                const double out_vm_fov = fov_was_scaled
                                              ? alien_swarm_fov_scaling(aspect, 1.0, new_vm_fov_43)
                                              : new_vm_fov_43;
                *vm_fov_ptr = static_cast<float>(std::clamp(out_vm_fov, 1.0, 179.0));
            }
        }
    }

    g_last_camera = cam;
    vulkan_streams_set_engine_camera(cam, g_mirv_time.get_time());

    // Export camera frame if mirv_camio export or `mirv_streams record cam` is active
    if (!render_service_in_extra_pass()) {
        if (auto* exp = g_mirv_camio.cam_export()) {
            CamData cd{};
            cd.time = g_mirv_time.get_time();
            cd.x_pos = cam.x;
            cd.y_pos = cam.y;
            cd.z_pos = cam.z;
            cd.x_rot = cam.roll;
            cd.y_rot = cam.pitch;
            cd.z_rot = cam.yaw;
            cd.fov = cam.fov;
            exp->write_frame(static_cast<double>(cam.width), static_cast<double>(cam.height), cd);
        }
    }
}

bool install_override_view_demo_site_hook() {
    if (!g_addrs.client_setup_view_demo_site) return false;
    auto* site = reinterpret_cast<uint8_t*>(g_addrs.client_setup_view_demo_site);
    constexpr uint8_t kDemoSiteMid[12] = {
        0x48, 0x8B, 0x38,                   // mov rdi, [rax]
        0x48, 0x8B, 0x07,                   // mov rax, [rdi]
        0xFF, 0x90, 0x50, 0x01, 0x00, 0x00, // call [rax+0x150] (IsPlayingDemo)
    };
    if (site[0] != 0x48 || site[1] != 0x8D || site[2] != 0x05 ||
        std::memcmp(site + 7, kDemoSiteMid, sizeof(kDemoSiteMid)) != 0 ||
        site[19] != 0x84 || site[20] != 0xC0) {
        console::log_info("WARN: OverrideView IsPlayingDemo site bytes mismatch @ %p; using post-OverrideView fallback\n",
                          site);
        return false;
    }

    int32_t disp = 0;
    std::memcpy(&disp, site + 3, sizeof(disp));
    g_pp_engine_to_client = reinterpret_cast<void**>(site + 7 + disp);

    uint8_t patch[19] = {
        0x4C, 0x89, 0xF7,                               // mov rdi, r14 (CViewSetup*)
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,             // movabs rax, &hooked_override_view_demo_site
        0xFF, 0xD0,                                     // call rax
        0x90, 0x90, 0x90, 0x90,                         // nop x4
    };
    const uintptr_t fn_addr = reinterpret_cast<uintptr_t>(&hooked_override_view_demo_site);
    std::memcpy(patch + 5, &fn_addr, sizeof(fn_addr));

    if (!set_mem_prot(site, sizeof(patch), PROT_READ | PROT_WRITE | PROT_EXEC)) {
        console::log_info("ERROR: Failed to unprotect OverrideView IsPlayingDemo site @ %p\n", site);
        return false;
    }
    std::memcpy(site, patch, sizeof(patch));
    __builtin___clear_cache(reinterpret_cast<char*>(site), reinterpret_cast<char*>(site + sizeof(patch)));
    set_mem_prot(site, sizeof(patch), PROT_READ | PROT_EXEC);

    g_demo_site_hooked = true;
    console::log_info("Hooked OverrideView IsPlayingDemo site @ %p\n", site);
    return true;
}

void hooked_make_matrices(void* self) {
    if (auto orig = g_make_matrices_hook.trampoline<MakeMatricesFn>()) {
        orig(self);
    }
    if (!self) return;

    const auto* base = reinterpret_cast<const uint8_t*>(self);
    const auto* vs = base + cs2::offsets::CViewRender_ViewSetup;
    const int32_t w = *reinterpret_cast<const int32_t*>(vs + cs2::offsets::CViewSetup_Width);
    const int32_t h = *reinterpret_cast<const int32_t*>(vs + cs2::offsets::CViewSetup_Height);
    if (w < 320 || h < 240) return;

    const auto* proj = reinterpret_cast<const float*>(base + cs2::offsets::CViewRender_ProjectionMatrix);
    const auto* w2s = reinterpret_cast<const float*>(base + cs2::offsets::CViewRender_WorldToScreenMatrix);

    bool proj_ok = true;
    bool w2s_ok = true;
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(proj[i])) proj_ok = false;
        if (!std::isfinite(w2s[i])) w2s_ok = false;
    }
    if (!w2s_ok) return;
    const double w2s_row3_norm =
        static_cast<double>(w2s[12]) * w2s[12] +
        static_cast<double>(w2s[13]) * w2s[13] +
        static_cast<double>(w2s[14]) * w2s[14];
    if (w2s_row3_norm < 1e-6) return;

    CameraState cam = g_last_camera;
    cam.width = w;
    cam.height = h;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            cam.w2s[r][c] = static_cast<double>(w2s[r * 4 + c]);
            if (proj_ok) {
                cam.proj[r][c] = static_cast<double>(proj[r * 4 + c]);
            }
        }
    }
    cam.has_w2s = true;
    cam.has_proj = proj_ok && (std::abs(cam.proj[0][0]) > 1e-4) && (std::abs(cam.proj[1][1]) > 1e-4);

    static std::atomic<bool> s_logged_mat{false};
    if (!s_logged_mat.exchange(true)) {
        const char* dbg = std::getenv(kEnvDebug);
        if (dbg && std::strcmp(dbg, "1") == 0) {
            double analytic[4][4];
            CameraState no_w2s = cam;
            no_w2s.has_w2s = false;
            CampathDrawer::build_world_to_screen(no_w2s, analytic);
            console::log_info("[MATDBG] w=%d h=%d aspect=%.4f fov43=%.2f proj=(%.4f, %.4f)\n"
                              "  CS2 w2s[0]=(%.4f, %.4f, %.4f, %.4f)\n"
                              "  CS2 w2s[1]=(%.4f, %.4f, %.4f, %.4f)\n"
                              "  CS2 w2s[3]=(%.4f, %.4f, %.4f, %.4f)\n"
                              "  ANA w2s[0]=(%.4f, %.4f, %.4f, %.4f)\n"
                              "  ANA w2s[1]=(%.4f, %.4f, %.4f, %.4f)\n"
                              "  ANA w2s[3]=(%.4f, %.4f, %.4f, %.4f)\n",
                              w, h, cam.aspect_ratio, cam.fov, cam.proj[0][0], cam.proj[1][1],
                              cam.w2s[0][0], cam.w2s[0][1], cam.w2s[0][2], cam.w2s[0][3],
                              cam.w2s[1][0], cam.w2s[1][1], cam.w2s[1][2], cam.w2s[1][3],
                              cam.w2s[3][0], cam.w2s[3][1], cam.w2s[3][2], cam.w2s[3][3],
                              analytic[0][0], analytic[0][1], analytic[0][2], analytic[0][3],
                              analytic[1][0], analytic[1][1], analytic[1][2], analytic[1][3],
                              analytic[3][0], analytic[3][1], analytic[3][2], analytic[3][3]);
        }
    }

    g_last_camera = cam;
    vulkan_streams_set_engine_camera(cam, g_mirv_time.get_time());
}

void install_view_render_hook() {
    if (g_view_render_hooked.load()) return;
    if (!g_addrs.client_setup_view && !g_addrs.client_setup_view_demo_site &&
        !g_addrs.client_view_render_make_matrices) return;
    if (g_view_render_hooked.exchange(true)) return;

    install_override_view_demo_site_hook();
    if (g_addrs.client_setup_view) {
        if (g_override_view_hook.install(reinterpret_cast<void*>(g_addrs.client_setup_view),
                                         reinterpret_cast<void*>(&hooked_override_view))) {
            console::log_info("Hooked ClientModeShared::OverrideView @ %p\n",
                              reinterpret_cast<void*>(g_addrs.client_setup_view));
        } else {
            console::log_info("ERROR: Failed to hook ClientModeShared::OverrideView @ %p\n",
                              reinterpret_cast<void*>(g_addrs.client_setup_view));
        }
    }
    if (g_addrs.client_view_render_make_matrices) {
        if (g_make_matrices_hook.install(reinterpret_cast<void*>(g_addrs.client_view_render_make_matrices),
                                         reinterpret_cast<void*>(&hooked_make_matrices))) {
            console::log_info("Hooked CViewRender::MakeMatrices @ %p\n",
                              reinterpret_cast<void*>(g_addrs.client_view_render_make_matrices));
        } else {
            console::log_info("ERROR: Failed to hook CViewRender::MakeMatrices @ %p\n",
                              reinterpret_cast<void*>(g_addrs.client_view_render_make_matrices));
        }
    }
}

// ---------------------------------------------------------------------------
// Tier0 / CCvar attachment helper
// ---------------------------------------------------------------------------
void try_attach_cvar(void* icvar_ptr) {
    std::lock_guard<std::mutex> lk(g_cvar_mutex);
    if (!g_tier0_handle && g_real_dlopen) {
        g_tier0_handle = g_real_dlopen("libtier0.so", RTLD_NOLOAD | RTLD_NOW);
    }
    if (g_tier0_handle || icvar_ptr) {
        console::attach_tier0(g_tier0_handle, icvar_ptr);
    }
    if (icvar_ptr) {
        g_cvar_attached.store(true, std::memory_order_release);
        if (!g_commands_registered.exchange(true)) {
            console::register_all_commands();
        }
    }
}

void probe_engine_interfaces() {
    if (!g_engine2_handle && g_real_dlopen) {
        g_engine2_handle = g_real_dlopen("libengine2.so", RTLD_NOLOAD | RTLD_NOW);
    }
    if (!g_engine2_handle || !g_real_dlsym) return;
    auto ci = reinterpret_cast<cs2::CreateInterfaceFn>(g_real_dlsym(g_engine2_handle, "CreateInterface"));
    if (!ci) return;
    if (!g_game_ui_service) {
        if (void* ptr = ci("GameUIService_001", nullptr)) {
            g_game_ui_service = cs2::GameUIServiceWrap(ptr);
            console::log_info("Captured GameUIService_001 @ %p\n", ptr);
        }
    }
    if (!g_engine_client) {
        if (void* ptr = ci("Source2EngineToClient001", nullptr)) {
            g_engine_client = cs2::EngineClientWrap(ptr);
            console::log_info("Captured Source2EngineToClient001 @ %p\n", ptr);
        }
    }
}

void probe_tier0_cvar() {
    void* tier0_h = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_cvar_mutex);
        if (!g_tier0_handle && g_real_dlopen) {
            g_tier0_handle = g_real_dlopen("libtier0.so", RTLD_NOLOAD | RTLD_NOW);
        }
        tier0_h = g_tier0_handle;
    }
    if (!tier0_h || !g_real_dlsym) return;
    if (g_cvar_attached.load(std::memory_order_acquire)) {
        // Ensure tier0 symbols (Msg / MemAlloc / CUtlString) are attached even if
        // VEngineCvar007 arrived before libtier0.so handle was captured.
        try_attach_cvar(nullptr);
        return;
    }

    // 1. Check exported global g_pCVar pointer
    if (void** pp = reinterpret_cast<void**>(g_real_dlsym(tier0_h, "g_pCVar"))) {
        if (*pp) {
            try_attach_cvar(*pp);
            return;
        }
    }
    // 2. Try CreateInterface("VEngineCvar007", nullptr)
    if (auto ci = reinterpret_cast<cs2::CreateInterfaceFn>(g_real_dlsym(tier0_h, "CreateInterface"))) {
        if (void* ptr = ci("VEngineCvar007", nullptr)) {
            try_attach_cvar(ptr);
        }
    }
}

// ---------------------------------------------------------------------------
// CreateInterface 64-slot trampoline pool (distinguishes every Source 2 .so)
// ---------------------------------------------------------------------------
constexpr size_t kMaxCreateIfaceSlots = 64;
std::mutex g_ci_mutex;
std::array<cs2::CreateInterfaceFn, kMaxCreateIfaceSlots> g_real_create_ifaces{};
size_t g_ci_slot_count = 0;

void on_interface_created(const char* name, void* ptr) {
    if (!name || !ptr) return;
    if (std::strcmp(name, "VEngineCvar007") == 0) {
        try_attach_cvar(ptr);
    } else if (std::strcmp(name, "Source2EngineToClient001") == 0) {
        if (!g_engine_client) {
            g_engine_client = cs2::EngineClientWrap(ptr);
            console::log_info("Captured Source2EngineToClient001 @ %p\n", ptr);
        }
        probe_tier0_cvar();
        probe_engine_interfaces();
    } else if (std::strcmp(name, "GameUIService_001") == 0) {
        if (!g_game_ui_service) {
            g_game_ui_service = cs2::GameUIServiceWrap(ptr);
            console::log_info("Captured GameUIService_001 @ %p\n", ptr);
        }
    } else if (std::strcmp(name, "VFileSystem017") == 0) {
        install_filesystem_hooks(ptr);
    } else if (std::strcmp(name, "Source2Client002") == 0) {
        install_source2client_hooks(ptr);
    } else if (std::strcmp(name, "SceneSystem_002") == 0) {
        if (!g_scenesys_iface_hooked.exchange(true)) {
            hook_scenesystem_multipass(ptr);
        }
    }
}

template <size_t Slot>
void* create_iface_trampoline(const char* name, int* return_code) {
    auto real_fn = g_real_create_ifaces[Slot];
    if (!real_fn) return nullptr;
    void* ptr = real_fn(name, return_code);
    if (g_active.load(std::memory_order_acquire) && ptr && name) {
        on_interface_created(name, ptr);
    }
    return ptr;
}

template <size_t... Is>
constexpr std::array<cs2::CreateInterfaceFn, sizeof...(Is)> make_ci_table(std::index_sequence<Is...>) {
    return {&create_iface_trampoline<Is>...};
}

const auto kCiTrampolines = make_ci_table(std::make_index_sequence<kMaxCreateIfaceSlots>{});

void* wrap_create_interface(void* real_sym) {
    if (!real_sym) return nullptr;
    auto fn = reinterpret_cast<cs2::CreateInterfaceFn>(real_sym);
    std::lock_guard<std::mutex> lk(g_ci_mutex);
    for (size_t i = 0; i < g_ci_slot_count; ++i) {
        if (g_real_create_ifaces[i] == fn) {
            return reinterpret_cast<void*>(kCiTrampolines[i]);
        }
    }
    if (g_ci_slot_count >= kMaxCreateIfaceSlots) return real_sym;
    size_t idx = g_ci_slot_count++;
    g_real_create_ifaces[idx] = fn;
    return reinterpret_cast<void*>(kCiTrampolines[idx]);
}

// ---------------------------------------------------------------------------
// Module load event dispatcher
// ---------------------------------------------------------------------------
std::mutex g_mod_mutex;

void on_module_loaded(const char* filename, void* handle) {
    if (!filename || !handle) return;
    std::string base = basename_of(filename);
    std::lock_guard<std::mutex> lk(g_mod_mutex);

    if (base == "libtier0.so") {
        {
            std::lock_guard<std::mutex> cvar_lk(g_cvar_mutex);
            g_tier0_handle = handle;
        }
        if (!g_addrs.resolved_tier0) resolve_loaded_module("libtier0.so");
        probe_tier0_cvar();
    } else if (base == "libfilesystem_stdio.so") {
        try_hook_steam_storage();
        probe_filesystem_interface(handle);
    } else if (base == "libsteam_api.so") {
        try_hook_steam_storage(handle);
    } else if (base == "libengine2.so") {
        g_engine2_handle = handle;
        try_hook_steam_storage();
        probe_filesystem_interface(nullptr);
        if (!g_addrs.resolved_engine2) resolve_loaded_module("libengine2.so");
        probe_tier0_cvar();
        probe_engine_interfaces();
        if (!g_engine_hooks_installed.exchange(true)) {
            hook_render_service();
            mirv_commands_install_engine_hooks();
        }
    } else if (base == "libclient.so") {
        if (!g_addrs.resolved_client) resolve_loaded_module("libclient.so");
        install_view_render_hook();
        if (!g_client_hooks_installed.exchange(true)) {
            hook_client_smoke_desc();
            mirv_commands_install_client_hooks();
        }
    } else if (base == "libscenesystem.so") {
        if (!g_addrs.resolved_scenesystem) resolve_loaded_module("libscenesystem.so");
        if (!g_scenesys_hooks_installed.exchange(true)) {
            hook_scene_system();
            hook_scenesystem_multipass(nullptr);
        }
    } else if (base == "librendersystemvulkan.so") {
        if (!g_addrs.resolved_vulkan) resolve_loaded_module("librendersystemvulkan.so");
        hook_rendersystem_vulkan_multipass();
    } else if (base == "libparticles.so") {
        if (!g_addrs.resolved_particles) resolve_loaded_module("libparticles.so");
        if (!g_particles_hooks_installed.exchange(true)) {
            hook_particles_desc();
        }
    } else if (base == "libschemasystem.so") {
        if (!g_addrs.resolved_schemasystem) resolve_loaded_module("libschemasystem.so");
    } else if (base == "libpanorama.so") {
        if (!g_addrs.resolved_panorama) resolve_loaded_module("libpanorama.so");
    } else if (base.rfind("libSDL3.so", 0) == 0) {
        if (!g_sdl_hooked.exchange(true)) {
            hook_sdl3(handle);
        }
    }
}

// ---------------------------------------------------------------------------
// Process identity & VAC -insecure safety gate
// ---------------------------------------------------------------------------
std::vector<std::string> read_self_cmdline() {
    std::vector<std::string> out;
    if (!g_real_open) return out;
    int fd = g_real_open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return out;
    std::string buf;
    char tmp[1024];
    ssize_t n;
    while ((n = read(fd, tmp, sizeof(tmp))) > 0) {
        buf.append(tmp, static_cast<size_t>(n));
    }
    close(fd);
    size_t start = 0;
    while (start < buf.size()) {
        size_t nul = buf.find('\0', start);
        if (nul == std::string::npos) nul = buf.size();
        out.emplace_back(buf.substr(start, nul - start));
        start = nul + 1;
    }
    return out;
}

__attribute__((constructor))
void hinaww_constructor() {
    ensure_real_syms();

    auto argv = read_self_cmdline();
    if (argv.empty()) return;

    std::string proc_name = basename_of(argv[0].c_str());
    bool force_init = (std::getenv("HINAWW_FORCE_INIT") && std::strcmp(std::getenv("HINAWW_FORCE_INIT"), "1") == 0);
    if (proc_name != "cs2" && !force_init) {
        // Stay completely dormant in wrapper shells, steam-runtime helpers, ffmpeg, etc.
        return;
    }

    // Strict VAC safety guard: refuse to hook unless -insecure is on the command line
    bool has_insecure = force_init;
    for (size_t i = 1; i < argv.size(); ++i) {
        if (argv[i] == "-insecure") {
            has_insecure = true;
        } else if (argv[i] == "-afxDisableSteamStorage") {
            g_disable_steam_storage = true;
        }
    }
    if (const char* env_usrlocal = std::getenv(kEnvUsrLocalCsgo); env_usrlocal && *env_usrlocal) {
        g_usrlocal_csgo = env_usrlocal;
        g_disable_steam_storage = true;
    }

    std::string log_path;
    if (const char* env_log = std::getenv(kEnvLogPath)) {
        if (*env_log) log_path = env_log;
    }
    if (log_path.empty()) {
        if (const char* home = std::getenv("HOME")) {
            if (*home) log_path = std::string(home) + "/.cache/hinaww/hinaww.log";
        }
    }
    if (!log_path.empty()) {
        console::set_log_file(log_path);
    }

    if (!has_insecure) {
        std::fprintf(stderr, "[HINAWW] SAFETY GUARD: CS2 was launched without -insecure. Hook disabled.\n");
        console::log_info("SAFETY GUARD: CS2 was launched without -insecure. Hook disabled.\n");
        return;
    }

    g_active.store(true, std::memory_order_release);
    console::log_info("%s v%s initialized (pid=%d, ffmpeg=%s, sniper=%s)\n",
                      kAppTitle, kAppVersion, static_cast<int>(getpid()),
                      default_system_ffmpeg_path().c_str(),
                      detect_system_ffmpeg_prefix().size() > 1 ? "yes" : "no");
    if (!g_usrlocal_csgo.empty()) {
        console::log_info("Isolated CS2 config folder active (USRLOCALCSGO=%s)\n", g_usrlocal_csgo.c_str());
    }

    // Check modules already mapped at startup via DT_NEEDED
    if (g_real_dlopen) {
        if (void* h = g_real_dlopen("libtier0.so", RTLD_NOLOAD | RTLD_NOW)) {
            on_module_loaded("libtier0.so", h);
        }
        if (void* h = g_real_dlopen("libsteam_api.so", RTLD_NOLOAD | RTLD_NOW)) {
            on_module_loaded("libsteam_api.so", h);
        }
        if (void* h = g_real_dlopen("libfilesystem_stdio.so", RTLD_NOLOAD | RTLD_NOW)) {
            on_module_loaded("libfilesystem_stdio.so", h);
        }
        if (void* h = g_real_dlopen("libSDL3.so.0", RTLD_NOLOAD | RTLD_NOW)) {
            on_module_loaded("libSDL3.so.0", h);
        }
    }
}

__attribute__((destructor))
void hinaww_destructor() {
    if (!g_active.exchange(false, std::memory_order_acq_rel)) return;
    console::log_info("HINAWW shutting down cleanly...\n");
    // Only flush active streams/files; do NOT call into CS2's CCvar or Vulkan device
    // during process exit because CS2 may have already unloaded libtier0 / Vulkan.
    StreamsManager::instance().record_end(false);
    g_mirv_camio.shutdown();
}

} // namespace

namespace hinaww {

bool is_console_visible() {
    if (!g_game_ui_service) {
        probe_engine_interfaces();
    }
    return g_game_ui_service ? g_game_ui_service.console_is_visible() : false;
}

} // namespace hinaww

// ===========================================================================
// Exported LD_PRELOAD interposers (explicit default visibility!)
// ===========================================================================
extern "C" {

__attribute__((visibility("default")))
void* dlopen(const char* filename, int flags) {
    ensure_real_syms();
    if (!g_real_dlopen) return nullptr;
    void* handle = g_real_dlopen(filename, flags);
    if (handle && filename && g_active.load(std::memory_order_acquire)) {
        on_module_loaded(filename, handle);
    }
    return handle;
}

__attribute__((visibility("default")))
void* dlsym(void* handle, const char* symbol) {
    ensure_real_syms();
    if (!g_real_dlsym) return nullptr;
    void* sym = g_real_dlsym(handle, symbol);
    if (!sym || !g_active.load(std::memory_order_acquire)) {
        return sym;
    }

    if (std::strcmp(symbol, "vkGetInstanceProcAddr") == 0) {
        if (is_vulkan_loader_symbol(sym)) {
            g_real_vk_gipa.store(reinterpret_cast<PFN_vkGetInstanceProcAddr>(sym), std::memory_order_release);
            return reinterpret_cast<void*>(&hinaww_vkGetInstanceProcAddr);
        }
        return sym;
    }
    if (std::strcmp(symbol, "vkGetDeviceProcAddr") == 0) {
        if (is_vulkan_loader_symbol(sym)) {
            g_real_vk_gdpa.store(reinterpret_cast<PFN_vkGetDeviceProcAddr>(sym), std::memory_order_release);
            return reinterpret_cast<void*>(&hinaww_vkGetDeviceProcAddr);
        }
        return sym;
    }
    if (starts_with(symbol, "SDL_")) {
        if (is_sdl3_symbol(sym)) {
            return sdl3_intercept_dlsym(symbol, sym);
        }
        return sym;
    }
    if (std::strcmp(symbol, "CreateInterface") == 0) {
        return wrap_create_interface(sym);
    }
    return sym;
}

__attribute__((visibility("default")))
int open(const char* pathname, int flags, ...) {
    ensure_real_syms();
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!g_real_open) return -1;
    if (g_active.load(std::memory_order_acquire)) {
        std::string rewritten = wav_redirect_rewrite(pathname);
        if (!rewritten.empty()) {
            return (flags & (O_CREAT | O_TMPFILE))
                       ? g_real_open(rewritten.c_str(), flags, mode)
                       : g_real_open(rewritten.c_str(), flags);
        }
    }
    return (flags & (O_CREAT | O_TMPFILE))
               ? g_real_open(pathname, flags, mode)
               : g_real_open(pathname, flags);
}

__attribute__((visibility("default")))
int open64(const char* pathname, int flags, ...) {
    ensure_real_syms();
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    auto fn = g_real_open64 ? g_real_open64 : g_real_open;
    if (!fn) return -1;
    if (g_active.load(std::memory_order_acquire)) {
        std::string rewritten = wav_redirect_rewrite(pathname);
        if (!rewritten.empty()) {
            return (flags & (O_CREAT | O_TMPFILE))
                       ? fn(rewritten.c_str(), flags, mode)
                       : fn(rewritten.c_str(), flags);
        }
    }
    return (flags & (O_CREAT | O_TMPFILE))
               ? fn(pathname, flags, mode)
               : fn(pathname, flags);
}

__attribute__((visibility("default")))
FILE* fopen(const char* pathname, const char* mode) {
    ensure_real_syms();
    if (!g_real_fopen) return nullptr;
    if (pathname && g_active.load(std::memory_order_acquire)) {
        std::string rewritten = wav_redirect_rewrite(pathname);
        if (!rewritten.empty()) {
            return g_real_fopen(rewritten.c_str(), mode);
        }
    }
    return g_real_fopen(pathname, mode);
}

__attribute__((visibility("default")))
FILE* fopen64(const char* pathname, const char* mode) {
    ensure_real_syms();
    auto fn = g_real_fopen64 ? g_real_fopen64 : g_real_fopen;
    if (!fn) return nullptr;
    if (pathname && g_active.load(std::memory_order_acquire)) {
        std::string rewritten = wav_redirect_rewrite(pathname);
        if (!rewritten.empty()) {
            return fn(rewritten.c_str(), mode);
        }
    }
    return fn(pathname, mode);
}

} // extern "C"
