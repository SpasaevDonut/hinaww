# Recording Speed Comparison: HinaWW (native Linux) vs HLAE (Proton 11)

## System Specs

| Component | Value |
|---|---|
| **Host** | Lenovo LOQ 15AHP10 (`83JG`) |
| **OS / Kernel** | Artix Linux x86_64, `Linux 7.3.10-artix1-1` |
| **WM / Display** | `niri 26.04` (Wayland), `1920×1080 @ 144 Hz` (BOE0C29, 15") |
| **CPU** | AMD Ryzen 7 250 (16 threads) @ up to `5.13 GHz` |
| **GPU (Discrete)** | NVIDIA GeForce RTX 5050 Laptop GPU |
| **GPU (Integrated)** | AMD Radeon 780M Graphics |
| **RAM / Swap** | `14.92 GiB` / `19.73 GiB` |
| **Disk (`/`)** | `273.56 GiB` (`btrfs`) |
| **Disk (`/mnt/filedump`)** | `459.20 GiB` (`ntfs`) |

---

## Test Conditions

- **Resolution:** `1600×900`
- **Recording FPS (`mirv_streams record fps`):** `300 fps`
- **Streams (2 streams, 1 render pass):**
  - `n`: `normal`, `capture beforeUi`
  - `d`: `depth`, `pyramidalLinear`, `dithered` (8× MSAA `fmt=129` `D24_UNORM_S8_UINT` → GPU `min`-resolve to `R32_SFLOAT`)
- **Codec / Preset (from [benchmarks/edt.cfg](benchmarks/edt.cfg)):**
  ```text
  -c:v libx264 -pix_fmt yuv420p -tune fastdecode -crf 15 -threads 6 {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}
  ```
- **Measurement Tool:** [benchmarks/hinawwbench.py](benchmarks/hinawwbench.py) + `ffprobe -count_frames`
- **Launch Commands:**
  - **Native:** Steam Linux Runtime 3 + `./devel/hinaww/build/hinaww`
  - **Proton:** Proton 11 + `protontricks-launch --appid 730 Games/HLAE/HLAE.exe`
- **ffmpeg binary for proton:** [ffmpeg-n9.1-latest-win64-gpl-9.1](https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/latest/ffmpeg-n9.1-latest-win64-gpl-9.1.zip)
- **ffmpeg binary for native:** [ffmpeg 2:9.1-4](https://packages.artixlinux.org/packages/world/x86_64/ffmpeg/)

---

## Head-to-Head Comparison

| Variant | Take | Frames (`ffprobe`) | Wall-clock (`hinawwbench.py`) | From `mkdir` | Startup | Avg FPS | ms/frame | `n` (`video.mp4`) | `d` (`video.mp4`) | `audio.wav` |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **HinaWW (native Linux)** | `take0007` | `654` (`2.180 s`) | **`13.989 s`** | **`14.213 s`** | **`224 ms`** | **`46.8 fps`** | **`21.4 ms`** | `27,222 KiB` | `7,183 KiB` | — |
| **HLAE (Proton 11, no audio)** | `take0008` | `647` (`2.157 s`) | `31.062 s` | `31.769 s` | `707 ms` | `20.8 fps` | `48.0 ms` | `26,783 KiB` | `7,106 KiB` | — |
| HLAE (Proton 11, with audio) | `take0002` | `647` (`2.157 s`) | `31.080 s` | `31.868 s` | `787 ms` | `20.8 fps` | `48.0 ms` | `27,179 KiB` | `7,115 KiB` | `370 KiB` |

### Speedup Summary (HinaWW `take0007` vs Proton 11 `take0008`)

- **Wall-clock:** **`2.22×` faster** (`13.989 s` vs `31.062 s`; from `mkdir`: **`2.24×`**)
- **Effective FPS:** **`2.24×` faster** (`46.8 fps` vs `20.8 fps`)
- **FFmpeg startup:** **`3.16×` faster** (`224 ms` vs `707 ms`)

> **Notes on fairness:**
> - Both `take0007` and `take0008` were recorded without audio (`startMovieWav 0`), with identical video streams (`n` + `d`) and codec preset; disabling audio on Proton changed wall-clock time by `< 0.1%` (`31.062 s` vs `31.080 s`).
> - `n/video.mp4` matches within **0.55% per frame** (`42,623.6 B/f` vs `42,389.4 B/f`; `654` vs `647` frames).
> - `d/video.mp4` matches within **0.003% per frame** (`11,246.9 B/f` vs `11,246.6 B/f`; `7,183 KiB` for 654 frames vs `7,106 KiB` for 647 frames), using GPU `min`-sample resolve of the 8× MSAA depth buffer matching HLAE's `Texture2DMS` shader (`afx_depth_ps_5_0.acs`).

---

## Additional HinaWW Metrics (`ffmpeg.log` & `hinaww.log`)

| Run | Frames | `n` (`ffmpeg.log`) | `d` (`ffmpeg.log`) | Internal `capture` | `wait` | `submit` | `cpu` | `queue` | `maxGap` | `depthGpu` / `depthCpu` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`take0007` (comparison, MSAA `min`-resolve)** | `654` | `48 fps` (`13.75 s`, `0.158x`) | `50 fps` (`13.17 s`, `0.165x`) | `50.0 fps` (`13.08 s`, `20.00 ms/f`, `close=1.12 s`) | `0.01 ms` | `0.11 ms` | `2.04 ms` | `0.28 ms` | `225.2 ms` | `654` / `0` |
| `take0001` *(previous, 1× resolved depth)* | `654` | `50 fps` (`13.06 s`, `0.166x`) | `52 fps` (`12.47 s`, `0.174x`) | `52.9 fps` (`12.36 s`, `18.90 ms/f`, `close=1.12 s`) | `0.00 ms` | `0.11 ms` | `1.97 ms` | `0.56 ms` | `224.8 ms` | `654` / `0` |
| `take0002` *(earlier)* | `736` | — | — | `53.0 fps` (`13.87 s`, `18.85 ms/f`, `close=1.15 s`) | `0.00 ms` | `0.11 ms` | `2.06 ms` | `0.51 ms` | `203.4 ms` | `736` / `0` |
| `take0002` *(earlier, 700 f)* | `700` | `50 fps` (`13.94 s`, `0.167x`) | `53 fps` (`13.24 s`, `0.176x`) | `53.5 fps` (`13.08 s`, `18.69 ms/f`, `close=1.21 s`) | `0.00 ms` | `0.10 ms` | `2.03 ms` | `0.43 ms` | `183.2 ms` | `700` / `0` |

## HinaWW Before vs After Optimization

| State | Frames | Speed |
|---|---:|---:|
| Before (`afxFfmpeg` `yuv444p` `slow`, sync readback + CPU depth) | `31–100` | `8.3–10.3 fps` (`97–116 ms/f`) |
| After (async ring + GPU MSAA `min`-resolve depth + async `ffmpeg` + `yuv420p` `-threads 6`) | `654–736` | **`46.8–53.5 fps` (`18.7–21.4 ms/f`)** |
