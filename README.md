# HinaWW - HinaWW Is Not A Wine Wrapper

**HinaWW** (*HinaWW Is Not A Wine Wrapper*) is a Linux-native implementation of [HLAE (`AfxHookSource2`)](https://github.com/advancedfx/advancedfx) for **Counter-Strike 2** native Linux build.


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
- `build/hinaww` — GTK4/CLI launcher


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

## Documentation

- [docs/commands.md](docs/commands.md) — `mirv_*` command reference and native console autosuggest
- [docs/recording.md](docs/recording.md) — Multi-pass stream recording, FFmpeg presets, depth capture, and isolated config folders
- [docs/linux-oddities.md](docs/linux-oddities.md) — Linux/CS2 quirks and built-in mitigations (including the default-on `[SceneSystem]` shadow atlas console spam filter)
- [CONTRIBUTING.md](CONTRIBUTING.md) — Development rules, CS2 Linux invariants, and verification checklist

---

## Safety Notice

**NEVER** attempt to connect to VAC-secured servers while using movie-making hooks. HINAWW strictly enforces `-insecure` in both the launcher and inside `libhinaww.so`. Use HINAWW strictly for offline demo playback and movie making.

## License

MIT License — see [LICENSE](LICENSE). Based on the concepts, command specifications, and spline algorithms of [advancedfx / HLAE](https://github.com/advancedfx/advancedfx).
