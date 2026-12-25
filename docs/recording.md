# Recording & Config Guide

## Isolated Movie-Making Config Folder

HinaWW supports an isolated CS2 config directory (equivalent to HLAE's `-afxDisableSteamStorage` + `USRLOCALCSGO`) so your movie-making binds and video settings never pollute your regular Steam config:

- **GUI**: select the **Config Folder** field in `./build/hinaww`.
- **CLI**: pass `--config-dir /path/to/mmcfg` (or `--no-config-dir` to use your normal Steam CS2 config).

Place `.cfg` scripts inside `<config-dir>/cfg/` (e.g. `~/.config/hinaww/cs2/cfg/edt.cfg`) and run `exec edt` in the CS2 console. Steam Remote Storage is automatically disabled while an isolated config folder is active.

---

## Multi-Pass Stream Recording

Example recording config (`edt.cfg`):

```cfg
mirv_streams record name "/home/user/Videos/cs2_takes"
mirv_streams record fps 60

// Main beauty pass (encoded directly with system ffmpeg)
mirv_streams add normal main
mirv_streams edit main settings afxFfmpegYuv420p

// Linearized depth pass (exact HLAE afx_depth formulas)
mirv_streams add depth zpass
mirv_streams edit zpass depthMode pyramidalLinear
mirv_streams edit zpass depthChannels dithered
mirv_streams edit zpass depthVal 4096
mirv_streams edit zpass depthValMax 0
mirv_streams edit zpass settings afxFfmpegYuv420p

// Live-preview depth before recording (zero-latency GPU preview, renders under console/HUD)
// mirv_streams preview zpass
// mirv_streams previewEnd

// Start / stop recording
// mirv_streams record start
// mirv_streams record end
```

### Built-in FFmpeg & Sampler Presets
- `afxFfmpeg` — lossless / default FFmpeg pipe
- `afxFfmpegYuv420p` — H.264 YUV 4:2:0 (`libx264`)
- `afxFfmpegLosslessBest` / `afxFfmpegLosslessFast` — lossless H.264
- `afxFfmpegProres4444` — Apple ProRes 4444
- `afxSampler30` / `afxSampler60` — frame-blending motion-blur samplers (pair with higher `host_framerate`, e.g. 300–600 fps)

### Depth Capture Modes
- `depthMode`: `inverse`, `linear`, `logE`, `pyramidalLinear`, `pyramidalLogE`
- `depthChannels`: `gray`, `rgbEncoded` (alias `splitRgb`), `dithered`
- `captureType`: `depth24` (8-bit RGB), `depth24ZIP` (OpenEXR float), `depthF` / `depthFZIP` (32-bit float OpenEXR)
- `capture`: `normal` (with HUD) or `beforeUi` / `beforePresent` (clean 3D frame before Panorama UI)
