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


class LowBandwidthFallback(Exception):
    pass


class SuspectedLicenseExpiry(LowBandwidthFallback):
    pass


def stop_children(children):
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
    children.clear()


def probe_low(source, stop):
    received = threading.Event()

    def status(line):
        match = re.search(r"\bsdk_received=(\d+)", line)
        if match and int(match[1]) > 0:
            received.set()

    probe = subprocess.Popen(
        ["stdbuf", "-oL", "/usr/local/bin/pindi", "--diag", source],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        env=dict(os.environ, PINDI_BANDWIDTH="low"),
    )
    pump(probe.stdout, status)
    try:
        deadline = time.monotonic() + 6
        while not stop.is_set() and time.monotonic() < deadline:
            if received.wait(0.1):
                return True
            if probe.poll() is not None:
                break
        return False
    finally:
        stop_children([probe])


def play(source, direct=False, *, stop=None, handoff=None):
    if stop is None:
        stop = threading.Event()
        signal.signal(signal.SIGTERM, lambda *_: stop.set())
        signal.signal(signal.SIGINT, lambda *_: stop.set())
    ready = queue.Queue(maxsize=1)
    unsupported = threading.Event()
    license_suspected = threading.Event()
    children = []
    receiver_sample = (0, 0, 0.0)
    metrics = {"packets": 0, "sdk_video_drops": 0, "frames": 0, "queue_video": 0, "max_update_ns": 0}

    def receiver_status(line):
        nonlocal receiver_sample
        match = STREAM.fullmatch(line)
        if match:
            ready.put_nowait(match.groups())
        elif line.startswith("receiver_event "):
            fields = dict(item.split("=", 1) for item in line.split()[1:] if "=" in item)
            if fields.get("license_suspected") == "1":
                license_suspected.set()
            print("[advanced receiver]", line, flush=True)
        elif line.startswith("receiver_stats "):
            stats = {k: int(v) for k, v in (item.split("=", 1) for item in line.split()[1:])}
            metrics.update(stats)
            receiver_sample = stats["packets"], stats.get("connections", 0), time.monotonic()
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

    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(BUNDLE)
    env["PINDI_HX_SERVICE"] = "1"
    try:
        receiver_started = time.monotonic()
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
        if handoff is not None:
            print("[advanced] replacement receiver ready; releasing old DMA-BUF output", flush=True)
            handoff()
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

        last_time = last_frame_time = last_packet_time = time.monotonic()
        last_packets = last_frames = observed_packets = observed_frames = 0
        while not stop.wait(0.1 if direct else 1):
            now = time.monotonic()
            packets, connections, sample_time = receiver_sample
            frames = metrics["frames"]
            if packets != observed_packets:
                observed_packets, last_packet_time = packets, sample_time
            if frames != observed_frames:
                if handoff is not None and not observed_frames:
                    print("[advanced] DMA-BUF recovery displaying video", flush=True)
                observed_frames, last_frame_time = frames, now

            silence = packets and connections > 0 and now - sample_time < 0.7 and now - last_packet_time >= 1
            output_stall = frames and now - last_frame_time >= 1 and now - last_packet_time < 0.7
            suspected = license_suspected.is_set() or (
                direct and silence and 1790 <= now - receiver_started <= 1835
            )
            if direct and frames and (silence or output_stall or suspected):
                reason = "video silence" if silence or suspected else "DMA-BUF output stalled while video arrives"
                if suspected:
                    print("[advanced] evaluation expiry suspected; SDK license error not confirmed", flush=True)
                if handoff is not None:
                    raise LowBandwidthFallback(f"{reason} after DMA-BUF recovery")
                print(f"[advanced] {reason}; probing HX Low without HDMI", flush=True)
                try:
                    if not probe_low(source, stop):
                        if stop.is_set():
                            return 0
                        raise RuntimeError("HX Low probe received no video")
                    print("[advanced] HX Low probe confirmed video", flush=True)
                    return play(source, direct=True, stop=stop, handoff=lambda: stop_children(children))
                except (OSError, RuntimeError, UnsupportedOutput) as error:
                    raise LowBandwidthFallback(f"DMA-BUF recovery failed: {error}") from error
            if suspected:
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
            frame_timeout = 10 if handoff is not None and not frames else 15
            if now - last_frame_time > frame_timeout:
                raise RuntimeError(f"no HDMI updates for {frame_timeout} seconds")
            elapsed = now - last_time
            if elapsed < 1:
                continue
            print(f"fps={(packets-last_packets)/elapsed:.2f} display_fps={(frames-last_frames)/elapsed:.2f} "
                  f"sdk_video_drops={metrics['sdk_video_drops']} queue_video={metrics['queue_video']} "
                  f"received_frames={packets} displayed_frames={frames} "
                  f"max_update_ms={metrics['max_update_ns']/1000000:.2f} profile=advanced_hx output={output}", flush=True)
            last_time, last_packets, last_frames = now, packets, frames
        return 0
    finally:
        stop_children(children)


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
    except LowBandwidthFallback as error:
        if isinstance(error, SuspectedLicenseExpiry):
            print(f"[advanced] {error}", flush=True)
        print(f"[advanced] falling back to HX Low: {error}", file=sys.stderr, flush=True)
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
