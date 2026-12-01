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
