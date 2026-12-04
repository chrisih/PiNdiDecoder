#!/usr/bin/env python3
"""Supervise the optional Advanced H.264 / NV12 player on the Pi."""
import os
from pathlib import Path
import queue
import re
import signal
import subprocess
import sys
import threading
import time

TOOLS = Path(__file__).resolve().parent
BUNDLE = Path(os.environ.get("PINDI_ADVANCED_RUNTIME", str(TOOLS)))
STREAM = re.compile(r"first stream=1920x1080 nominal=(\d+)/(\d+)$")


def pump_lines(stream, handle):
    with stream:
        for line in stream:
            handle(line.decode(errors="replace").strip())


def pump(stream, handle):
    thread = threading.Thread(target=pump_lines, args=(stream, handle), daemon=True)
    thread.start()
    return thread


class UnsupportedOutput(Exception):
    pass


class SuspectedLicenseExpiry(Exception):
    pass


def play(source, direct=False):
    stop = threading.Event()
    ready = queue.Queue(maxsize=1)
    unsupported = threading.Event()
    license_suspected = threading.Event()
    children = []
    metrics = {"packets": 0, "sdk_video_drops": 0, "frames": 0, "queue_video": 0, "max_update_ns": 0}

    def stop_signal(_signum, _frame):
        stop.set()

    def receiver_status(line):
        match = STREAM.fullmatch(line)
        if match:
            ready.put_nowait(match.groups())
        elif line.startswith("receiver_event "):
            fields = dict(item.split("=", 1) for item in line.split()[1:] if "=" in item)
            if fields.get("license_suspected") == "1":
                license_suspected.set()
            print("[advanced receiver]", line, flush=True)
        elif line.startswith("receiver_stats "):
            metrics.update((k, int(v)) for k, v in
                           (item.split("=") for item in line.split()[1:]))
        else:
            if line.startswith("unexpected frame "):
                unsupported.set()
            print("[advanced receiver]", line, flush=True)

    def frame_status(line):
        frame, interval, _ = line.split(",")
        if frame.isdecimal():
            metrics["frames"] = int(frame)
            metrics["max_update_ns"] = max(metrics["max_update_ns"], int(interval))

    def direct_status(line):
        if line.startswith("DMABUF,"):
            frame_status(line.removeprefix("DMABUF,"))
        else:
            print("[advanced dmabuf]", line, flush=True)

    def renderer_status(line):
        if line.startswith(("No compatible active HDMI", "An active 1920x1080")):
            unsupported.set()
        print("[advanced renderer]", line, flush=True)

    def launch(args, **kwargs):
        child = subprocess.Popen(args, **kwargs)
        children.append(child)
        return child

    signal.signal(signal.SIGTERM, stop_signal)
    signal.signal(signal.SIGINT, stop_signal)
    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(BUNDLE)
    env["PINDI_HX_SERVICE"] = "1"
    try:
        receiver = launch([BUNDLE / "pindi-advanced-hx-receive", source, "0"],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        receiver_thread = pump(receiver.stderr, receiver_status)
        deadline = time.monotonic() + 22
        while not stop.is_set() and receiver.poll() is None and time.monotonic() < deadline:
            try:
                numerator, denominator = ready.get(timeout=0.25)
                break
            except queue.Empty:
                pass
        else:
            if stop.is_set():
                return 0
            if receiver.poll() is not None:
                receiver_thread.join(timeout=0.25)
            if unsupported.is_set():
                raise UnsupportedOutput("unsupported H.264 passthrough input")
            raise RuntimeError("no compatible 1080p H.264 video available")
        if not (int(numerator) and int(denominator)):
            raise RuntimeError("invalid source frame rate")
        rate = f"{numerator}/{denominator}"
        decode_args = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "warning",
                       "-probesize", "65536", "-analyzeduration", "1000000",
                       "-r", rate, "-f", "h264", "-c:v", "h264_v4l2m2m",
                       "-pixel_format", "nv12"]
        if direct:
            decode_args += ["-num_output_buffers", "8", "-num_capture_buffers", "12"]
        decode_args += ["-i", "pipe:0", "-an"]
        try:
            if direct:
                direct_env = dict(os.environ, LD_PRELOAD=str(TOOLS / "libpindi-advanced-hx-dmabuf.so"),
                                  PINDI_DMABUF_RATE_NUM=numerator, PINDI_DMABUF_RATE_DEN=denominator)
                renderer = launch(decode_args + ["-c:v", "wrapped_avframe", "-f", "null", "-"],
                                  stdin=receiver.stdout, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE, env=direct_env)
                renderer_thread = pump(renderer.stderr, direct_status)
            else:
                decoder = launch(decode_args + ["-pix_fmt", "nv12", "-threads:v", "1",
                                                "-f", "rawvideo", "-"],
                                 stdin=receiver.stdout, stdout=subprocess.PIPE)
        finally:
            receiver.stdout.close()
        if not direct:
            try:
                renderer = launch([TOOLS / "pindi-advanced-hx-render", "nv12", "0", "0",
                                   numerator, denominator], stdin=decoder.stdout,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
            finally:
                decoder.stdout.close()
            pump(renderer.stdout, frame_status)
            renderer_thread = pump(renderer.stderr, renderer_status)

        output = "dmabuf" if direct else "nv12_copy"
        print(f"[advanced] HX High 1920x1080 {rate}, output={output}", flush=True)

        last_time = last_frame_time = time.monotonic()
        last_packets = last_frames = 0
        while not stop.wait(1):
            if license_suspected.is_set():
                raise SuspectedLicenseExpiry("evaluation expiry suspected; SDK license error not confirmed")
            if any(child.poll() is not None for child in children):
                for child, reader in ((receiver, receiver_thread), (renderer, renderer_thread)):
                    if child.poll() is not None:
                        reader.join(timeout=0.25)
                if license_suspected.is_set():
                    raise SuspectedLicenseExpiry("evaluation expiry suspected; SDK license error not confirmed")
                if unsupported.is_set():
                    raise UnsupportedOutput("unsupported source format or HDMI mode")
                raise RuntimeError("Advanced HX pipeline exited")
            now = time.monotonic()
            packets, frames = metrics["packets"], metrics["frames"]
            if frames != last_frames:
                last_frame_time = now
            elif now - last_frame_time > 15:
                raise RuntimeError("no HDMI updates for 15 seconds")
            elapsed = now - last_time
            print(f"fps={(packets-last_packets)/elapsed:.2f} display_fps={(frames-last_frames)/elapsed:.2f} "
                  f"sdk_video_drops={metrics['sdk_video_drops']} queue_video={metrics['queue_video']} "
                  f"received_frames={packets} displayed_frames={frames} "
                  f"max_update_ms={metrics['max_update_ns']/1000000:.2f} profile=advanced_hx output={output}", flush=True)
            last_time, last_packets, last_frames = now, packets, frames
        return 0
    finally:
        for child in reversed(children):
            if child.poll() is None:
                child.terminate()
        deadline = time.monotonic() + 2
        for child in reversed(children):
            try:
                child.wait(timeout=max(0, deadline - time.monotonic()))
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()


if __name__ == "__main__":
    try:
        source = sys.argv[1]
        direct = ((TOOLS / "libpindi-advanced-hx-dmabuf.so").is_file()
                  and os.environ.get("PINDI_DMABUF") != "0")
        if direct:
            try:
                sys.exit(play(source, direct=True))
            except (OSError, RuntimeError) as error:
                print(f"[advanced] DMA-BUF failed: {error}; using NV12 copy", flush=True)
        sys.exit(play(source))
    except SuspectedLicenseExpiry as error:
        print(f"[advanced] {error}; falling back to HX Low", file=sys.stderr, flush=True)
        player = "/usr/local/bin/pindi"
        os.execve(player, [player, "--diag", "--performance", sys.argv[1]], dict(os.environ, PINDI_BANDWIDTH="low"))
    except UnsupportedOutput as error:
        print(f"[advanced] {error}; using standard HX High", file=sys.stderr, flush=True)
        player = "/usr/local/bin/pindi"
        legacy_env = dict(os.environ, PINDI_BANDWIDTH="high")
        os.execve(player, [player, "--diag", "--hwdec", "--play", sys.argv[1]], legacy_env)
    except (OSError, RuntimeError) as error:
        print(f"[advanced] {error}", file=sys.stderr, flush=True)
        sys.exit(1)
