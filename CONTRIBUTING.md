# Contributing to HinaWW

Guidelines, engineering invariants, and workflow rules for developing **HinaWW** (*HinaWW Is Not A Wine Wrapper*).

---

## 1. Core Principles (KISS & Minimalism)

- **Pure C++20 / CMake**: Keep internals minimal and readable. Do not introduce heavy toolchains or dependencies (no Rust, Python, Electron, etc.).
- **Runtime ABI Safety**: `libhinaww.so` must link **only** against libraries guaranteed to be host-overridden inside `SteamLinuxRuntime_sniper` (`libc`, `libm`, `libdl`, `libpthread`, `libstdc++`, `libz`).
- **Minimal Exported Symbol Surface**: `libhinaww.so` must export strictly the 6 C preload hooks (`dlopen`, `dlsym`, `open`, `open64`, `fopen`, `fopen64`), enforced via [src/hook/hinaww.version](src/hook/hinaww.version).
- **System FFmpeg**: Always encode via the user's system `ffmpeg` binary (automatically bridged with `steam-runtime-launch-client --host --` when inside Sniper).
- **Utilitarian UI**: Keep the launcher UI plain and functional — standard controls and fields without decorative bloat.
- **English Everywhere**: All source code, comments, console output, UI strings, documentation, and commit messages must be written in English.
- **VAC Safety**: `-insecure` is strictly enforced in both the launcher and `libhinaww.so`'s constructor. Never weaken or bypass this guard.

---

## 2. Git & Commit Workflow

- **Commit after every completed change**: Make a small, atomic commit as soon as a logical fix or feature is built and verified — avoid accumulating large multi-topic working trees.
- **Clear Commit Messages**: Use short, imperative English subjects summarizing what changed and why.
- **Keep Docs in Sync**: Whenever you add or change a command, stream option, or CS2/Linux workaround, update the matching guide in `docs/` (`docs/commands.md`, `docs/recording.md`, or `docs/linux-oddities.md`) in the same commit or immediately after.

---

## 3. CS2 Linux & HLAE Engineering Rules

Lessons verified directly against native Linux CS2 binaries (`libclient.so`, `libengine2.so`, `libtier0.so`, `libscenesystem.so`, `librendersystemvulkan.so`, `libinputsystem.so`):

1. **1-to-1 HLAE Command & File Parity**
   - `mirv_streams`, `mirv_campath`, `mirv_camio`, `mirv_input`, `mirv_fov`, `mirv_fix`, `mirv_cmd`, `mirv_time`, and `mirv_skip` must match upstream HLAE (`AfxHookSource2`) grammar, XML/CAM formats, and spline math.
2. **Console Output & Native Autosuggest**
   - Always print via `console::message` / `console::warning` (which perform UTF-8 chunking at `<= 200` bytes / `<= 240` chars per line). CS2's Panorama console silently drops lines longer than ~300 characters.
   - Whenever adding a `mirv_*` command or subcommand, register or update its `HINAWW_CON_COMMAND_COMPLETER(...)` so native CS2 console autosuggest stays complete.
3. **4:3 Base FOV & Exact CS2 Matrices**
   - All internal camera overrides (`CameraState::fov`, `mirv_campath`, `mirv_fov`, `mirv_input`, `mirv_camio`) operate in **4:3 base FOV** (matching HLAE).
   - CS2's `ClientModeShared::OverrideView` applies `ScaleFOVByWidthRatio` before returning, so `hooked_override_view` must invert on read and reapply on write — never double-scale FOV.
   - Always prefer CS2's exact `ProjectionMatrix` (`+0x218`) and `WorldToScreenMatrix` (`+0x298`) captured in `CViewRender::MakeMatrices` (`vt[4]`) over analytic approximations.
4. **Zero-Stall Vulkan Rendering & Frame Sync**
   - Live interactive previews (depth preview, campath overlay) must render on the GPU via Vulkan dynamic rendering right after `post_process` and **before Panorama UI / console** — avoid per-frame CPU readback/upload stalls on `vkQueuePresentKHR`.
   - Pass per-frame camera/matrix and render-pass metadata from the main thread to `VKRenderThread` via `SWCL::Commit` -> `ExecuteCommandStream` tagging so overlays stay locked with zero 1-frame async drift.
   - Validate any edited GLSL 450 Vulkan shaders with `spirv-val --target-env vulkan1.2` before updating generated `*_spv.h` headers.
5. **SDL3 Input Polling (`mirv_input camera`)**
   - CS2 polls `SDL_PeepEvents(&ev, 1, SDL_GETEVENT, 0, 0xFFFF)` one event at a time and exits its frame input loop on returning `0`. Any event filter in `detour_SDL_PeepEvents` must loop and drain consumed events rather than returning `0` while events remain queued.
   - Avoid per-event `SDL_WarpMouseInWindow` or pointer-lock thrashing; rely on SDL3 relative mouse mode + inset mouse rect on XWayland/Wayland.
6. **Dynamic Symbol Resolution**
   - Prefer RTTI vtables, string xrefs, or dynamic export-thunk inspection (e.g. resolving `CLoggingSystem::LogDirect` from `LoggingSystem_LogDirect` / `LoggingSystem_Log`) over hardcoded binary offsets, and cover resolutions in `tests/test_elf_resolver.cpp`.

---

## 4. Verification Checklist Before Committing

Run all checks before committing:

```bash
# 1. Build cleanly with zero warnings
cmake --build build -j$(nproc)

# 2. Run unit & real-CS2 ELF resolver tests
ctest --test-dir build --output-on-failure

# 3. Verify strictly 6 exported symbols in libhinaww.so
nm -D --defined-only build/libhinaww.so
```

Expected symbol output: `dlopen`, `dlsym`, `fopen`, `fopen64`, `open`, `open64` (and nothing else).

When testing hooks live against CS2:
- Verify no CS2 instance is already running (`pgrep -x cs2`) before launching.
- Always launch with `-insecure` and an isolated temporary `--config-dir /tmp/...`.
- Clean up any temporary config directories, logs, or test captures after verification.
