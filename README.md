# PiNdiDecoder

Experimental video-only NDI receiver for Raspberry Pi 3B/3B+. Target: 1080p30 HDMI from NDI Screen Capture HX. Audio is out of scope.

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
The workflow targets Raspberry Pi OS Lite 64-bit Bookworm, using Debian Bookworm ARM64 and Cortex-A53 flags (-O3, LTO). Set Settings > Secrets and variables > Actions > Variables > NDI_SDK_URL to an authorized tar archive containing the extracted SDK headers and compatible ARM64 shared library. Self-extracting installers must be unpacked first. Use a trusted SDK source and verify its license and Pi 3 compatibility. The artifact contains the executable and README, not the SDK runtime. Install the matching NDI runtime on the Pi separately. Download the artifact from Actions, unpack it and run ./pindi --list. A successful CI build does not verify playback performance or runtime CPU compatibility.

## Experimental HDMI playback
Install libdrm2 on the Pi (libdrm-dev and pkg-config for local builds). On Raspberry Pi OS Lite with full KMS and a connected HDMI display, run `sudo pindi --play "exact source name"`. Ctrl-C stops playback. The original 60-second benchmark is unchanged. The renderer uses two UYVY dumb buffers, a black primary framebuffer and a hardware overlay plane; it copies each frame once and waits for vblank. No RGB fallback, audio, reconnect or resolution-change support yet. Requires DRM master and a compatible overlay. Hardware testing is pending.

## Optional Advanced HX bench

The ARM64 test tools receive compressed H.264 and pass it to the Raspberry Pi FFmpeg V4L2 decoder. A separate DRM program feeds the decoded 1080p NV12 frames to an existing CRTC and overlay plane. The default build creates the standard player. With the optional local runtime installed, the Quality profile uses the Advanced path for compatible H.264 and HDMI modes. Performance and Software retain the standard executable.

Build with a locally authorized NDI Advanced SDK, the usual standard-SDK settings, libdrm development headers, and Raspberry Pi FFmpeg with `h264_v4l2m2m` and native NV12 output.

```sh
cmake -S . -B build -DNDI_ROOT=/path/to/standard-sdk \
  -DPINDI_BUILD_ADVANCED_HX_TEST=ON -DNDI_ADVANCED_ROOT=/path/to/advanced-sdk
cmake --build build --target pindi-advanced-hx-receive pindi-advanced-hx-render pindi-advanced-hx-dmabuf
```

On an isolated test system, release DRM master before running the bench. Find the connected 1080p CRTC and a compatible NV12 overlay with `modetest -M vc4 -p`. The two IDs in this example are specific to the test Pi.

```sh
bash experiments/advanced-hx/run.sh build 'NDI source name' 30 97 98 30000/1001
```

The program expects an Annex B H.264 source and an active 1920 ? 1080 HDMI mode. Supply the actual source frame rate. The diagnostic runner uses a fixed frame cadence and a raw video pipe. It measures packet acquisition and DRM updates, and requires timestamp-aware playback and reconnect handling before service integration.

The receiver requests a keyframe after an initial video silence of six seconds when a connection exists. It buffers up to 64 compressed packets and 8 MiB between acquisition and the decoder pipe. If the limit is reached, capture stops with an explicit error and the writer drains the packets already queued.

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

The Quality service starts with DMA-BUF if the module is installed. It loads the
module only in its FFmpeg subprocess. The module imports the decoder capture
buffers into DRM and returns them to V4L2 after a later buffer is scanned out.
If the direct pipeline fails, the supervisor starts the NV12 copy pipeline.
Set `PINDI_DMABUF=0` in the service environment to select the copy pipeline
explicitly. The standard build and HX Low have no dependency on the module.

On KMS devices that expose an out-fence, the DMA-BUF module waits for the current
scanout confirmation and uses source delivery for pacing. On devices without
the required atomic properties it keeps the legacy vblank path. Set
`PINDI_DMABUF_ATOMIC=0` to select the legacy timing explicitly.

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
