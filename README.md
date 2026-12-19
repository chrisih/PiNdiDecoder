# PiNdiDecoder

Experimental NDI receiver for Raspberry Pi 3B/3B+ and Raspberry Pi 4B. Target: 1080p30 HDMI from NDI Screen Capture HX. The managed player also outputs stereo HDMI audio.

## First milestone
Measure native SDK receive performance before implementing DRM/KMS rendering. No hardware acceleration or 30 FPS performance is guaranteed.

## Build
Install Raspberry Pi OS Lite and a compatible official Linux NDI SDK separately (https://ndi.video/for-developers/ndi-sdk/). Do not redistribute SDK binaries.

```sh
sudo apt install build-essential cmake
cmake -S . -B build -DNDI_ROOT=/path/to/sdk
cmake --build build -j2
./build/pindi --list
./build/pindi 'exact source name'
```

Use wired LAN and configure the source for 1080p30. CPU percentage uses 100% per core. SDK drops are cumulative. HDMI rendering and latency measurement are not yet implemented.

## Roadmap
- [ ] Verify SDK compatibility and benchmark Pi 3.
- [ ] Direct DRM/KMS video output with bounded buffering.
- [ ] Automatic reconnect and systemd service.
- [ ] Web source selection.

## GitHub Actions: Pi 3B ARM64
The workflow targets Raspberry Pi OS Lite 64-bit Bookworm, using Debian Bookworm ARM64. Each release includes a Pi 3 package (Cortex-A53) and a Pi 4 package (Cortex-A72), both built with -O3 and LTO. The installer and Web UI select the package from the board model. For the first update from a Web UI released before dual builds, use the new release installer to select the Pi 4 build immediately. Set Settings > Secrets and variables > Actions > Variables > NDI_SDK_URL to an authorized tar archive containing the extracted SDK headers and compatible ARM64 shared library. Self-extracting installers must be unpacked first. Use a trusted SDK source and verify its license and Pi 3 compatibility. The artifact contains the executable and README, not the SDK runtime. Install the matching NDI runtime on the Pi separately. Download the artifact from Actions, unpack it and run ./pindi --list. A successful CI build does not verify playback performance or runtime CPU compatibility.

## Experimental HDMI playback
Install libdrm2 on the Pi (libdrm-dev and pkg-config for local builds). On Raspberry Pi OS Lite with full KMS and a connected HDMI display, run `sudo pindi --play "exact source name"`. Ctrl-C stops playback. The original 60-second benchmark is unchanged. The renderer uses two UYVY dumb buffers, a black primary framebuffer and a hardware overlay plane; it copies each frame once and waits for vblank. Direct CLI video playback does not start the service audio helper. Requires DRM master and a compatible overlay. Hardware testing is pending.

## Optional Advanced HX bench

The ARM64 test tools receive compressed H.264 and pass it to the Raspberry Pi FFmpeg V4L2 decoder. A separate DRM program feeds the decoded 1080p NV12 frames to an existing CRTC and overlay plane. The default build creates the standard player. With the optional local runtime installed, the Quality profile uses the Advanced path for compatible H.264 and HDMI modes. Performance and Software retain the standard executable.

Build with a locally authorized NDI Advanced SDK, the usual standard-SDK settings, libdrm development headers, and Raspberry Pi FFmpeg with `h264_v4l2m2m` and native NV12 output.

```sh
cmake -S . -B build -DNDI_ROOT=/path/to/standard-sdk \
  -DPINDI_BUILD_ADVANCED_HX_TEST=ON -DNDI_ADVANCED_ROOT=/path/to/advanced-sdk
cmake --build build --target pindi-advanced-hx-receive pindi-advanced-hx-render pindi-advanced-hx-dmabuf
```

On an isolated test system, release DRM master before running the bench. Pass two zero IDs for automatic detection of the active HDMI CRTC and NV12 overlay, or supply both IDs from `modetest -M vc4 -p`.

```sh
bash experiments/advanced-hx/run.sh build 'NDI source name' 30 0 0 30000/1001
```

The program expects an Annex B H.264 source. The FFmpeg DMA-BUF and copy outputs search the DRM cards for an active progressive 1920x1080 or 1920x1200 HDMI display. On the latter, they center the 1080-line picture with a 60-line offset. The release installer also updates the standalone renderer on images with the existing Full HD boot logo in `/opt/pindi-boot-splash`. The web updater leaves that separate renderer in place.

Supply the actual source frame rate. The diagnostic runner uses a fixed frame cadence and a raw video pipe. It measures packet acquisition and DRM updates, and requires timestamp-aware playback and reconnect handling before service integration.

The receiver requests a keyframe after an initial video silence of six seconds when a connection exists. It holds at most 64 compressed packets and 8 MiB between acquisition and the decoder pipe, but only for a short time: if the oldest queued packet is older than `PINDI_HX_MAX_QUEUE_MS` (default 100 ms, range 20–2000) or the queue is full, the receiver discards the queued packets, requests a keyframe and resumes at the next keyframe instead of letting latency grow. The receiver appends an H.264 access unit delimiter after each packet so FFmpeg's raw H.264 parser releases the picture immediately instead of waiting for the next packet. Set `PINDI_HX_AUD=0` to compare without it. The receiver reports the source FourCC and scan type once and exits with status 3 for Full NDI (SpeedHQ) or interlaced sources.

For a local service deployment, install the two Advanced executables and
`experiments/advanced-hx/service.py` in `/opt/pindi-advanced`, together with the
authorized ARM64 SDK library named `libndi_advanced.so.6` and the built module
`libpindi-advanced-hx-dmabuf.so`. Install the matching
`webui.py` as `/usr/local/bin/pindi-webui`. The library is loaded from the local
bundle. The Quality profile uses the source frame rate and discovers the active
HDMI CRTC and NV12 plane. If the source format or HDMI mode is unsupported,
Quality falls back to the standard player. Transient errors are handled by the
existing service restart policy. The Advanced SDK runtime is obtained separately
from its vendor.

On a Pi 4 Model B, Quality tries the in-process V4L2 M2M + DRM Atomic
pipeline first (`pindi-advanced-hx-receive --drm`, `output=v4l2_dmabuf`).
If unavailable or unable to start, it tries FFmpeg DMA-BUF (`output=dmabuf`)
and then NV12 copy (`output=nv12_copy`). Pi 3 and unrecognized boards start
with FFmpeg. See [Optional playback paths](#optional-playback-paths).

The direct pipeline feeds compressed H.264
Annex-B access units directly into `/dev/video10` (`bcm2835-codec`), exports
`V4L2_PIX_FMT_NV12` capture buffers as DMA-BUFs into `vc4` DRM with
`OUT_FENCE_PTR` scanout synchronization, and skips the `ffmpeg` subprocess, pipe
and `LD_PRELOAD` wrapper. `PINDI_DMABUF=0` selects the copy pipeline explicitly
and takes precedence over `PINDI_HX_PIPELINE`.
After DMA-BUF playback starts, a video or HDMI stall triggers a short HX Low
probe without opening HDMI. If the probe receives video, one replacement
Advanced receiver is prepared while the current output still owns HDMI. The
supervisor hands HDMI to the replacement DMA-BUF pipeline once a keyframe is
ready. If recovery fails or the replacement stalls, it falls back to HX Low.
The standard build and HX Low have no dependency on the module.

On KMS devices that expose an out-fence, the DMA-BUF module waits for the current
scanout confirmation and uses source delivery for pacing. On devices without
the required atomic properties it keeps the legacy vblank path. Set
`PINDI_DMABUF_ATOMIC=0` to select the legacy timing explicitly.

Both HX outputs require an active progressive 1920 × 1080 mode and log its
refresh rate. For HX tests, select the HDMI mode with the kernel parameter
`video=HDMI-A-1:1920x1080@60` (or `@30`) and compare both.

### Full NDI in the Quality profile

The Quality service selects the player by source format:

| Source | Player |
|---|---|
| H.264 (HX), progressive 1080p | Advanced HX pipeline (DMA-BUF or NV12 copy) |
| SpeedHQ (Full NDI) | ISP (1080p progressive, NV12); standard player if unavailable or unsupported |
| Other formats or interlaced | standard player (`--hwdec --play`) |

The direct SpeedHQ player is opt-in (`PINDI_FULL_NDI_PLAYER=speedhq`, see
[Optional playback paths](#optional-playback-paths)). It needs a SpeedHQ
decoder with slice threads, which FFmpeg provides from version 7.1 (Trixie).
With FFmpeg 5.1 (Bookworm) the check fails and Full NDI uses the standard
player. `install.sh --advanced-sdk` builds the player when libdrm and
libavcodec development files are available. See
[experiments/speedhq/README.md](experiments/speedhq/README.md) for its settings
and Pi 3B measurements. `PINDI_SPEEDHQ_THREADS` (`slice` by default, or
`frame`) selects the threading mode. `frame` decodes several frames in parallel
for more throughput but delays every picture by three frames; compare the modes
with `display_fps`, `age_p50_ms` and `lost_pct` in the `fps=` line.

### Optional playback paths

Use player service environment variables to override the board defaults.
Full NDI uses the SDK-to-ISP player on both boards.

| Variable | Values | Effect |
|---|---|---|
| `PINDI_HX_PIPELINE` | `auto` (Pi 4B default), `ffmpeg` (other boards), `direct` | `auto` tries the in-process V4L2 M2M + DRM pipeline first (receiver built with libdrm, `--check-drm` succeeds) and continues with the FFmpeg DMA-BUF module and NV12 copy if it is unavailable or fails. `direct` allows only that pipeline; if it is unavailable or fails, the service exits and systemd restarts it. |
| `PINDI_HX_PACE` | `0` (default), `1` | In direct HX with atomic DRM, smooth early picture changes when HDMI runs at twice the source rate (e.g. 59.94 Hz for 29.97 fps). This may cost one HDMI refresh of latency. Requires a rebuilt Advanced receiver. |
| `PINDI_FULL_NDI_PLAYER` | `isp` (default), `standard`, `speedhq` | The ISP uses NV12 (4:2:0). Select `standard` to bypass it. `speedhq` plays Full NDI with `pindi-advanced-speedhq`. The standard player takes over if the player is not built, `--check` fails, or it rejects the source format. |
| `PINDI_SPEEDHQ_THREADS` | `slice` (default), `frame` | Threading mode of the SpeedHQ player. Ignored unless `PINDI_FULL_NDI_PLAYER=speedhq`. |
| `PINDI_ISP_DEPTH` | `2` (Pi 4B default), `3` (other boards) | Frames the ISP player queues before it shows the first ISP result. Depth 2 can show the picture up to one frame (33 ms at 30 fps) earlier, but leaves the ISP less slack. If the ISP does not return a frame within 2 s, the player exits and the service continues with the standard player. Use the same source to compare `age_p95_ms`, `queue_video` and `display_fps` at both depths. |

Unknown values are ignored with a warning in the journal, and the service logs
the active selection at start (`[advanced] playback paths: ...`). Set the
variables with a systemd drop-in:

```sh
sudo systemctl edit pindi-player.service
```

```ini
[Service]
Environment=PINDI_FULL_NDI_PLAYER=speedhq
Environment=PINDI_SPEEDHQ_THREADS=frame
```

`systemctl edit` reloads systemd; apply the change with
`sudo systemctl restart pindi-player.service`. To return to the defaults, remove
`/etc/systemd/system/pindi-player.service.d/override.conf`, run
`sudo systemctl daemon-reload` and restart the service.

The Quality service also sets the CPU governor itself when it is started
manually; see [Raspberry Pi tuning](#raspberry-pi-tuning) for the service-wide
settings.

### Latency metrics

All players print `age_p50_ms`, `age_p95_ms` and `age_max_ms` (or a subset) in
their `fps=` lines, and the web UI shows the local latency. *Local* means from
the SDK hand-over to the completed HDMI update; network and sender latency are
not included. The standard player, the SpeedHQ player and the in-process HX
`v4l2_dmabuf` pipeline (`age_kind=measured`) measure each frame directly via V4L2
timestamp propagation and KMS out-fence completion. The fallback FFmpeg HX
pipeline cannot follow a frame through FFmpeg and reports an estimate
(`age_kind=estimate`) based on queue age and the number of pictures in flight.
The DMA-BUF renderer reports `dropped_stale`, the cumulative number of
decoded pictures replaced before scanout. The estimate subtracts those
pictures as well as displayed frames from the pipe write count. An older
DMA-BUF module without this counter cannot supply a reliable estimate.
The direct path uses measured timestamps independently of these counters.
`max_frame_interval_ms` and `max_present_ms` are maxima of the last interval.
The in-process `v4l2_dmabuf` pipeline also reports `decode_p50_ms` and
`decode_p95_ms`: the time from queuing an access unit on the V4L2 decoder until
the decoded picture is dequeued. The rest of `age_*` is input queueing, the
one-frame mailbox and the scanout wait. The web UI shows the decoder time when
it is available.

The HX receiver reports `max_rx_gap_ms` through the supervisor. This is the
longest interval between SDK video deliveries in the latest receiver samples.
Compare it with `max_frame_interval_ms` at HDMI. Their sample windows can
differ by one receiver update. A large input gap can originate at the sender,
on the network or in the receiver. Older receivers omit the metric.

To test smoother playback, set `PINDI_HX_PACE=1` in the player service and
look for `DMABUF cadence=2:1`. After ten presentations, the presenter can
wait just past the intervening refresh before submitting an early picture.
It skips the wait if the predicted age at submission exceeds one source
period plus 1 ms. The decoder and its one-slot mailbox remain independent.
The setting has no effect on FFmpeg, Full NDI or other refresh ratios.

For end-to-end values, film a running clock on the sender screen and the HDMI
output with one camera and compare the two times over several frames.

To compare the HX pipelines on your hardware, run the Quality profile for a few
minutes with `PINDI_HX_PIPELINE=ffmpeg` (`age_kind=estimate`) and
then with `PINDI_HX_PIPELINE=auto` (`output=v4l2_dmabuf`, `age_kind=measured`),
and compare `display_fps`, `age_p50_ms`, `age_p95_ms`, `cpu_pct` and the
camera measurement. Check the actual `output` field after each start.

`PINDI_HDMI_REFRESH` (20–120) makes the standard and SpeedHQ players prefer an
HDMI mode with that refresh rate, for example `30` or `60`.

### Standard playback profiles

The Performance profile intentionally requests the sender's low-bandwidth
stream (HX Low for an HX source). It trades resolution and bitrate for lower
load. Use Quality for the full-bandwidth stream. The optional H.264 decoder
hook is loaded only for Performance, explicit hardware decoding, or software
tracing on supported 64-bit ARM glibc builds. Hardware decoding is selected
only when Linux exposes an accessible V4L2 H.264 decoder. Other codecs use the
SDK's normal decoder path. Standard playback does not require the hook.

The player service uses systemd to restart after a watchdog exit. Use the
service for unattended playback and ensure it can acquire the HDMI DRM device.

### Raspberry Pi tuning

The player service applies these settings in every profile and restores the
previous values when it stops (`ExecStopPost`). Set the variables with a
systemd drop-in as shown in [Optional playback paths](#optional-playback-paths).

| Variable | Default | Effect |
|---|---|---|
| `PINDI_CPU_GOVERNOR` | enabled | Sets the `performance` CPU governor. With the default `ondemand` governor the firmware lowers the ARM, core and SDRAM clocks while the CPUs are idle. `0` keeps the system governor. |
| `PINDI_RT_PRIORITY` | `10` | `SCHED_FIFO` priority (1–49) of the HDMI presentation threads (standard player, SpeedHQ player, both DMA-BUF outputs). Decoding and network threads keep normal scheduling. The ISP player receives and presents in one thread and also keeps normal scheduling. `0` disables it. If the kernel refuses real-time scheduling, the player logs it and continues. |
| `PINDI_RPS_CPUS` | unset | Hexadecimal CPU mask for Receive Packet Steering on all network interfaces except `lo`, for example `e` for CPUs 1–3. USB and network interrupts are handled on CPU0; RPS moves the packet processing to the other cores. |
| `PINDI_VIDEO_ONLY` | enabled | With an NDI 6.4 or later runtime, the video receivers of all players request a video-only stream (video and metadata, no audio). HDMI audio has its own audio-only receiver, so the video connection no longer carries a second copy of the audio. With an older runtime the players log `video-only receive needs NDI 6.4` and keep the combined stream. `0` keeps the combined stream. |
| `PINDI_OSD` | enabled | Shows the selected NDI source name in the lower-right corner for five seconds after the first displayed frame. The dark translucent label is at most half the HDMI width and uses a separate ARGB DRM overlay plane. `0` disables it. If no free overlay plane is available, playback continues without the label. |
| `PINDI_OSD_SECONDS` | `5` | Label duration in seconds (1–30), for testing or local preferences. |

The `fps=` lines of the standard player (`--diag`) report the network
interface of the default route (override with `PINDI_NET_IFACE`), its receive
rate in Mbit/s, and `irq_cpu_max_pct` / `irq_cpu`, the CPU with the highest
hard and soft interrupt load. Try `PINDI_RPS_CPUS=e` only when that CPU is
close to saturation at high bitrates, and keep it only if `sdk_video_drops` or
`display_fps` improve.

**Network.** On the Pi 3B and 3B+ all USB traffic, including Ethernet, shares one
480 Mbit/s USB 2.0 bus. The Pi 3B's built-in port runs at 100 Mbit/s, and a USB
Gigabit adapter or the Pi 3B+'s built-in Gigabit port reaches roughly
300 Mbit/s in practice. Full NDI 1080p needs most of that, so keep other USB
devices (storage, cameras) idle during playback. HX streams need far less.
`install.sh --wired-only` checks for an IPv4 default route on a physical Ethernet interface with
carrier, including USB adapters.

**Cooling and power.** The firmware lowers the clocks on undervoltage (below
about 4.63 V) and on high temperature. The Pi 3B+ also reduces the ARM clock
from 1.4 to 1.2 GHz above its soft limit of 60 °C. Use the recommended 2.5 A
power supply and a heatsink or fan. The web UI shows the ARM clock, the
governor, and the current and since-boot limits from `vcgencmd get_throttled`
(undervoltage, frequency capped, throttled, soft temperature limit). With good
cooling, for example, `install.sh --temp-soft-limit 65` writes `temp_soft_limit`
to `/boot/firmware/config.txt` on a Pi 3B+ or 3A+. The accepted range is
60–70 °C. Higher values can cause instability. [Raspberry Pi config.txt reference](https://www.raspberrypi.com/documentation/computers/config_txt.html#overclocking-options). Remove the
`PiNdiDecoder thermal` block to return to the default.

**GPU clocks.** The web UI also shows the VideoCore core, H.264 and ISP clocks
(`vcgencmd measure_clock`; `0` means the block is idle). The firmware raises
them to the turbo values (400 MHz on the Pi 3) only while the ARM is busy, which
the `performance` governor ensures. On a Pi 3 with Bluetooth the serial console
uses the mini UART, whose baud rate follows the core clock, so `enable_uart=1`
in `config.txt` implies `core_freq=250` (unless `force_turbo=1`). The web UI
shows a note in that case. If the serial console is not needed, remove
`enable_uart=1`; otherwise `dtoverlay=disable-bt` moves the console to the
PL011 UART and frees the core clock (`dtoverlay=miniuart-bt` does not, because
Bluetooth on the mini UART needs a fixed core clock as well).

**Overclocking** is not applied by PiNdiDecoder. Consider it only when the
web UI shows no limits and the CPU is still saturated. The documented defaults
are:

| Model | `arm_freq` | `core_freq` | `h264_freq` | `sdram_freq` |
|---|---:|---:|---:|---:|
| Pi 3B | 1200 | 400 | 400 | 450 |
| Pi 3B+ | 1400 | 400 | 400 | 500 |

Raise values in small steps, keep `force_turbo=0`, and check stability and
`vcgencmd get_throttled` under load. Combining `force_turbo=1` with
`over_voltage` sets a permanent warranty bit. The Advanced SDK's
`ndi-benchmark` (in its `bin/` directory) decodes one 1080p stream per core
without networking and reports how many the CPU handles in real time; use it to
compare clock and cooling settings without a sender.

**NDI SDK version.** Use NDI 6.4 or later on the Pi: it adds the video-only
receive mode and fixes a crash from unaligned memory accesses on some ARM
platforms and clock drift on Linux.

### NDI configuration file

If `/etc/pindi/ndi-config.v1.json` exists, the player service and the source
search set `NDI_CONFIG_DIR=/etc/pindi` for all players, unless the variable is
already set. Without the file the SDK reads `$HOME/.ndi/ndi-config.v1.json`
(for the root service `/root/.ndi/`). Create the file as root and restart the
player service after each change. Example:

```json
{
  "ndi": {
    "adapters": { "allowed": ["192.168.1.50"] },
    "rudp": { "recv": { "enable": true } },
    "vendor": { "name": "Example", "id": "your-vendor-id" }
  }
}
```

- `adapters.allowed` binds NDI to the listed local addresses, for example the
  USB Ethernet adapter, so that discovery and video do not use Wi-Fi. Give that
  interface a fixed address or a DHCP reservation; NDI might fail to work if a
  listed address does not exist.
- Reliable UDP (`rudp`) is the default transport and the one NDI recommends.
  To compare transports, disable it with `"rudp": { "recv": { "enable": false } }`;
  the receiver then uses multi-TCP, and additionally with
  `"tcp": { "recv": { "enable": false } }` unicast UDP. Compare
  `sdk_video_drops`, `display_fps`, `age_p95_ms` and `irq_cpu_max_pct` over
  several minutes, and return to the default unless another transport is
  clearly better on your network.
- `vendor` is only needed for the Advanced SDK. Without a vendor ID from NDI
  (licensing@ndi.video), receiving compressed HX or SpeedHQ streams in
  passthrough stops after 30 minutes per process. The Quality service then
  falls back to the standard player (HX Low for HX sources, and the web UI
  reports a suspected evaluation expiry). Omit the block otherwise.

### TV remote over HDMI-CEC

When the TV forwards Channel Up or Channel Down over HDMI-CEC, PiNdiDecoder
steps through the alphabetically sorted NDI sources and wraps at either end.
A source change keeps the current playback profile and enables autostart with
the selected source. Holding a key does not cycle repeatedly. HDMI-CEC must be
enabled on the TV. Some TVs handle the channel keys locally, even with CEC enabled.

The web service requires the Linux CEC input device and the optional
`cec-ctl` utility (Debian package `v4l-utils`). It registers as
`PiNdiDecoder` when the HDMI adapter has no logical CEC address.
The managed player starts a separate audio-only NDI receiver for the selected source in all playback profiles. NDI FrameSync adapts the audio stream to the ALSA playback clock at 48 kHz stereo. Source changes and service shutdown stop the previous audio process. On first setup, sign in to the web interface as `admin` with `christuskirche1966`. Use the password change link to set a device-specific password. Updates preserve existing credentials. The dashboard plots temperature, player CPU usage and HDMI frame rate over the last five minutes while the page is open. The web interface can disable or enable HDMI audio globally across sources, profiles and reboots. Saving a changed setting briefly restarts active playback. To force mute independently of the web setting, set `PINDI_AUDIO=0` in the **player** service environment. The Pi 3 defaults to `hdmi:CARD=vc4hdmi,DEV=0`. On Pi 4 the audio helper follows the first connected HDMI port, preferring HDMI0 if both are connected. Set `PINDI_AUDIO_DEVICE` to override the ALSA output. Local builds require `libasound2-dev`.

Set `PINDI_CEC=0` in the web service environment to disable remote input.

### GitHub release and local Advanced runtime

Install or update the standard player through the usual GitHub release. The
release includes the project-owned NV12 renderer, DMA-BUF module and supervisor
inside the web UI asset. If a compatible Advanced runtime is already provisioned,
the Quality profile takes those helpers from the installed release automatically.
Without the runtime it uses the standard Quality path. Rollback restores the
helpers associated with the previous web UI.

For a new Advanced installation, obtain the authorized Linux ARM64 SDK from
[NDI](https://ndi.video/for-developers/ndi-advanced/), then build
`pindi-advanced-hx-receive` locally as described above. Place that executable and
the licensed runtime with SONAME `libndi_advanced.so.6` in
`/opt/pindi-advanced`. The two files are local prerequisites for the Advanced
profile. The GitHub archive contains neither file. SDK trial limits apply.

NDI® is a registered trademark of Vizrt NDI AB. [NDI](https://ndi.video/)

### Install both NDI runtimes

Run the release's `install.sh` as a regular user on the Pi. It downloads the
latest public binary and verifies its checksum. A local `--artifact FILE`
can be supplied for offline use. The standard SDK is downloaded from NDI when
needed. Use `--standard-sdk ARCHIVE_OR_DIR` to supply it locally instead.
Supply the separately obtained Advanced SDK with `--advanced-sdk ARCHIVE_OR_DIR`.
The installer lets you review the vendor license for each archive, builds the
Advanced receiver locally and installs its library separately.
Rebuild an existing Advanced receiver with the release installer to enable the
fast connection-aware stall detection, the real-time presentation thread and the
decoder timing of the in-process HX pipeline, the real-time presentation of the
SpeedHQ player, video-only receive in all Advanced players and
`PINDI_ISP_DEPTH`. The Web UI update installs the supervisor
and output modules, while the locally linked receiver is built by the installer.

```sh
bash install.sh --advanced-sdk /path/to/Install_NDI_Advanced_SDK_v6_Linux.tar.gz
```

Add `--check` to validate and build without installing anything. For an offline
check provide `--artifact` and both SDKs; the Pi needs the existing runtime
dependencies and a compiler. Advanced HX High requires a Raspberry Pi FFmpeg
build with the NV12 output option on `h264_v4l2m2m`.
# Quiet HDMI boot on Raspberry Pi OS

The release archive includes an optional helper to hide Linux boot messages
and the login prompt on the foreground HDMI console. It preserves serial
console settings and the system journal. Run these commands on the Pi from
the extracted release archive:

```sh
sudo python3 quiet-hdmi-boot.py enable
sudo reboot
```

Use SSH or switch to another virtual console for maintenance. This setting
does not control Raspberry Pi firmware output or install a boot animation.
To restore the saved boot settings, run
`sudo python3 quiet-hdmi-boot.py disable` and reboot.

### Remote control on the local network

The installer enables the web controller at boot and advertises the player via
mDNS/DNS-SD as `_pindi-ctrl._tcp.local.`. On Linux, run
`avahi-browse -rt _pindi-ctrl._tcp` to resolve each instance's host and port.
Use that address for the API. The web login also authenticates API requests.
HTTP Basic credentials travel over unencrypted HTTP, so use a trusted LAN and
change the shared initial password before enabling access for other users.

Example shell commands (curl prompts for the current admin password):

```sh
api=http://ndiplayer.local:8080/api/v1
curl -u admin "$api/sources"
curl -u admin "$api/status"
curl -u admin -H 'Content-Type: application/json' -d '{"source":"LAPTOP (Screen Capture)"}' "$api/source"
curl -u admin -H 'Content-Type: application/json' -d '{}' "$api/reboot"
```

Use the exact source name returned by the first call. Selecting it saves the
selection and starts playback using the current profile and existing boot
preference. A successful response confirms the service restart. Check status
for received frames. Reboot returns HTTP 202 when systemd accepts the request.


### Player service updates and recovery

The installer and web updater require a matched player, web controller,
administration module and systemd units. Use the installer to migrate a
release that predates the recovery service. A web update or manual rollback
runs in a separate systemd job. The web response acknowledges scheduling.
Check the result with `journalctl -u pindi-update.service`.

Before a change, the administration module saves a durable transaction
journal and records service enablement and activity. An interrupted update
is replayed by pindi-recovery.service before playback and the web controller
start. The player health check verifies a stable playback process.
Check frame and HDMI diagnostics separately. The installer includes locally
compiled Advanced playback files in the transaction when an SDK is supplied.
The standard SDK, OS packages and boot settings are managed separately.
