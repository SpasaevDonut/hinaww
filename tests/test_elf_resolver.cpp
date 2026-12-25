#include "hook/addresses.h"
#include "hook/linux_hooks.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>

using namespace hinaww;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                   \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));         \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (0)

bool file_ok(const std::string& p) {
    struct stat st{};
    return stat(p.c_str(), &st) == 0;
}

} // namespace

int main() {
    const std::string cs2_game = "/mnt/filedump/SteamLibrary/steamapps/common/Counter-Strike Global Offensive/game";
    const std::string bin_dir = cs2_game + "/bin/linuxsteamrt64";
    const std::string csgo_bin = cs2_game + "/csgo/bin/linuxsteamrt64";

    if (!file_ok(bin_dir + "/libengine2.so")) {
        std::printf("SKIP: CS2 Linux binaries not found at %s\n", bin_dir.c_str());
        return 0;
    }

    // 1. libtier0.so
    {
        ElfModule mod;
        CHECK(mod.open_file(bin_dir + "/libtier0.so"), "open libtier0.so");
        CHECK(resolve_tier0(mod), "resolve_tier0");
        CHECK(g_addrs.tier0_cvar_vtable != nullptr, "CCvar vtable resolved");
    }

    // 2. libengine2.so
    {
        ElfModule mod;
        CHECK(mod.open_file(bin_dir + "/libengine2.so"), "open libengine2.so");
        CHECK(resolve_engine2(mod), "resolve_engine2");
        CHECK(g_addrs.engine_client_vtable != nullptr, "CEngineClient vtable");
        CHECK(g_addrs.engine_demo_player_vtable != nullptr, "CDemoPlayer vtable");
        CHECK(g_addrs.engine_game_ui_vtable != nullptr, "CGameUIService vtable");
        CHECK(g_addrs.engine_render_service_vtable != nullptr, "CRenderService vtable");
        CHECK(g_addrs.engine_on_client_output != 0, "CRenderService::OnClientOutput");
        CHECK(g_addrs.engine_advance_time != 0, "AdvanceTime");
    }

    // 3. libclient.so
    {
        ElfModule mod;
        CHECK(mod.open_file(csgo_bin + "/libclient.so"), "open libclient.so");
        CHECK(resolve_client(mod), "resolve_client");
        CHECK(g_addrs.client_source2client_vtable != nullptr, "CSource2Client vtable");
        CHECK(g_addrs.client_view_render_vtable != nullptr, "CViewRender vtable");
        CHECK(g_addrs.client_view_render_make_matrices != 0, "CViewRender::MakeMatrices");
        CHECK(g_addrs.client_setup_view != 0, "ClientModeShared::OverrideView");
        CHECK(g_addrs.client_setup_view_demo_site != 0, "OverrideView IsPlayingDemo site");
        if (g_addrs.client_setup_view_demo_site != 0) {
            uint8_t site[21] = {};
            constexpr uint8_t kMid[12] = {
                0x48, 0x8B, 0x38, 0x48, 0x8B, 0x07,
                0xFF, 0x90, 0x50, 0x01, 0x00, 0x00,
            };
            CHECK(mod.read_bytes(g_addrs.client_setup_view_demo_site, site, sizeof(site)),
                  "read OverrideView IsPlayingDemo site bytes");
            CHECK(site[0] == 0x48 && site[1] == 0x8D && site[2] == 0x05 &&
                      std::memcmp(site + 7, kMid, sizeof(kMid)) == 0 &&
                      site[19] == 0x84 && site[20] == 0xC0,
                  "OverrideView IsPlayingDemo site signature");
        }
        CHECK(g_addrs.client_smoke_vol_desc_vtable != nullptr, "CSmokeVolumeSceneObjectDesc vtable");
    }

    // 4. libscenesystem.so
    {
        ElfModule mod;
        CHECK(mod.open_file(bin_dir + "/libscenesystem.so"), "open libscenesystem.so");
        CHECK(resolve_scenesystem(mod), "resolve_scenesystem");
        CHECK(g_addrs.scenesys_vtable != nullptr, "CSceneSystem vtable");
        CHECK(g_addrs.scenesys_base_desc_vtable != nullptr, "CBaseSceneObjectDesc vtable");
        CHECK(g_addrs.scenesys_anim_desc_vtable != nullptr, "CAnimatableSceneObjectDesc vtable");
        CHECK(g_addrs.scenesys_agg_desc_vtable != nullptr, "CAggregateSceneObjectDesc vtable");
        CHECK(g_addrs.scenesys_skybox_desc_vtable != nullptr, "CSkyboxObjectDesc vtable");
        CHECK(g_addrs.scenesys_decal_desc_vtable != nullptr, "CProjectedDecalSceneObjectDesc vtable");
        CHECK(g_addrs.scenesys_frame_update != 0, "CSceneSystem::FrameUpdate");
        CHECK(g_addrs.scenesys_wait_render != 0, "CSceneSystem::WaitForRenderingToComplete");
    }

    // 5. librendersystemvulkan.so
    {
        ElfModule mod;
        CHECK(mod.open_file(bin_dir + "/librendersystemvulkan.so"), "open librendersystemvulkan.so");
        CHECK(resolve_rendersystem_vulkan(mod), "resolve_rendersystem_vulkan");
        CHECK(g_addrs.rvk_swcl_vtable != nullptr, "SWCL vtable");
        CHECK(g_addrs.rvk_swcl_commit != 0, "SWCL::Commit");
        CHECK(g_addrs.rvk_swcl_queue_callback != 0, "SWCL::QueueCallback");
        CHECK(g_addrs.rvk_execute_cmd_stream != 0, "CRenderThreadVulkan::ExecuteCommandStream");
        std::printf("  rvk_swcl_commit=0x%lx rvk_execute_cmd_stream=0x%lx\n",
                    static_cast<unsigned long>(g_addrs.rvk_swcl_commit),
                    static_cast<unsigned long>(g_addrs.rvk_execute_cmd_stream));
    }

    // 6. libparticles.so
    {
        ElfModule mod;
        CHECK(mod.open_file(bin_dir + "/libparticles.so"), "open libparticles.so");
        CHECK(resolve_particles(mod), "resolve_particles");
        CHECK(g_addrs.particles_desc_vtable != nullptr, "CParticleObjectDesc vtable");
    }

    // 7. libschemasystem.so
    {
        ElfModule mod;
        CHECK(mod.open_file(bin_dir + "/libschemasystem.so"), "open libschemasystem.so");
        CHECK(resolve_schemasystem(mod), "resolve_schemasystem");
        CHECK(g_addrs.schema_system_vtable != nullptr, "CSchemaSystem vtable");
    }

    // 8. libpanorama.so
    {
        ElfModule mod;
        CHECK(mod.open_file(bin_dir + "/libpanorama.so"), "open libpanorama.so");
        CHECK(resolve_panorama(mod), "resolve_panorama");
        CHECK(g_addrs.panorama_toplevel_vtable != nullptr, "CTopLevelWindow vtable");
    }

    if (g_failures == 0) {
        std::printf("ALL REAL CS2 LINUX ELF RESOLVER CHECKS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "%d FAILURE(S)\n", g_failures);
    return 1;
}
