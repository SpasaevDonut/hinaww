#!/usr/bin/env python3
import glob
import os
import sys
import time

rec_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/Videos/hinaww")


def find_ffmpeg_pids():
    pids = []
    for entry in os.scandir("/proc"):
        if not entry.name.isdigit():
            continue
        try:
            with open(os.path.join(entry.path, "comm"), "r") as f:
                comm = f.read().strip().lower()
            if comm in ("ffmpeg", "ffmpeg.exe"):
                pids.append(entry.name)
        except OSError:
            pass
    return pids


existing = set(os.listdir(rec_dir)) if os.path.isdir(rec_dir) else set()
pre_pids = find_ffmpeg_pids()
if pre_pids:
    print(f"warning: ffmpeg already running: {pre_pids}", flush=True)

print(f"watching {rec_dir} for a new take* folder...", flush=True)
take_dir = None
while take_dir is None:
    if os.path.isdir(rec_dir):
        for name in sorted(os.listdir(rec_dir)):
            if name not in existing and os.path.isdir(os.path.join(rec_dir, name)):
                take_dir = os.path.join(rec_dir, name)
                break
    time.sleep(0.01)

t0 = time.monotonic()
print(f"started: {take_dir}", flush=True)

# Wait for ffmpeg to spawn (up to 5 s)
while not find_ffmpeg_pids() and (time.monotonic() - t0) < 5.0:
    time.sleep(0.005)
t_start = time.monotonic()
pids = find_ffmpeg_pids()
print(f"ffmpeg pids: {pids} (startup {(t_start - t0) * 1000:.0f} ms)", flush=True)

# Wait for all ffmpeg processes to exit
while find_ffmpeg_pids():
    time.sleep(0.02)
t_end = time.monotonic()

print(f"elapsed={t_end - t_start:.3f}s (from mkdir: {t_end - t0:.3f}s)", flush=True)

# If ffmpeg.log exists, print the final summary line (frame= / fps=)
for log_path in sorted(glob.glob(os.path.join(take_dir, "*", "ffmpeg.log"))):
    try:
        with open(log_path, "r", errors="replace") as f:
            lines = [ln.strip() for ln in f if "frame=" in ln]
        if lines:
            last = lines[-1].split("\r")[-1].strip()
            print(f"  {os.path.relpath(log_path, take_dir)}: {last}", flush=True)
    except OSError:
        pass
