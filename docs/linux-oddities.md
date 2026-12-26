# Linux & CS2 Oddities (and Built-in Mitigations)

Running Counter-Strike 2 natively on Linux (Vulkan + SDL3 + Steam Linux Runtime Sniper) comes with a handful of engine and desktop-environment quirks. HinaWW includes targeted mitigations for the most disruptive ones.

---

## 1. `[SceneSystem]` Shadow Atlas Console Spam *(mitigated by default)*

### Symptom
During demo playback or free-camera (`mirv_input camera`) navigation, CS2's `libscenesystem.so` can begin spamming the console every frame (300+ times/sec), making the console completely unusable:

```text
[SceneSystem] Light 0x7f31b1cd08b0: failed to allocate 1792x1792 shadow Player 0 - Mixed Shadow 0 from atlas (1 failed this frame, freed 0 lru rects)
```

Related variants include `Cached Light ... failed to allocate ... shadow from atlas`, `View ... failed to allocate ... CSM`, and `Too many cached shadows needed per frame`.

### Mitigation
Enabled **by default** (`mirv_fix shadowAtlasSpam 1`). HinaWW hooks `libtier0.so`'s internal logging dispatcher (`CLoggingSystem::LogDirect`) and drops these shadow-atlas exhaustion messages before formatting or printing them, while leaving all other `[SceneSystem]` logs untouched.

```text
mirv_fix shadowAtlasSpam        // Show current state and suppressed message count
mirv_fix shadowAtlasSpam 0      // Disable filter (restore raw CS2 console output)
mirv_fix shadowAtlasSpam 1      // Re-enable filter (default)
```

---

## 2. Panorama Console 300-Character Silent Line Drop

### Symptom
CS2's Panorama console silently drops any single `Msg` / `Warning` line longer than ~300 characters with no newline.

### Mitigation
HinaWW automatically splits console output into UTF-8-safe chunks (`<= 200` bytes per `tier0` call, `<= 240` characters per line), matching HLAE's `CConsolePrinter`. Multi-option help outputs like `mirv_streams edit <name>` print every setting on its own line.

---

## 3. Wayland / XWayland Mouse Capture & Input Lag (`mirv_input camera`)

### Symptom
Under Wayland compositors (Niri, Sway, Hyprland, GNOME, KDE) running CS2 via XWayland or native Wayland:
- Entering free-camera mode can leave the OS cursor visible or allow it to escape the window edge.
- CS2's `libinputsystem.so` polls `SDL_PeepEvents(&ev, 1, SDL_GETEVENT, 0, 0xFFFF)` **one event per call** and exits its input loop for the frame as soon as `0` is returned. Returning `0` on a consumed mouse event causes multi-second mouse lag on high-polling-rate mice (1000 Hz+).

### Mitigation
- HinaWW intercepts SDL3 pointer locking (`SDL_SetWindowRelativeMouseMode`, `SDL_SetWindowMouseGrab`, `SDL_SetWindowMouseRect`, `SDL_HideCursor`) to lock and hide the pointer inside the window while `mirv_input camera` is active (and releases it immediately when the console is open or focus is lost).
- `detour_SDL_PeepEvents` loops to drain all camera-consumed events in one frame instead of returning `0` early, eliminating high-polling-rate mouse lag.

---

## 4. `CViewSetup::m_flFov` Hor+ Scaling vs HLAE 4:3 Base FOV

### Symptom
On Linux CS2, `ClientModeShared::OverrideView` runs `ScaleFOVByWidthRatio(fov_43, aspect * 0.75)` before returning, leaving the already aspect-scaled horizontal FOV in `CViewSetup::m_flFov` (`106.26°` on 16:9, `121.28°` on 21:9/ultrawide) rather than the 4:3 base FOV (`90°`).

### Mitigation
- HinaWW intercepts `ClientModeShared::OverrideView` at the `IsPlayingDemo()` call site (matching upstream HLAE) before CS2 derives `m_flFovViewmodel` (`+0x49C`) and applies Hor+ scaling to both camera and viewmodel FOV. `mirv_campath`, `mirv_fov`, `mirv_input`, and `mirv_camio` operate strictly in **4:3 base FOV**, keeping viewmodel FOV synced with `mirv_fov` and keeping `.xml` campath files and `.cam` exports 100% interchangeable with Windows HLAE across all aspect ratios.
- HinaWW hooks `CViewRender::MakeMatrices` (`vt[4]`) to capture CS2's exact `ProjectionMatrix` (`+0x218`) and `WorldToScreenMatrix` (`+0x298`) and tags them onto each `SoftwareCommandList` (`SWCL::Commit` -> `ExecuteCommandStream`), keeping campath markers locked pixel-for-pixel to 3D geometry with zero frame lag.

---

## 5. Vulkan Dynamic Rendering, Split Depth & Live Previews

### Quirk
CS2 on Linux uses Vulkan dynamic rendering (`vkCmdBeginRendering`) with multi-threaded command stream workers (`VKRenderThread`) and splits the depth buffer range into `[0, maxDepth]` for world geometry and `(maxDepth, 1]` for the 3D skybox.

### Mitigation
- Multi-pass streams (`mirv_streams`) tag each pass's `SoftwareCommandList` on `SWCL::Commit` and snapshot clean `BeforeUi`, `AfterUi`, and per-pass 3D depth buffers.
- When MSAA (2x/4x/8x) is enabled, CS2's internal 1x resolved depth buffer uses a far-depth (`max`) resolve that erodes thin railings and alpha-to-coverage chain-link fences; HinaWW tracks the unresolved MSAA depth image and its live Vulkan layout (`vkCmdPipelineBarrier` / `vkCmdPipelineBarrier2`) and resolves all subsamples on the GPU with `min` (nearest depth), matching HLAE's `Texture2DMS` shader (`afx_depth_ps_5_0.acs`) for both live preview and 8-bit/EXR recording.
- Both live depth preview (`mirv_streams preview <depthStream>`) and live campath overlay (`mirv_campath draw enabled 1`) render directly on the GPU right after `post_process` and **before Panorama UI**, giving native framerate with zero CPU readback stalls and keeping the console/HUD crisp on top.

---

## 6. Steam Linux Runtime Sniper & System FFmpeg

### Quirk
CS2 launches inside the `SteamLinuxRuntime_sniper` pressure-vessel container, which isolates host binaries and libraries (`libhinaww.so` can only link against runtime-guaranteed libraries: `libc`, `libm`, `libdl`, `libpthread`, `libstdc++`, `libz`).

### Mitigation
- `libhinaww.so` has zero heavy external dependencies and exports strictly the 6 preload hooks (`dlopen`, `dlsym`, `open`, `open64`, `fopen`, `fopen64`).
- FFmpeg encoding automatically detects `STEAM_RUNTIME` and invokes your host `/usr/bin/ffmpeg` through `steam-runtime-launch-client --host --` when running inside Sniper (or directly otherwise).
