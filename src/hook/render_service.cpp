#include "hook/render_service.h"
#include "hook/addresses.h"
#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "hook/linux_hooks.h"
#include "hook/mirv_campath.h"
#include "hook/vulkan_streams.h"

#include <atomic>

namespace hinaww {

namespace {

InlineHook g_hook_on_client_output;
VTableHook g_vh_wait_render;
VTableHook g_vh_frame_update;
VTableHook g_vh_swcl_commit;
InlineHook g_hook_exec_cmd_stream;
void* g_scenesys_ptr = nullptr;
std::atomic<bool> g_in_extra_pass{false};

bool g_had_client_output = false;
size_t g_pending_end_pass_idx = 0;

using OnClientOutputFn = void (*)(void* self, void* p1, void* p2, void* p3, void* p4);
using FrameUpdateFn = void (*)(void* self, uint8_t flag);
using WaitRenderFn = void (*)(void* self);
using SwclCommitFn = void* (*)(void* self);
using ExecCmdStreamFn = uint64_t (*)(void* a1, void* a2, void* cmd_stream, void* a4, void* a5, uint64_t a6);

void* detour_swcl_commit(void* self) {
    auto orig = g_vh_swcl_commit.original<SwclCommitFn>();
    void* stream = orig ? orig(self) : nullptr;
    if (stream) {
        int pass_idx = vulkan_streams_get_engine_pass_idx();
        if (pass_idx >= 0 || g_campath_draw.enabled) {
            vulkan_streams_tag_command_stream(stream, pass_idx);
        }
    }
    return stream;
}

uint64_t detour_exec_cmd_stream(void* a1, void* a2, void* cmd_stream,
                                void* a4, void* a5, uint64_t a6) {
    auto orig = g_hook_exec_cmd_stream.trampoline<ExecCmdStreamFn>();
    if (!orig) return 0;
    FrameCameraTag tag = vulkan_streams_consume_command_stream(cmd_stream);
    FrameCameraTag prev{};
    const bool swapped = (tag.pass_idx >= 0 || tag.has_cam);
    if (swapped) {
        prev = vulkan_streams_swap_tls_frame_tag(tag);
    }
    uint64_t res = orig(a1, a2, cmd_stream, a4, a5, a6);
    if (swapped) {
        vulkan_streams_swap_tls_frame_tag(prev);
    }
    return res;
}

void call_orig_wait_render(void* self) {
    if (!self) return;
    if (auto orig = g_vh_wait_render.original<WaitRenderFn>()) {
        orig(self);
    } else {
        void** vt = *reinterpret_cast<void***>(self);
        auto fn = reinterpret_cast<WaitRenderFn>(vt[cs2::vidx::CSceneSystem_WaitForRenderingToComplete]);
        if (fn) fn(self);
    }
}

void call_orig_frame_update(void* self, uint8_t flag) {
    if (!self) return;
    if (auto orig = g_vh_frame_update.original<FrameUpdateFn>()) {
        orig(self, flag);
    } else {
        void** vt = *reinterpret_cast<void***>(self);
        auto fn = reinterpret_cast<FrameUpdateFn>(vt[cs2::vidx::CSceneSystem_FrameUpdate]);
        if (fn) fn(self, flag);
    }
}

// 1-to-1 with AfxHookSource2/RenderServiceHooks.cpp:
// Never clear pass settings while the async Vulkan render thread is still executing commands
// from OnClientOutput! Only end the pass AFTER WaitForRenderingToComplete finishes.
void detour_wait_for_rendering(void* self) {
    if (!g_scenesys_ptr) g_scenesys_ptr = self;
    if (g_had_client_output) {
        g_had_client_output = false;
        call_orig_wait_render(self);
        StreamsManager::instance().end_render_pass(g_pending_end_pass_idx);
    } else {
        call_orig_wait_render(self);
    }
}

void detour_frame_update(void* self, uint8_t flag) {
    if (!g_scenesys_ptr) g_scenesys_ptr = self;
    call_orig_frame_update(self, flag);
}

void detour_on_client_output(void* self, void* p1, void* p2, void* p3, void* p4) {
    auto orig = g_hook_on_client_output.trampoline<OnClientOutputFn>();
    if (!orig) return;

    auto& mgr = StreamsManager::instance();
    const size_t pass_count = mgr.prepare_frame_passes();
    if (pass_count <= 1) {
        mgr.begin_render_pass(0);
        orig(self, p1, p2, p3, p4);
        g_pending_end_pass_idx = 0;
        g_had_client_output = true;
        if (!g_vh_wait_render.is_installed()) {
            // Fallback if SceneSystem wasn't hooked yet
            call_orig_wait_render(g_scenesys_ptr);
            g_had_client_output = false;
            mgr.end_render_pass(0);
        }
        mgr.finish_frame();
        return;
    }

    // Multi-pass rendering: 1-to-1 with AfxHookSource2/RenderServiceHooks.cpp
    for (size_t i = 0; i < pass_count; ++i) {
        if (i > 0) {
            if (g_scenesys_ptr) {
                detour_wait_for_rendering(g_scenesys_ptr);
                call_orig_frame_update(g_scenesys_ptr, 1);
            } else if (g_had_client_output) {
                g_had_client_output = false;
                mgr.end_render_pass(g_pending_end_pass_idx);
            }
            g_in_extra_pass.store(true, std::memory_order_release);
        }
        mgr.begin_render_pass(i);
        orig(self, p1, p2, p3, p4);
        g_pending_end_pass_idx = i;
        g_had_client_output = true;
    }
    if (!g_vh_wait_render.is_installed() && g_had_client_output) {
        call_orig_wait_render(g_scenesys_ptr);
        g_had_client_output = false;
        mgr.end_render_pass(g_pending_end_pass_idx);
    }
    g_in_extra_pass.store(false, std::memory_order_release);
    mgr.finish_frame();
}

} // namespace

bool render_service_in_extra_pass() {
    return g_in_extra_pass.load(std::memory_order_acquire);
}

void hook_render_service() {
    if (g_addrs.engine_on_client_output && !g_hook_on_client_output.is_installed()) {
        if (g_hook_on_client_output.install(
                reinterpret_cast<void*>(g_addrs.engine_on_client_output),
                reinterpret_cast<void*>(&detour_on_client_output))) {
            console::log_info("Hooked CRenderService::OnClientOutput @ %p\n",
                              reinterpret_cast<void*>(g_addrs.engine_on_client_output));
        }
    }
}

void hook_scenesystem_multipass(void* scenesys_instance) {
    if (scenesys_instance) g_scenesys_ptr = scenesys_instance;
    void** vt = scenesys_instance ? *reinterpret_cast<void***>(scenesys_instance) : g_addrs.scenesys_vtable;
    if (vt && !g_vh_wait_render.is_installed()) {
        if (g_vh_wait_render.install(vt, cs2::vidx::CSceneSystem_WaitForRenderingToComplete,
                                     reinterpret_cast<void*>(&detour_wait_for_rendering))) {
            console::log_info("Hooked CSceneSystem::WaitForRenderingToComplete @ %p\n",
                              g_vh_wait_render.original<void*>());
        }
    }
    if (vt && !g_vh_frame_update.is_installed()) {
        g_vh_frame_update.install(vt, cs2::vidx::CSceneSystem_FrameUpdate,
                                  reinterpret_cast<void*>(&detour_frame_update));
    }
}

void hook_rendersystem_vulkan_multipass() {
    if (g_addrs.rvk_swcl_vtable && !g_vh_swcl_commit.is_installed()) {
        if (g_vh_swcl_commit.install(g_addrs.rvk_swcl_vtable, cs2::vidx::SWCL_Commit,
                                     reinterpret_cast<void*>(&detour_swcl_commit))) {
            console::log_info("Hooked CRenderContextVulkan_SoftwareCommandLists::Commit @ %p\n",
                              g_vh_swcl_commit.original<void*>());
        }
    }
    if (g_addrs.rvk_execute_cmd_stream && !g_hook_exec_cmd_stream.is_installed()) {
        if (g_hook_exec_cmd_stream.install(
                reinterpret_cast<void*>(g_addrs.rvk_execute_cmd_stream),
                reinterpret_cast<void*>(&detour_exec_cmd_stream))) {
            console::log_info("Hooked CRenderThreadVulkan::ExecuteCommandStream @ %p\n",
                              reinterpret_cast<void*>(g_addrs.rvk_execute_cmd_stream));
        }
    }
}

} // namespace hinaww
