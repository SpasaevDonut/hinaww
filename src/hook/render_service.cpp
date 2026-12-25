#include "hook/render_service.h"
#include "hook/addresses.h"
#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "hook/linux_hooks.h"
#include "hook/vulkan_streams.h"

#include <atomic>

namespace hinaww {

namespace {

InlineHook g_hook_on_client_output;
VTableHook g_vh_frame_update;
void* g_scenesys_ptr = nullptr;
std::atomic<bool> g_in_extra_pass{false};

using OnClientOutputFn = void (*)(void* self, void* p1, void* p2, void* p3, void* p4);
using FrameUpdateFn = void (*)(void* self, void* p1, void* p2);
using WaitRenderFn = void (*)(void* self);

void wait_for_rendering() {
    if (!g_scenesys_ptr) return;
    void** vt = *reinterpret_cast<void***>(g_scenesys_ptr);
    auto fn = reinterpret_cast<WaitRenderFn>(vt[cs2::vidx::CSceneSystem_WaitForRenderingToComplete]);
    if (fn) fn(g_scenesys_ptr);
}

void detour_frame_update(void* self, void* p1, void* p2) {
    if (!g_scenesys_ptr) g_scenesys_ptr = self;
    if (g_in_extra_pass.load(std::memory_order_acquire)) return;
    auto orig = g_vh_frame_update.original<FrameUpdateFn>();
    if (orig) orig(self, p1, p2);
}

void detour_on_client_output(void* self, void* p1, void* p2, void* p3, void* p4) {
    auto orig = g_hook_on_client_output.trampoline<OnClientOutputFn>();
    if (!orig) return;

    auto& mgr = StreamsManager::instance();
    const size_t pass_count = mgr.prepare_frame_passes();
    if (pass_count <= 1) {
        mgr.begin_render_pass(0);
        orig(self, p1, p2, p3, p4);
        mgr.end_render_pass(0);
        mgr.finish_frame();
        return;
    }

    // Multi-pass rendering: 1-to-1 with AfxHookSource2/RenderServiceHooks.cpp
    for (size_t i = 0; i < pass_count; ++i) {
        if (i > 0) {
            wait_for_rendering();
            g_in_extra_pass.store(true, std::memory_order_release);
        }
        mgr.begin_render_pass(i);
        orig(self, p1, p2, p3, p4);
        mgr.end_render_pass(i);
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
    if (g_addrs.scenesys_vtable && !g_vh_frame_update.is_installed()) {
        g_vh_frame_update.install(g_addrs.scenesys_vtable, cs2::vidx::CSceneSystem_FrameUpdate,
                                  reinterpret_cast<void*>(&detour_frame_update));
    }
}

} // namespace hinaww
