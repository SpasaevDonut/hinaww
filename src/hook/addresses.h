#pragma once

#include "hook/linux_hooks.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace hinaww {

// Resolved runtime addresses & vtables across native Linux CS2 shared objects.
struct ResolvedAddresses {
    // libtier0.so
    void** tier0_cvar_vtable = nullptr;

    // libengine2.so
    void** engine_client_vtable = nullptr;
    void** engine_demo_player_vtable = nullptr;
    void** engine_game_ui_vtable = nullptr;
    void** engine_render_service_vtable = nullptr;
    void** engine_net_game_client_vtable = nullptr;
    void** engine_packet_entities_filter_vtable = nullptr;
    uintptr_t engine_on_client_output = 0;       // CRenderService::OnClientOutput
    uintptr_t engine_advance_time = 0;           // AdvanceTime
    uintptr_t engine_host_state_quit = 0;        // HostStateRequest::Start

    // libclient.so
    void** client_source2client_vtable = nullptr;
    void** client_view_render_vtable = nullptr;
    void** client_game_event_mgr_vtable = nullptr;
    void** client_entity_system_vtable = nullptr;
    void** client_player_controller_vtable = nullptr;
    void** client_player_pawn_vtable = nullptr;
    void** client_observer_pawn_vtable = nullptr;
    void** client_demo_controller_vtable = nullptr;
    void** client_env_sky_vtable = nullptr;
    void** client_hud_death_notice_vtable = nullptr;
    void** client_scoreboard_vtable = nullptr;
    void** client_smoke_vol_desc_vtable = nullptr;

    uintptr_t client_setup_view = 0;             // CViewRender::SetUpView
    uintptr_t client_setup_view_demo_site = 0;   // IsPlayingDemo call site in SetUpView
    uintptr_t client_view_render_make_matrices = 0;
    uintptr_t client_render_smokes = 0;
    uintptr_t client_flash_max_alpha = 0;
    uintptr_t client_scope_overlay = 0;
    uintptr_t client_viewmodel_func = 0;
    uintptr_t client_viewmodel_hand_func = 0;

    // libscenesystem.so
    void** scenesys_vtable = nullptr;
    void** scenesys_base_desc_vtable = nullptr;
    void** scenesys_anim_desc_vtable = nullptr;
    void** scenesys_agg_desc_vtable = nullptr;
    void** scenesys_skybox_desc_vtable = nullptr;
    void** scenesys_6face_sky_desc_vtable = nullptr;
    void** scenesys_decal_desc_vtable = nullptr;
    void** scenesys_instanced_desc_vtable = nullptr;
    void** scenesys_clutter_desc_vtable = nullptr;
    void** scenesys_meshbuilder_desc_vtable = nullptr;
    uintptr_t scenesys_wait_render = 0;          // CSceneSystem::WaitForRenderingToComplete
    uintptr_t scenesys_frame_update = 0;         // CSceneSystem::FrameUpdate
    uintptr_t scenesys_sort_scene_data = 0;      // CSceneLayer::SortSceneData
    uintptr_t scenesys_draw_scene_data = 0;      // CSceneSystem::DrawSceneData

    // librendersystemvulkan.so
    void** rvk_ctx_vtable = nullptr;
    void** rvk_swcl_vtable = nullptr;
    void** rvk_device_vtable = nullptr;
    void** rvk_swapchain_vtable = nullptr;
    uintptr_t rvk_swcl_commit = 0;
    uintptr_t rvk_swcl_lock_cb = 0;
    uintptr_t rvk_swcl_unlock_cb = 0;
    uintptr_t rvk_swcl_queue_callback = 0;
    uintptr_t rvk_execute_cmd_stream = 0;

    // libparticles.so
    void** particles_desc_vtable = nullptr;

    // libschemasystem.so
    void** schema_system_vtable = nullptr;

    // libpanorama.so
    void** panorama_toplevel_vtable = nullptr;

    // Module resolution status flags
    bool resolved_tier0 = false;
    bool resolved_engine2 = false;
    bool resolved_client = false;
    bool resolved_scenesystem = false;
    bool resolved_vulkan = false;
    bool resolved_particles = false;
    bool resolved_schemasystem = false;
    bool resolved_panorama = false;
};

extern ResolvedAddresses g_addrs;

// Resolve per-module addresses (either from already-loaded module or given ElfModule for tests).
bool resolve_tier0(const ElfModule& mod);
bool resolve_engine2(const ElfModule& mod);
bool resolve_client(const ElfModule& mod);
bool resolve_scenesystem(const ElfModule& mod);
bool resolve_rendersystem_vulkan(const ElfModule& mod);
bool resolve_particles(const ElfModule& mod);
bool resolve_schemasystem(const ElfModule& mod);
bool resolve_panorama(const ElfModule& mod);

// Convenience: open loaded module by name and resolve.
bool resolve_loaded_module(const char* soname);

} // namespace hinaww
