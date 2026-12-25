#pragma once

#include <string>

namespace hinaww {

// Apply mirv_fov override (respecting handleZoom / minUnzoomedFov).
// Returns true if FOV was modified.
bool mirv_fov_override(double& in_out_fov);

// Install optional hooks for mirv_fix / mirv_noflash / mirv_viewmodel once modules resolve.
void mirv_commands_install_engine_hooks();
void mirv_commands_install_client_hooks();

// Called on level init (re-applies endofmatch pause flag, etc.)
void mirv_commands_on_level_init();

// Print full HINAWW runtime diagnostic status (used by mirv_info / hinaww_status).
void mirv_print_status();

} // namespace hinaww
