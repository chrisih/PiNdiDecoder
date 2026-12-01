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
