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


class FullNdiSource(Exception):
    """The source sends SpeedHQ (Full NDI), which the H.264 pipeline cannot pass through."""


def fourcc_text(value):
    return bytes((value >> shift) & 0xFF for shift in (0, 8, 16, 24)).decode("latin-1")


def percentile(values, fraction):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(fraction * len(ordered)))]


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
    full_ndi = threading.Event()
    license_suspected = threading.Event()
    children = []
    receiver_sample = (0, 0, 0, 0.0)
    metrics = {"packets": 0, "sdk_video_drops": 0, "frames": 0, "queue_video": 0,
               "max_frame_interval_ns": 0, "max_present_ns": 0, "flushes": 0, "resync_dropped": 0}
    age_lock = threading.Lock()
    age_samples = []
    frame_period_ms = 1000 / 30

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
            # Older receivers only report submitted packets.
            receiver_sample = (stats.get("received", stats["packets"]), stats["packets"],
                               stats.get("connections", 0), time.monotonic())
            if "written" in stats and metrics["frames"]:
                in_flight = max(0, stats["written"] - metrics["frames"])
                metrics["in_flight"] = in_flight
                with age_lock:
                    age_samples.append(stats.get("queue_age_ms", 0) + in_flight * frame_period_ms)
        else:
            if line.startswith("source_format "):
                fields = dict(item.split("=", 1) for item in line.split()[1:] if "=" in item)
                if fields.get("fourcc", "").upper().startswith("SHQ"):
                    full_ndi.set()
                elif fields.get("progressive") == "0":
                    unsupported.set()
            elif line.startswith("unexpected frame "):
                match = re.search(r"\bfourcc=([0-9a-fA-F]{8})\b", line)
                if match and fourcc_text(int(match[1], 16)).upper().startswith("SHQ"):
                    full_ndi.set()
                else:
                    unsupported.set()
            print("[advanced receiver]", line, flush=True)

    def frame_status(line):
        frame, interval, present = line.split(",")
        if frame.isdecimal():
            metrics["frames"] = int(frame)
            metrics["max_frame_interval_ns"] = max(metrics["max_frame_interval_ns"], int(interval))
            metrics["max_present_ns"] = max(metrics["max_present_ns"], int(present))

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
                receiver_thread.join(timeout=1)
            if full_ndi.is_set():
                raise FullNdiSource("source sends Full NDI (SpeedHQ)")
            if unsupported.is_set():
                raise UnsupportedOutput("unsupported H.264 passthrough input")
            raise RuntimeError("no compatible 1080p H.264 video available")
        if not (int(numerator) and int(denominator)):
            raise RuntimeError("invalid source frame rate")
        frame_period_ms = 1000 * int(denominator) / int(numerator)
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

        last_time = last_frame_time = last_received_time = last_packet_time = time.monotonic()
        last_received = last_frames = observed_received = observed_packets = observed_frames = 0
        while not stop.wait(0.1 if direct else 1):
            now = time.monotonic()
            received, packets, connections, sample_time = receiver_sample
            frames = metrics["frames"]
            if received != observed_received:
                observed_received, last_received_time = received, sample_time
            if packets != observed_packets:
                observed_packets, last_packet_time = packets, sample_time
            if frames != observed_frames:
                if handoff is not None and not observed_frames:
                    print("[advanced] DMA-BUF recovery displaying video", flush=True)
                observed_frames, last_frame_time = frames, now

            # Silence uses every received frame; keyframe resync may pause submitted packets.
            silence = received and connections > 0 and now - sample_time < 0.7 and now - last_received_time >= 1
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
                if full_ndi.is_set():
                    raise FullNdiSource("source switched to Full NDI (SpeedHQ)")
                if unsupported.is_set():
                    raise UnsupportedOutput("unsupported source format or HDMI mode")
                raise RuntimeError("Advanced HX pipeline exited")
            frame_timeout = 10 if handoff is not None and not frames else 15
            if now - last_frame_time > frame_timeout:
                raise RuntimeError(f"no HDMI updates for {frame_timeout} seconds")
            elapsed = now - last_time
            if elapsed < 1:
                continue
            with age_lock:
                ages, age_samples[:] = list(age_samples), []
            age = (f"age_p50_ms={percentile(ages, 0.5):.1f} age_p95_ms={percentile(ages, 0.95):.1f} "
                   f"age_kind=estimate in_flight={metrics.get('in_flight', 0)} ") if ages else ""
            print(f"fps={(received-last_received)/elapsed:.2f} display_fps={(frames-last_frames)/elapsed:.2f} "
                  f"sdk_video_drops={metrics['sdk_video_drops']} queue_video={metrics['queue_video']} "
                  f"received_frames={received} submitted_frames={packets} displayed_frames={frames} "
                  f"flushes={metrics['flushes']} resync_dropped={metrics['resync_dropped']} {age}"
                  f"max_frame_interval_ms={metrics['max_frame_interval_ns']/1000000:.2f} "
                  f"max_present_ms={metrics['max_present_ns']/1000000:.2f} profile=advanced_hx output={output}", flush=True)
            metrics["max_frame_interval_ns"] = metrics["max_present_ns"] = 0
            last_time, last_received, last_frames = now, received, frames
        return 0
    finally:
        stop_children(children)


def play_full_ndi(source):
    """Run the direct SpeedHQ player; fall back to the standard player if it cannot be used."""
    player = BUNDLE / "pindi-advanced-speedhq"
    env = dict(os.environ, LD_LIBRARY_PATH=str(BUNDLE))
    threads = env.get("PINDI_SPEEDHQ_THREADS", "slice")
    if threads not in ("slice", "frame"):
        threads = "slice"
    if os.access(player, os.X_OK):
        try:
            check = subprocess.run([player, "--check"], env=env, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, timeout=5)
            print("[advanced speedhq]", check.stdout.decode(errors="replace").strip(), flush=True)
            if check.returncode == 0:
                print(f"[advanced] Full NDI source; using direct SpeedHQ player threads={threads}", flush=True)
                child = subprocess.Popen([player, threads, source], env=env, stdout=subprocess.PIPE)
                signal.signal(signal.SIGTERM, lambda *_: child.terminate())
                signal.signal(signal.SIGINT, lambda *_: child.terminate())
                # The web UI reads metrics from the service's main PID, so forward them.
                with child.stdout:
                    for line in child.stdout:
                        print(line.decode(errors="replace").rstrip(), flush=True)
                status = child.wait()
                if status != 3:
                    sys.exit(status)
                print("[advanced] SpeedHQ player rejected the source format", flush=True)
            else:
                print("[advanced] SpeedHQ decoder lacks slice threads (FFmpeg 7.1 needed)", flush=True)
        except (OSError, subprocess.TimeoutExpired) as error:
            print(f"[advanced] SpeedHQ player unavailable: {error}", flush=True)
    print("[advanced] using standard player for Full NDI", file=sys.stderr, flush=True)
    standard = "/usr/local/bin/pindi"
    os.execve(standard, [standard, "--diag", "--play", source], dict(os.environ, PINDI_BANDWIDTH="high"))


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
    except FullNdiSource as error:
        print(f"[advanced] {error}", flush=True)
        play_full_ndi(sys.argv[1])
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
