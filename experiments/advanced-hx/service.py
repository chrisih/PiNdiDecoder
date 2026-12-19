#!/usr/bin/env python3
"""Supervise the optional Advanced H.264 / NV12 player on the Pi."""
import atexit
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
SAVED_GOVERNORS = []
STANDARD_PLAYER = "/usr/local/bin/pindi"
HX_PIPELINES = ("ffmpeg", "auto", "direct")
FULL_NDI_PLAYERS = ("isp", "standard", "speedhq")
SPEEDHQ_THREADS = ("slice", "frame")


def read_choice(name, allowed, default):
    value = os.environ.get(name, "").strip().lower()
    if not value:
        return default
    if value not in allowed:
        print(f"[advanced] ignoring {name}={value!r}; expected {'|'.join(allowed)}", file=sys.stderr, flush=True)
        return default
    return value


def hx_pipeline():
    # Use the same board family as the ARM64 release selector.
    try:
        model = Path("/proc/device-tree/model").read_bytes()
    except OSError:
        model = b""
    default = "auto" if model.startswith(b"Raspberry Pi 4 Model B") else "ffmpeg"
    return read_choice("PINDI_HX_PIPELINE", HX_PIPELINES, default)


def pending_frames(written, displayed, dropped_stale):
    # The receiver and HDMI counters are sampled on separate threads.
    # A decoded picture replaced in the mailbox has also left the pipeline.
    return max(0, written - displayed - dropped_stale)


def enable_performance_governor():
    if os.environ.get("PINDI_CPU_GOVERNOR") == "0":
        return
    for gov_path in sorted(Path("/sys/devices/system/cpu").glob("cpu[0-9]*/cpufreq/scaling_governor")):
        try:
            avail_path = gov_path.with_name("scaling_available_governors")
            if avail_path.is_file() and "performance" not in avail_path.read_text().split():
                continue
            current = gov_path.read_text().strip()
            if current and current != "performance":
                gov_path.write_text("performance\n")
                SAVED_GOVERNORS.append((gov_path, current))
        except OSError:
            pass


def restore_governors():
    for gov_path, previous in SAVED_GOVERNORS:
        try:
            gov_path.write_text(previous + "\n")
        except OSError:
            pass
    SAVED_GOVERNORS.clear()


atexit.register(restore_governors)


def exec_standard_player(args, bandwidth):
    """Replace this process with the standard player. execve skips atexit, so restore the CPU governors first."""
    restore_governors()
    os.execve(STANDARD_PLAYER, [STANDARD_PLAYER, *args], dict(os.environ, PINDI_BANDWIDTH=bandwidth))


def proc_cpu_seconds(pids):
    clk_tck = os.sysconf("SC_CLK_TCK")
    total_ticks = 0
    for pid in pids:
        try:
            stat = Path(f"/proc/{pid}/stat").read_text()
            rparen = stat.rfind(")")
            if rparen > 0:
                fields = stat[rparen + 2:].split()
                total_ticks += int(fields[11]) + int(fields[12])
        except (OSError, ValueError, IndexError):
            pass
    return total_ticks / clk_tck if clk_tck > 0 else 0.0


def supports_direct_v4l2_drm():
    receiver = BUNDLE / "pindi-advanced-hx-receive"
    if not os.access(receiver, os.X_OK):
        return False
    env = dict(os.environ, LD_LIBRARY_PATH=str(BUNDLE))
    try:
        probe = subprocess.run([receiver, "--check-drm"], env=env,
                               stdout=subprocess.DEVNULL, timeout=3)
        return probe.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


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


class HevcSource(Exception):
    """The source delivers compressed HEVC rather than H.264."""


def hevc_player_available():
    if os.environ.get("PINDI_HEVC") == "0" or os.environ.get("PINDI_DMABUF") == "0":
        return False
    if not os.access(BUNDLE / "pindi-hevc-test", os.X_OK):
        return False
    for node in Path("/sys/class/video4linux").glob("video*"):
        try:
            if node.joinpath("name").read_text().strip() == "rpi-hevc-dec" and os.access(
                    Path("/dev") / node.name, os.R_OK | os.W_OK):
                result = subprocess.run([BUNDLE / "pindi-hevc-test", "--check"],
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                        timeout=2, env=dict(os.environ, LD_LIBRARY_PATH=str(BUNDLE)))
                return result.returncode == 0
        except (OSError, subprocess.SubprocessError):
            continue
    return False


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
        ["stdbuf", "-oL", STANDARD_PLAYER, "--diag", source],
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


def play(source, direct=False, *, mode=None, stop=None, handoff=None):
    if mode is None:
        mode = "dmabuf" if direct else "nv12_copy"
    is_dmabuf = mode in ("v4l2_dmabuf", "dmabuf")
    if stop is None:
        stop = threading.Event()
        signal.signal(signal.SIGTERM, lambda *_: stop.set())
        signal.signal(signal.SIGINT, lambda *_: stop.set())
    ready = queue.Queue(maxsize=1)
    unsupported = threading.Event()
    full_ndi = threading.Event()
    hevc_source = threading.Event()
    license_suspected = threading.Event()
    children = []
    receiver_sample = (0, 0, 0, 0.0)
    metrics = {"packets": 0, "sdk_video_drops": 0, "frames": 0, "queue_video": 0,
               "max_frame_interval_ns": 0, "max_present_ns": 0, "flushes": 0, "resync_dropped": 0}
    age_lock = threading.Lock()
    rx_gaps = []
    age_samples = []
    measured_ages = []
    decode_samples = []
    frame_period_ms = 1000 / 30

    # One snapshot per presentation. Older renderers omit the drop counter.
    presentation = (0, None)

    def frame_status(line):
        nonlocal presentation
        parts = line.split(",")
        if len(parts) >= 3 and parts[0].isdecimal():
            shown = int(parts[0])
            stale = int(parts[5]) if len(parts) >= 6 and parts[5].isdecimal() else None
            presentation = (shown, stale)
            metrics["frames"] = shown
            metrics["max_frame_interval_ns"] = max(metrics["max_frame_interval_ns"], int(parts[1]))
            metrics["max_present_ns"] = max(metrics["max_present_ns"], int(parts[2]))
            if len(parts) >= 4:
                try:
                    age_us = int(parts[3])
                except ValueError:
                    age_us = -1
                # Only the in-process V4L2 pipeline reports the decoder time (OUTPUT QBUF to CAPTURE DQBUF).
                try:
                    decode_us = int(parts[4]) if len(parts) >= 5 else -1
                except ValueError:
                    decode_us = -1
                with age_lock:
                    if age_us >= 0:
                        measured_ages.append(age_us / 1000.0)
                    if decode_us >= 0:
                        decode_samples.append(decode_us / 1000.0)

    def receiver_status(line):
        nonlocal receiver_sample
        match = STREAM.fullmatch(line)
        if match:
            try:
                ready.put_nowait(match.groups())
            except queue.Full:
                pass
        elif line.startswith("DMABUF,"):
            frame_status(line.removeprefix("DMABUF,"))
        elif line.startswith("receiver_event "):
            fields = dict(item.split("=", 1) for item in line.split()[1:] if "=" in item)
            if fields.get("license_suspected") == "1":
                license_suspected.set()
            print("[advanced receiver]", line, flush=True)
        elif line.startswith("receiver_stats "):
            stats = {k: int(v) for k, v in (item.split("=", 1) for item in line.split()[1:])}
            if "max_rx_gap_us" in stats:
                with age_lock:
                    rx_gaps.append(stats["max_rx_gap_us"])
            metrics.update(stats)
            # Older receivers only report submitted packets.
            receiver_sample = (stats.get("received", stats["packets"]), stats["packets"],
                               stats.get("connections", 0), time.monotonic())
            shown, stale = presentation
            if "written" in stats and shown and (stale is not None or not is_dmabuf):
                in_flight = pending_frames(stats["written"], shown, stale or 0)
                metrics["in_flight"] = in_flight
                if mode not in ("v4l2_dmabuf", "hevc_dmabuf"):
                    with age_lock:
                        age_samples.append(stats.get("queue_age_ms", 0) + in_flight * frame_period_ms)
        else:
            if line.startswith(("No compatible active HDMI", "An active 1920x1080", "V4L2 H.264 crop")):
                unsupported.set()
            elif line.startswith("source_format "):
                fields = dict(item.split("=", 1) for item in line.split()[1:] if "=" in item)
                if fields.get("fourcc", "").upper().startswith("SHQ"):
                    full_ndi.set()
                elif fields.get("fourcc", "").upper() == "HEVC" and mode != "hevc_dmabuf":
                    hevc_source.set()
                elif fields.get("progressive") == "0":
                    unsupported.set()
            elif line.startswith("unexpected frame "):
                match = re.search(r"\bfourcc=([0-9a-fA-F]{8})\b", line)
                if match and fourcc_text(int(match[1], 16)).upper().startswith("SHQ"):
                    full_ndi.set()
                else:
                    unsupported.set()
            print("[advanced receiver]", line, flush=True)

    def direct_status(line):
        if line.startswith("DMABUF,"):
            frame_status(line.removeprefix("DMABUF,"))
        else:
            if line.startswith(("No compatible active HDMI", "An active 1920x1080")):
                unsupported.set()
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
    if mode == "hevc_dmabuf" or hevc_player_available():
        env["PINDI_HX_DETECT_HEVC"] = "1"
    try:
        receiver_started = time.monotonic()
        if mode == "v4l2_dmabuf":
            recv_env = dict(env)
            if handoff is not None:
                recv_env["PINDI_HX_WAIT_GO"] = "1"
            receiver = launch([BUNDLE / "pindi-advanced-hx-receive", "--drm", source],
                              stdin=subprocess.PIPE if handoff is not None else subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=recv_env)
        else:
            args = ["--hevc-pipe", source] if mode == "hevc_dmabuf" else [source, "0"]
            receiver = launch([BUNDLE / "pindi-advanced-hx-receive", *args],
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
            if hevc_source.is_set():
                raise HevcSource()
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
            if receiver.stdin is not None:
                receiver.stdin.close()
        rate = f"{numerator}/{denominator}"
        if mode == "v4l2_dmabuf":
            renderer = receiver
            renderer_thread = receiver_thread
        elif mode == "hevc_dmabuf":
            try:
                renderer = launch([BUNDLE / "pindi-hevc-test", numerator, denominator],
                                  stdin=receiver.stdout, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE, env=env)
                renderer_thread = pump(renderer.stderr, direct_status)
            finally:
                receiver.stdout.close()
        else:
            decode_args = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "warning",
                           "-fpsprobesize", "0", "-analyzeduration", "0", "-probesize", "32768",
                           "-flags", "low_delay", "-r", rate, "-f", "h264", "-c:v", "h264_v4l2m2m",
                           "-pixel_format", "nv12", "-num_output_buffers", "4",
                           "-num_capture_buffers", "8", "-i", "pipe:0", "-an"]
            try:
                if mode == "dmabuf":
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
            if mode == "nv12_copy":
                try:
                    renderer = launch([TOOLS / "pindi-advanced-hx-render", "nv12", "0", "0",
                                       numerator, denominator], stdin=decoder.stdout,
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
                finally:
                    decoder.stdout.close()
                pump(renderer.stdout, frame_status)
                renderer_thread = pump(renderer.stderr, renderer_status)

        output = mode
        print(f"[advanced] HX High 1920x1080 {rate}, output={output}", flush=True)

        tracked_pids = [os.getpid()] + [c.pid for c in children]
        last_cpu = proc_cpu_seconds(tracked_pids)
        last_time = last_frame_time = last_received_time = last_packet_time = time.monotonic()
        last_received = last_frames = observed_received = observed_packets = observed_frames = 0
        while not stop.wait(0.1 if is_dmabuf else 1):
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
                is_dmabuf and silence and 1790 <= now - receiver_started <= 1835
            )
            if is_dmabuf and frames and (silence or output_stall or suspected):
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
                    return play(source, mode=mode, stop=stop, handoff=lambda: stop_children(children))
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
                if hevc_source.is_set():
                    raise HevcSource()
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
            now_cpu = proc_cpu_seconds(tracked_pids)
            cpu_pct = max(0.0, (now_cpu - last_cpu) * 100.0 / elapsed)
            last_cpu = now_cpu
            with age_lock:
                gaps, rx_gaps[:] = list(rx_gaps), []
                m_ages, measured_ages[:] = list(measured_ages), []
                e_ages, age_samples[:] = list(age_samples), []
                d_times, decode_samples[:] = list(decode_samples), []
            in_flight_str = f"in_flight={metrics['in_flight']} " if "in_flight" in metrics else ""
            if presentation[1] is not None:
                in_flight_str += f"dropped_stale={presentation[1]} "
            if m_ages:
                age = (f"age_p50_ms={percentile(m_ages, 0.5):.1f} age_p95_ms={percentile(m_ages, 0.95):.1f} "
                       f"age_max_ms={max(m_ages):.1f} age_kind=measured {in_flight_str}")
            elif e_ages:
                age = (f"age_p50_ms={percentile(e_ages, 0.5):.1f} age_p95_ms={percentile(e_ages, 0.95):.1f} "
                       f"age_kind=estimate {in_flight_str}")
            else:
                age = ""
            if d_times:
                age += f"decode_p50_ms={percentile(d_times, 0.5):.1f} decode_p95_ms={percentile(d_times, 0.95):.1f} "
            if gaps:
                age += f"max_rx_gap_ms={max(gaps)/1000:.2f} "
            if "sdk_queue_video" in metrics:
                age += f"sdk_queue_video={metrics['sdk_queue_video']} "
            print(f"fps={(received-last_received)/elapsed:.2f} display_fps={(frames-last_frames)/elapsed:.2f} "
                  f"cpu_pct={cpu_pct:.1f} "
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


# The player gives up on its own after about 20 s without video, and prints stats every second once it runs.
FULL_NDI_START_SILENCE_S = 40
FULL_NDI_RUN_SILENCE_S = 10


def forward_player_output(child, start_silence=FULL_NDI_START_SILENCE_S, run_silence=FULL_NDI_RUN_SILENCE_S):
    """Relay the player's output; stop it when it falls silent (hung player ignores SIGTERM).

    Returns (exit status, whether the watchdog had to stop the player).
    """
    state = {"last": time.monotonic(), "running": False, "hung": False}

    def watchdog():
        while child.poll() is None:
            time.sleep(0.25)
            limit = run_silence if state["running"] else start_silence
            if time.monotonic() - state["last"] > limit:
                state["hung"] = True
                print(f"[advanced] Full NDI player silent for {limit:g} s; stopping it", flush=True)
                child.terminate()
                try:
                    child.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    child.kill()
                return

    threading.Thread(target=watchdog, daemon=True).start()
    # The web UI reads metrics from the service's main PID, so forward them.
    with child.stdout:
        for line in child.stdout:
            state["last"] = time.monotonic()
            text = line.decode(errors="replace").rstrip()
            if text.startswith(("fps=", "decoder requested=")):
                state["running"] = True
            print(text, flush=True)
    return child.wait(), state["hung"]


def play_speedhq(source, threads):
    """Run the experimental SpeedHQ player; returns only when the standard player should take over."""
    player = BUNDLE / "pindi-advanced-speedhq"
    env = dict(os.environ, LD_LIBRARY_PATH=str(BUNDLE), PINDI_SPEEDHQ_THREADS=threads)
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
                status, hung = forward_player_output(child)
                if hung:
                    sys.exit(1)  # systemd restarts the service and reconnects
                if status != 3:
                    sys.exit(status)
                print("[advanced] SpeedHQ player rejected the source format", flush=True)
            else:
                print(f"[advanced] SpeedHQ decoder unavailable for {threads} threading", flush=True)
        except (OSError, subprocess.TimeoutExpired) as error:
            print(f"[advanced] SpeedHQ player unavailable: {error}", flush=True)
    else:
        print(f"[advanced] SpeedHQ player not built: {player}", flush=True)


def play_full_ndi(source, player, threads):
    """Run the selected Full NDI path with standard playback available as fallback."""
    if player == "isp":
        try:
            child = subprocess.Popen([BUNDLE / "pindi-sdk-isp", source, "--continuous"],
                                     stdout=subprocess.PIPE, env=dict(os.environ, LD_LIBRARY_PATH=str(BUNDLE)))
        except OSError as error:
            print(f"[advanced] ISP unavailable: {error}", flush=True)
        else:
            def stop_isp(*_):
                child.terminate()
                raise SystemExit(0)

            signal.signal(signal.SIGTERM, stop_isp)
            signal.signal(signal.SIGINT, stop_isp)
            try:
                status, hung = forward_player_output(child)
            finally:
                if child.poll() is None:
                    child.kill()
                child.wait()
                signal.signal(signal.SIGTERM, signal.SIG_DFL)
                signal.signal(signal.SIGINT, signal.SIG_DFL)
            print(f"[advanced] ISP stopped: status={status} watchdog={hung}", flush=True)
    if player == "speedhq":
        play_speedhq(source, threads)
    print("[advanced] using standard player for Full NDI", file=sys.stderr, flush=True)
    exec_standard_player(["--diag", "--hwdec", "--play", source], "high")


def play_hx(source, pipeline):
    """Select the HX High output and preserve explicit pipeline overrides."""
    dmabuf_enabled = os.environ.get("PINDI_DMABUF") != "0"
    if pipeline != "ffmpeg" and not dmabuf_enabled:
        print(f"[advanced] PINDI_DMABUF=0 overrides PINDI_HX_PIPELINE={pipeline}; using NV12 copy", flush=True)
    if dmabuf_enabled and pipeline in ("auto", "direct"):
        if supports_direct_v4l2_drm():
            try:
                sys.exit(play(source, mode="v4l2_dmabuf"))
            except (OSError, RuntimeError) as error:
                if pipeline == "direct":
                    raise
                print(f"[advanced] direct V4L2/DRM failed: {error}; trying FFmpeg DMA-BUF", flush=True)
        elif pipeline == "direct":
            raise RuntimeError("PINDI_HX_PIPELINE=direct, but direct V4L2/DRM output is not available")
        else:
            print("[advanced] direct V4L2/DRM unavailable; trying FFmpeg DMA-BUF", flush=True)
    if dmabuf_enabled and (TOOLS / "libpindi-advanced-hx-dmabuf.so").is_file():
        try:
            sys.exit(play(source, mode="dmabuf"))
        except (OSError, RuntimeError) as error:
            print(f"[advanced] DMA-BUF failed: {error}; using NV12 copy", flush=True)
    sys.exit(play(source, mode="nv12_copy"))


def main():
    enable_performance_governor()
    source = sys.argv[1]
    os.environ["PINDI_OSD_SOURCE"] = source
    pipeline = hx_pipeline()
    full_ndi_player = read_choice("PINDI_FULL_NDI_PLAYER", FULL_NDI_PLAYERS, "isp")
    speedhq_threads = read_choice("PINDI_SPEEDHQ_THREADS", SPEEDHQ_THREADS, "slice")
    paths = f"hx_pipeline={pipeline} full_ndi_player={full_ndi_player}"
    if full_ndi_player == "speedhq":
        paths += f" speedhq_threads={speedhq_threads}"
    elif os.environ.get("PINDI_SPEEDHQ_THREADS"):
        paths += " (PINDI_SPEEDHQ_THREADS is ignored without PINDI_FULL_NDI_PLAYER=speedhq)"
    print(f"[advanced] playback paths: {paths}", flush=True)
    try:
        try:
            play_hx(source, pipeline)
        except HevcSource:
            try:
                sys.exit(play(source, mode="hevc_dmabuf"))
            except (OSError, RuntimeError, UnsupportedOutput) as error:
                raise UnsupportedOutput(f"HEVC hardware path failed: {error}") from error
    except FullNdiSource as error:
        print(f"[advanced] {error}", flush=True)
        play_full_ndi(source, full_ndi_player, speedhq_threads)
    except LowBandwidthFallback as error:
        if isinstance(error, SuspectedLicenseExpiry):
            print(f"[advanced] {error}", flush=True)
        print(f"[advanced] falling back to HX Low: {error}", file=sys.stderr, flush=True)
        exec_standard_player(["--diag", "--performance", source], "low")
    except UnsupportedOutput as error:
        print(f"[advanced] {error}; using standard HX High", file=sys.stderr, flush=True)
        exec_standard_player(["--diag", "--hwdec", "--play", source], "high")
    except (OSError, RuntimeError) as error:
        print(f"[advanced] {error}", file=sys.stderr, flush=True)
        sys.exit(1)


if __name__ == "__main__":
    main()
