#pragma once

namespace hinaww {

// Install CRenderService::OnClientOutput + CSceneSystem::FrameUpdate / WaitForRenderingToComplete hooks
void hook_render_service();
void hook_scenesystem_multipass(void* scenesys_instance);

// Returns true while inside an extra multi-pass stream render (suppresses extra FrameUpdate)
bool render_service_in_extra_pass();

} // namespace hinaww
