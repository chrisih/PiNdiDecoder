# Experimental Full NDI SpeedHQ playback

This opt-in player decodes progressive 1920 × 1080 Full NDI SpeedHQ 4:2:2
directly into vc4 DRM buffers. A separate HDMI thread keeps the scanned-out
frame alive until the next plane commit completes. The ready queue holds up
to three frames and discards the oldest when full. This target is separate
from the regular player and is not included in the standard release.

Build on an ARM64 Pi with the authorized Standard and Advanced NDI SDK
headers and libraries, libdrm, libavcodec and libavutil development packages:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPINDI_BUILD_SPEEDHQ_EXPERIMENT=ON \
  -DNDI_ROOT=/path/to/standard-sdk -DNDI_ADVANCED_ROOT=/path/to/advanced-sdk
cmake --build build --target pindi-speedhq-experiment
```

With HDMI available to the test process and the normal player stopped:

```sh
sudo ./build/pindi-speedhq-experiment frame 'Exact NDI source name'
```

Use `slice` to compare slice threading. Set `PINDI_SPEEDHQ_SINGLE_READY=1`
to compare a single ready frame against the default queue of three.

On a Pi 3B, the three-frame queue with frame threading gave 29.83 HDMI fps
over 63 seconds at about 263 Mbit/s, with no SDK video drops and no replaced
ready frames. These results are for a synthetic high-detail test clip. A
longer run and end-to-end latency measurement are pending.
