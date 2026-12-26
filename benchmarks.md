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
- **Streams (2 passes):**
  - `n`: `normal`, `capture beforeUi`
  - `d`: `depth`, `pyramidalLinear`, `dithered` (`fmt=129` `D24_UNORM_S8_UINT`)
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
| **HinaWW (native Linux)** | `take0001` *(triggered by `take0000`)* | `654` (`2.180 s`) | **`13.270 s`** | **`13.472 s`** | **`203 ms`** | **`49.3 fps`** | **`20.3 ms`** | `27,175 KiB` | `4,456 KiB` | — |
| **HLAE (Proton 11)** | `take0002` | `647` (`2.157 s`) | `31.080 s` | `31.868 s` | `787 ms` | `20.8 fps` | `48.0 ms` | `27,179 KiB` | `7,115 KiB` | `370 KiB` |

### Speedup Summary (HinaWW vs Proton 11)

- **Wall-clock:** **`2.34×` faster** (`13.270 s` vs `31.080 s`; from `mkdir`: **`2.37×`**)
- **Effective FPS:** **`2.37×` faster** (`49.3 fps` vs `20.8 fps`)
- **FFmpeg startup:** **`3.88×` faster** (`203 ms` vs `787 ms`)

> **Notes on fairness:**
> - `n/video.mp4` file sizes match within **0.01%** (`27,827,376 B` vs `27,831,251 B`) with only a 7-frame difference (`654` vs `647`).
> - The Proton take produced `audio.wav` (`370 KiB`), whereas the native take did not.
> - The Proton take produced a larger `d/video.mp4` (`7,115 KiB` vs `4,456 KiB`), likely due to differences in depth dithering phase/pattern or depth encoding between HLAE and HinaWW.

---

## Additional HinaWW Metrics (`ffmpeg.log` & `hinaww.log`)

| Run | Frames | `n` (`ffmpeg.log`) | `d` (`ffmpeg.log`) | Internal `capture` | `wait` | `submit` | `cpu` | `queue` | `maxGap` | `depthGpu` / `depthCpu` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`take0001` (comparison)** | `654` | `50 fps` (`13.06 s`, `0.166x`) | `52 fps` (`12.47 s`, `0.174x`) | `52.9 fps` (`12.36 s`, `18.90 ms/f`, `close=1.12 s`) | `0.00 ms` | `0.11 ms` | `1.97 ms` | `0.56 ms` | `224.8 ms` | `654` / `0` |
| `take0002` *(previous)* | `736` | — | — | `53.0 fps` (`13.87 s`, `18.85 ms/f`, `close=1.15 s`) | `0.00 ms` | `0.11 ms` | `2.06 ms` | `0.51 ms` | `203.4 ms` | `736` / `0` |
| `take0002` *(earlier, 700 f)* | `700` | `50 fps` (`13.94 s`, `0.167x`) | `53 fps` (`13.24 s`, `0.176x`) | `53.5 fps` (`13.08 s`, `18.69 ms/f`, `close=1.21 s`) | `0.00 ms` | `0.10 ms` | `2.03 ms` | `0.43 ms` | `183.2 ms` | `700` / `0` |

## HinaWW Before vs After Optimization

| State | Frames | Speed |
|---|---:|---:|
| Before (`afxFfmpeg` `yuv444p` `slow`, sync readback + CPU depth) | `31–100` | `8.3–10.3 fps` (`97–116 ms/f`) |
| After (async ring + GPU depth + async `ffmpeg` + `yuv420p` `-threads 6`) | `654–736` | **`49.3–53.6 fps` (`18.7–20.3 ms/f`)** |
