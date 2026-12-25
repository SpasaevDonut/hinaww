#include "hook/addresses.h"
#include "hook/cs2_sdk.h"

#include <cstring>

namespace hinaww {

ResolvedAddresses g_addrs;

namespace {

uintptr_t find_func_by_string(const ElfModule& mod, const char* str, bool exact = true) {
    auto strs = mod.find_strings(str, exact);
    if (strs.empty()) return 0;
    auto xrefs = mod.find_rip_xrefs(strs);
    if (xrefs.empty()) return 0;
    return mod.find_function_start(xrefs[0]);
}

} // namespace

bool resolve_tier0(const ElfModule& mod) {
    if (!mod.is_valid()) return false;
    g_addrs.tier0_cvar_vtable = mod.find_primary_vtable("5CCvar");
    g_addrs.resolved_tier0 = (g_addrs.tier0_cvar_vtable != nullptr);
    return g_addrs.resolved_tier0;
}

bool resolve_engine2(const ElfModule& mod) {
    if (!mod.is_valid()) return false;

    g_addrs.engine_client_vtable = mod.find_primary_vtable("13CEngineClient");
    g_addrs.engine_demo_player_vtable = mod.find_primary_vtable("11CDemoPlayer");
    g_addrs.engine_game_ui_vtable = mod.find_primary_vtable("14CGameUIService");
    g_addrs.engine_render_service_vtable = mod.find_primary_vtable("14CRenderService");
    g_addrs.engine_net_game_client_vtable = mod.find_primary_vtable("18CNetworkGameClient");
    g_addrs.engine_packet_entities_filter_vtable = mod.find_primary_vtable("20PacketEntitiesFilter");

    g_addrs.engine_on_client_output = find_func_by_string(mod, "RenderService::OnClientOutput", true);
    if (!g_addrs.engine_on_client_output) {
        g_addrs.engine_on_client_output = find_func_by_string(mod, "OnClientOutput", true);
    }

    g_addrs.engine_advance_time = find_func_by_string(mod, "AdvanceTime ticks this frame", false);
    g_addrs.engine_host_state_quit = find_func_by_string(mod, "HostStateRequest::Start(HSR_QUIT)\n", true);

    g_addrs.resolved_engine2 =
        g_addrs.engine_client_vtable != nullptr &&
        g_addrs.engine_demo_player_vtable != nullptr &&
        g_addrs.engine_on_client_output != 0;
    return g_addrs.resolved_engine2;
}

bool resolve_client(const ElfModule& mod) {
    if (!mod.is_valid()) return false;

    g_addrs.client_source2client_vtable = mod.find_primary_vtable("14CSource2Client");
    g_addrs.client_view_render_vtable = mod.find_primary_vtable("11CViewRender");
    g_addrs.client_game_event_mgr_vtable = mod.find_primary_vtable("17CGameEventManager");
    g_addrs.client_entity_system_vtable = mod.find_primary_vtable("17CGameEntitySystem");
    g_addrs.client_player_controller_vtable = mod.find_primary_vtable("19CCSPlayerController");
    g_addrs.client_player_pawn_vtable = mod.find_primary_vtable("14C_CSPlayerPawn");
    g_addrs.client_observer_pawn_vtable = mod.find_primary_vtable("16C_CSObserverPawn");
    g_addrs.client_demo_controller_vtable = mod.find_primary_vtable("17CCSDemoController");
    g_addrs.client_env_sky_vtable = mod.find_primary_vtable("8C_EnvSky");
    g_addrs.client_hud_death_notice_vtable = mod.find_primary_vtable("20CCSGO_HudDeathNotice");
    g_addrs.client_scoreboard_vtable = mod.find_primary_vtable("16CCSGO_Scoreboard");
    g_addrs.client_smoke_vol_desc_vtable = mod.find_primary_vtable("27CSmokeVolumeSceneObjectDesc");

    // Resolve CViewRender::MakeMatrices via RTTI vtable[4]
    auto vr_vts = mod.find_vtable("11CViewRender");
    for (const auto& vt : vr_vts) {
        if (vt.top_offset == 0 && vt.entries.size() > cs2::vidx::CViewRender_MakeMatrices) {
            g_addrs.client_view_render_make_matrices = vt.entries[cs2::vidx::CViewRender_MakeMatrices];
            break;
        }
    }

    // Resolve ClientModeShared::OverrideView via RTTI vtable[16] (offset 0x80)
    auto cm_vts = mod.find_vtable("16ClientModeShared");
    for (const auto& vt : cm_vts) {
        if (vt.top_offset == 0 && vt.entries.size() > 16) {
            g_addrs.client_setup_view = vt.entries[16];
            break;
        }
    }

    // Also resolve IsPlayingDemo site inside OverrideView (fallback for client_setup_view)
    auto hits = mod.find_pattern("48 8B 38 48 8B 07 FF 90 50 01 00 00 84 C0 74 ? 48 8B 05 ? ? ? ? 66 0F EF C9 F3 0F 10 40 58", 4);
    if (!hits.empty()) {
        // Back up 7 bytes to the `lea rax, [rip+...]` loading &g_pEngineToClient
        g_addrs.client_setup_view_demo_site = hits[0] - 7;
        if (!g_addrs.client_setup_view) {
            g_addrs.client_setup_view = mod.find_function_start(hits[0], 0x2000);
        }
    }

    // Secondary optional features
    g_addrs.client_render_smokes = find_func_by_string(mod, "Unable to render more than %d smokes.\n", true);
    g_addrs.client_scope_overlay = find_func_by_string(mod, "sniper_scope", true);
    g_addrs.client_flash_max_alpha = find_func_by_string(mod, "m_flFlashMaxAlpha", true);
    g_addrs.client_viewmodel_hand_func = find_func_by_string(mod, "cl_prefer_lefthanded", true);

    g_addrs.resolved_client =
        g_addrs.client_source2client_vtable != nullptr &&
        g_addrs.client_view_render_vtable != nullptr &&
        g_addrs.client_view_render_make_matrices != 0;
    return g_addrs.resolved_client;
}

bool resolve_scenesystem(const ElfModule& mod) {
    if (!mod.is_valid()) return false;

    g_addrs.scenesys_vtable = mod.find_primary_vtable("12CSceneSystem");
    g_addrs.scenesys_base_desc_vtable = mod.find_primary_vtable("20CBaseSceneObjectDesc");
    g_addrs.scenesys_anim_desc_vtable = mod.find_primary_vtable("26CAnimatableSceneObjectDesc");
    g_addrs.scenesys_agg_desc_vtable = mod.find_primary_vtable("25CAggregateSceneObjectDesc");
    g_addrs.scenesys_skybox_desc_vtable = mod.find_primary_vtable("17CSkyBoxObjectDesc");
    g_addrs.scenesys_6face_sky_desc_vtable = mod.find_primary_vtable("22C6FaceSkyboxObjectDesc");
    g_addrs.scenesys_decal_desc_vtable = mod.find_primary_vtable("30CProjectedDecalSceneObjectDesc");
    g_addrs.scenesys_instanced_desc_vtable = mod.find_primary_vtable("29CInstancedMeshSceneObjectDesc");
    g_addrs.scenesys_clutter_desc_vtable = mod.find_primary_vtable("23CClutterSceneObjectDesc");
    g_addrs.scenesys_meshbuilder_desc_vtable = mod.find_primary_vtable("27CMeshBuilderSceneObjectDesc");

    auto ss_vts = mod.find_vtable("12CSceneSystem");
    for (const auto& vt : ss_vts) {
        if (vt.top_offset == 0) {
            if (vt.entries.size() > cs2::vidx::CSceneSystem_WaitForRenderingToComplete)
                g_addrs.scenesys_wait_render = vt.entries[cs2::vidx::CSceneSystem_WaitForRenderingToComplete];
            if (vt.entries.size() > cs2::vidx::CSceneSystem_FrameUpdate)
                g_addrs.scenesys_frame_update = vt.entries[cs2::vidx::CSceneSystem_FrameUpdate];
            break;
        }
    }

    g_addrs.scenesys_sort_scene_data = find_func_by_string(mod, "%s:%s after sort (%s %s)\n", true);
    g_addrs.scenesys_draw_scene_data = find_func_by_string(mod, "RenderLayerDrawListPart", true);

    g_addrs.resolved_scenesystem =
        g_addrs.scenesys_vtable != nullptr &&
        g_addrs.scenesys_wait_render != 0 &&
        g_addrs.scenesys_frame_update != 0;
    return g_addrs.resolved_scenesystem;
}

bool resolve_rendersystem_vulkan(const ElfModule& mod) {
    if (!mod.is_valid()) return false;

    g_addrs.rvk_ctx_vtable = mod.find_primary_vtable("20CRenderContextVulkan");
    g_addrs.rvk_swcl_vtable = mod.find_primary_vtable("41CRenderContextVulkan_SoftwareCommandLists");
    g_addrs.rvk_device_vtable = mod.find_primary_vtable("19CRenderDeviceVulkan");
    g_addrs.rvk_swapchain_vtable = mod.find_primary_vtable("16CSwapChainVulkan");

    auto swcl_vts = mod.find_vtable("41CRenderContextVulkan_SoftwareCommandLists");
    for (const auto& vt : swcl_vts) {
        if (vt.top_offset == 0 && vt.entries.size() > cs2::vidx::SWCL_QueueCallback) {
            g_addrs.rvk_swcl_commit = vt.entries[cs2::vidx::SWCL_Commit];
            g_addrs.rvk_swcl_lock_cb = vt.entries[cs2::vidx::SWCL_LockDynamicConstantBuffer];
            g_addrs.rvk_swcl_unlock_cb = vt.entries[cs2::vidx::SWCL_UnlockDynamicConstantBuffer];
            g_addrs.rvk_swcl_queue_callback = vt.entries[cs2::vidx::SWCL_QueueCallback];
            break;
        }
    }

    // Resolve CRenderThreadVulkan::ExecuteCommandStream via its unique command-stream opcode decoder loop:
    //   movzwl (%r14), %ebx; lea 0x4(%r14), %r12; and $0x7fff, %bx
    auto exec_hits = mod.find_pattern("41 0F B7 1E 4D 8D 66 04 66 81 E3 FF 7F", 2);
    if (!exec_hits.empty()) {
        g_addrs.rvk_execute_cmd_stream = mod.find_function_start(exec_hits[0], 0x200);
    }

    g_addrs.resolved_vulkan =
        g_addrs.rvk_swcl_vtable != nullptr &&
        g_addrs.rvk_swcl_commit != 0 &&
        g_addrs.rvk_swcl_queue_callback != 0;
    return g_addrs.resolved_vulkan;
}

bool resolve_particles(const ElfModule& mod) {
    if (!mod.is_valid()) return false;
    g_addrs.particles_desc_vtable = mod.find_primary_vtable("19CParticleObjectDesc");
    g_addrs.resolved_particles = (g_addrs.particles_desc_vtable != nullptr);
    return g_addrs.resolved_particles;
}

bool resolve_schemasystem(const ElfModule& mod) {
    if (!mod.is_valid()) return false;
    g_addrs.schema_system_vtable = mod.find_primary_vtable("13CSchemaSystem");
    g_addrs.resolved_schemasystem = (g_addrs.schema_system_vtable != nullptr);
    return g_addrs.resolved_schemasystem;
}

bool resolve_panorama(const ElfModule& mod) {
    if (!mod.is_valid()) return false;
    g_addrs.panorama_toplevel_vtable = mod.find_primary_vtable("N8panorama22CTopLevelWindowSource2E");
    g_addrs.resolved_panorama = (g_addrs.panorama_toplevel_vtable != nullptr);
    return g_addrs.resolved_panorama;
}

bool resolve_loaded_module(const char* soname) {
    if (!soname) return false;
    ElfModule mod;
    if (!mod.open_loaded(soname)) return false;

    if (std::strstr(soname, "libtier0.so")) return resolve_tier0(mod);
    if (std::strstr(soname, "libengine2.so")) return resolve_engine2(mod);
    if (std::strstr(soname, "libclient.so")) return resolve_client(mod);
    if (std::strstr(soname, "libscenesystem.so")) return resolve_scenesystem(mod);
    if (std::strstr(soname, "librendersystemvulkan.so")) return resolve_rendersystem_vulkan(mod);
    if (std::strstr(soname, "libparticles.so")) return resolve_particles(mod);
    if (std::strstr(soname, "libschemasystem.so")) return resolve_schemasystem(mod);
    if (std::strstr(soname, "libpanorama.so")) return resolve_panorama(mod);
    return false;
}

} // namespace hinaww
