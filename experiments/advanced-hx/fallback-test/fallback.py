import collections
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parent
RUNTIME = Path("/opt/pindi-advanced")
CLOCK = time.monotonic
STREAM = re.compile(r"first stream=1920x1080 nominal=(\d+)/(\d+)")
PROCESSES = []
STARTED = CLOCK()


def log(message):
    print(f"{CLOCK()-STARTED:.3f}s {message}", flush=True)


class Child:
    def __init__(self, command, *, env=None, stdin=None, stream=False, merge=False):
        stderr_target = subprocess.DEVNULL
        self.lines = collections.deque()
        self.process = subprocess.Popen(
            command, env=env, stdin=stdin,
            stdout=subprocess.PIPE if (stream or merge) else stderr_target,
            stderr=subprocess.STDOUT if merge else subprocess.PIPE, text=False,
        )
        PROCESSES.append(self)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for raw in self.process.stderr or self.process.stdout:
            self.lines.append(raw.decode(errors="replace").strip())

    def drain(self):
        while self.lines:
            yield self.lines.popleft()

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        if self.process.stdout:
            self.process.stdout.close()


def receiver(source, inject=False):
    env = dict(os.environ, PINDI_HX_SERVICE="1")
    if inject:
        env["PINDI_TEST_VIDEO_SILENCE"] = "1"
    return Child([ROOT / "receiver", source, "0"], env=env, stream=True)


def ready(child):
    deadline = CLOCK() + 12
    while CLOCK() < deadline and child.process.poll() is None:
        for line in child.drain():
            if match := STREAM.fullmatch(line):
                return match.groups()
        time.sleep(0.025)
    raise RuntimeError("no compatible H.264 keyframe within 12 seconds")


def render(child, rate):
    numerator, denominator = rate
    env = dict(os.environ,
               LD_PRELOAD=str(RUNTIME / "libpindi-advanced-hx-dmabuf.so"),
               PINDI_DMABUF_RATE_NUM=numerator,
               PINDI_DMABUF_RATE_DEN=denominator)
    player = Child([
        "ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "warning",
        "-probesize", "65536", "-analyzeduration", "1000000",
        "-r", f"{numerator}/{denominator}", "-f", "h264", "-c:v",
        "h264_v4l2m2m", "-pixel_format", "nv12", "-num_output_buffers",
        "8", "-num_capture_buffers", "12", "-i", "pipe:0", "-an",
        "-c:v", "wrapped_avframe", "-f", "null", "-",
    ], env=env, stdin=child.process.stdout)
    child.process.stdout.close()
    return player


def first_output(player, marker, seconds, failure="no HDMI frames before deadline"):
    deadline = CLOCK() + seconds
    while CLOCK() < deadline and player.process.poll() is None:
        for line in player.drain():
            if marker(line):
                return line
        time.sleep(0.025)
    raise RuntimeError(failure)


def low_player(source):
    low = Child(
        ["stdbuf", "-oL", "/usr/local/bin/pindi", "--diag", "--hwdec", "--play", source],
        env=dict(os.environ, PINDI_BANDWIDTH="low"), merge=True,
    )
    log(f"HX Low started pid={low.process.pid}")
    return low


def probe_low(source):
    probe = Child(
        ["stdbuf", "-oL", "/usr/local/bin/pindi", "--diag", source],
        env=dict(os.environ, PINDI_BANDWIDTH="low"), merge=True,
    )
    try:
        log(f"HX Low headless probe started pid={probe.process.pid}")
        def has_video(line):
            return bool(match := re.search(r"\bsdk_received=(\d+)", line)) and int(match[1]) > 0

        result = first_output(probe, has_video, 6, "HX Low probe received no video")
        log(f"HX Low headless probe confirmed video {result}")
    finally:
        probe.stop()


def dmabuf(line):
    return line.startswith("DMABUF,")


def low_output(line):
    return bool(match := re.search(r"\bdisplay_fps=([\d.]+)", line)) and float(match[1]) > 0


def wait_for_outage(high, player, seconds):
    packets = 0
    last_packet = last_display = CLOCK()
    connections = 0
    last_stats = 0.0
    deadline = CLOCK() + seconds
    while CLOCK() < deadline:
        for line in high.drain():
            if line.startswith("receiver_stats "):
                values = dict(field.split("=", 1) for field in line.split()[1:])
                current = int(values["packets"])
                connections = int(values["connections"])
                last_stats = CLOCK()
                if current != packets:
                    packets, last_packet = current, last_stats
        for line in player.drain():
            if dmabuf(line):
                last_display = CLOCK()
            else:
                log(f"DMA-BUF {line}")
        now = CLOCK()
        if high.process.poll() is not None or player.process.poll() is not None:
            return "Advanced pipeline exited"
        if packets and connections > 0 and now-last_stats < 0.7 and now-last_packet >= 1.0:
            return f"video silence={now-last_packet:.3f}s connections={connections} packets={packets}"
        if packets and now-last_packet < 0.7 and now-last_display >= 1.0:
            return f"DMA-BUF output stalled={now-last_display:.3f}s while H.264 packets still arrive"
        time.sleep(0.025)
    return None


def main():
    source = sys.argv[1]
    synthetic = "--inject" in sys.argv[2:]
    high = receiver(source, inject=synthetic)
    player = render(high, ready(high))
    log(f"HX High DMA-BUF active pid={high.process.pid} {first_output(player, dmabuf, 10)}")
    outage = wait_for_outage(high, player, 20 if synthetic else 1900)
    if outage is None:
        log("No qualifying outage")
        return 2
    log(f"Recovery triggered: {outage}")
    try:
        probe_low(source)
    except (OSError, RuntimeError) as err:
        log(f"HX Low probe failed: {err}")
        return 3

    candidate = recovered = None
    try:
        candidate = receiver(source)
        rate = ready(candidate)
        log(f"New receiver pid={candidate.process.pid} has H.264 keyframe")
        high.stop()
        player.stop()
        log("Old DMA-BUF pipeline released HDMI")
        recovered = render(candidate, rate)
        log(f"New HX High DMA-BUF displaying {first_output(recovered, dmabuf, 10)}")
        later = wait_for_outage(candidate, recovered, 12)
        if later:
            raise RuntimeError(later)
        log("Recovered HX High observed for 12 seconds")
    except (OSError, RuntimeError) as err:
        log(f"HX High recovery failed: {err}")
        if candidate:
            candidate.stop()
        if recovered:
            recovered.stop()
        high.stop()
        player.stop()
        low = low_player(source)
        log(f"HX Low displaying after recovery failure {first_output(low, low_output, 12)}")
        time.sleep(8)
        return 3
    return 0


def exit_on_signal(signum, _frame):
    raise SystemExit(128 + signum)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, exit_on_signal)
    try:
        sys.exit(main())
    finally:
        for child in reversed(PROCESSES):
            child.stop()
