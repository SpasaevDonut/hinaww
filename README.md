# HinaWW — HinaWW Is Not A Wine Wrapper

**HinaWW** (*HinaWW Is Not A Wine Wrapper*) is a minimalist, pure C/C++ native Linux implementation of [HLAE (`AfxHookSource2`)](https://github.com/advancedfx/advancedfx) for the native Linux Vulkan build of **Counter-Strike 2**.

## Highlights

- **1-to-1 `mirv_campath` Compatibility** — Exact spline math (Numerical Recipes cubic spline + James McEnnan cubic quaternion spline `sCubic` / `sLinear`), full command set (`add`, `enabled`, `draw`, `clear`, `print`, `remove`, `load`, `save`, `edit start|duration|position|angles|fov|rotate|anchor|interp`, `select`, `offset`, `hold`), and 100% compatible HLAE XML format.
- **1-to-1 `mirv_streams` Compatibility** — Native Vulkan swapchain & depth-buffer capture, multi-pass scene filtering (`normal`, `depth`, `matteEntity`, `matteWorld`, `depthWorld`, `baseFx`, `matteWorld2`, `depthWorld2`, `hudWhite`, `hudBlack`), entity/material binary-search `picker`, all `OutputPathTemplate` variables (`{RECORD_PATH}`, `{TAKE}`, `{TAKE_NUMBER}`, `{TICK}`, `{TIME}`, `{STREAM_NAME}`, etc.), `record campath`, `record cam`, and `record startMovieWav`.
- **System FFmpeg Integration** — Uses your system `/usr/bin/ffmpeg` directly (bridged cleanly out of `SteamLinuxRuntime_sniper` via `steam-runtime-launch-client --host`), with all 14 standard HLAE `afxFfmpeg*` presets (`afxFfmpeg`, `afxFfmpegYuv420p`, `afxFfmpegLosslessFast`, `afxFfmpegLosslessBest`, `afxFfmpegProres*`, `afxFfmpegRaw`, `afxFfmpegHuffyuv`), plus `afxSampler30` frame blending, TGA, BMP, and pure-C++ zlib OpenEXR (`Z` float/depth24 RAW & ZIP).
- **Full `mirv_*` Command Parity** — `mirv_input` (native SDL3 free camera), `mirv_camio` (`.cam` v1/v2 import/export), `mirv_fov` & `mirv_fov_scaling`, `mirv_time`, `mirv_cmd` (tick/time scheduling with curves), `mirv_skip`, `mirv_fix`, `mirv_noflash`, `mirv_endofmatch`, `mirv_viewmodel`, `mirv_cvar_unhide_all`, `mirv_cvar_unlock_sv_cheats`, `mirv_deathmsg`, `mirv_replace_name`, `mirv_info`, and more.
- **Isolated Moviemaking Config Folder (`USRLOCALCSGO`)** — Pick a dedicated config folder in the launcher (or via `--config-dir <path>`). CS2 saves all movie-making settings into `<folder>/cfg/`, disables Steam Cloud sync (`-afxDisableSteamStorage`) so your normal CS2 config is never touched, and mounts `<folder>` at the head of CS2's `GAME` search path so `exec mymovie` runs `<folder>/cfg/mymovie.cfg`.
- **Minimalist KISS Internals** — Pure C++20 and CMake. No Rust, no bundled FFmpeg binaries. `libhinaww.so` links only against standard host-overridden libraries (`libc`, `libm`, `libdl`, `libpthread`, `libstdc++`, `libz`).
- **VAC Safety Guard** — Both the launcher and `libhinaww.so` strictly enforce `-insecure`. If CS2 is launched without `-insecure`, the hook refuses to attach.

---

## Building

### Dependencies
- C++20 compiler (`g++` or `clang++`)
- `cmake` (>= 3.20) & `ninja` (or `make`)
- `zlib` development headers
- `vulkan-headers`
- `ffmpeg` (runtime, system binary)
- `gtk4` development headers *(optional — launcher builds in CLI mode if absent)*

### Compile & Test

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

This produces:
- `build/libhinaww.so` — the `LD_PRELOAD` hook library
- `build/hinaww` — the minimalist GTK4 + CLI launcher

---

## Usage

### Launcher GUI
```bash
./build/hinaww
```
The launcher auto-detects your CS2 installation (scanning Steam `libraryfolders.vdf`), `SteamLinuxRuntime_sniper`, `libhinaww.so`, and system `ffmpeg`.

### Launcher CLI
```bash
# Verify environment detection
./build/hinaww --check

# Launch CS2 directly with libhinaww.so (-insecure enforced)
./build/hinaww --launch --res 1920x1080 --windowed 1 --args "+playdemo mydemo"
```

---

## Quick In-Game Workflow

Verify the hook is active in the CS2 developer console:
```
mirv_info
```

### Camera Paths (`mirv_campath`)
```
mirv_input camera             // Enter free camera (WASD + mouse, Q/E roll, mouse wheel FOV)
mirv_campath add              // Add keyframe at current demo time
mirv_campath enabled 1        // Enable spline playback
mirv_campath draw enabled 1   // Draw 3D spline, axes, and keyframe indices
mirv_campath save path.xml    // Export HLAE-compatible XML
mirv_campath load path.xml    // Import HLAE XML
```

### Stream Recording (`mirv_streams`)
```
mirv_streams record name ~/Videos/cs2_clips
mirv_streams record fps 60
mirv_streams record campath 1
mirv_streams record cam 1

// Record normal video with system FFmpeg (H.264 yuv420p)
mirv_streams add normal main
mirv_streams edit main settings afxFfmpegYuv420p

// Optional depth pass (OpenEXR float depth)
mirv_streams add depth zpass
mirv_streams edit zpass depthVal 7
mirv_streams edit zpass depthValMax 4000

mirv_streams record start
// ... let demo play ...
mirv_streams record end
```

### Custom FFmpeg Preset
```
mirv_streams settings add ffmpeg myHevc "-c:v libx265 -crf 16 -pix_fmt yuv420p {QUOTE}{AFX_STREAM_PATH}/video.mp4{QUOTE}"
mirv_streams edit main settings myHevc
```

---

## Safety Notice

**NEVER** attempt to connect to VAC-secured servers while using movie-making hooks. HINAWW strictly enforces `-insecure` in both the launcher and inside `libhinaww.so`. Use HINAWW strictly for offline demo playback and movie making.

## License

MIT License — see [LICENSE](LICENSE). Based on the concepts, command specifications, and spline algorithms of [advancedfx / HLAE](https://github.com/advancedfx/advancedfx).
