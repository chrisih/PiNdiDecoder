# Full NDI SpeedHQ playback

This player decodes progressive 1920 × 1080 Full NDI SpeedHQ 4:2:2 (`SHQ2`) and
4:2:0 (`SHQ0`) into `vc4` planar `YUV422` / `YUV420` DRM buffers. By default
(`PINDI_SPEEDHQ_DR1=1`) FFmpeg decodes directly into the DRM dumb buffers; setting
`PINDI_SPEEDHQ_DR1=0` decodes into cached RAM first and uploads planes in 64-byte
write-combining bursts so both memory paths can be compared on Cortex-A53. A
separate HDMI thread keeps the scanned-out frame alive until the next plane
commit completes. By default the ready queue holds one frame and a newer decoded
frame replaces it. Before decoding, the player drains the SDK queue and decodes
only the newest frame. The Quality service starts it as `pindi-advanced-speedhq`
for Full NDI sources when `--check` succeeds.

Build on an ARM64 Pi with the authorized Standard and Advanced NDI SDK
headers and libraries, libdrm, libavcodec and libavutil development packages:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPINDI_BUILD_SPEEDHQ_EXPERIMENT=ON \
  -DNDI_ROOT=/path/to/standard-sdk -DNDI_ADVANCED_ROOT=/path/to/advanced-sdk
cmake --build build --target pindi-advanced-speedhq
```

With HDMI available to the test process and the normal player stopped:

```sh
sudo ./build/pindi-advanced-speedhq slice 'Exact NDI source name'
./build/pindi-advanced-speedhq --check
```

`--check` reports whether the SpeedHQ decoder supports slice or frame threads.
It fails (exit status 3) without slice threads, which FFmpeg adds in 7.1;
older versions decode SpeedHQ on one thread. Frame threading with N threads
delays output by up to N − 1 frames, so `slice` is the low-latency choice.

Settings:

| Variable | Effect |
|---|---|
| `PINDI_SPEEDHQ_READY` | Ready queue length 1–3 (default 1) |
| `PINDI_SPEEDHQ_SINGLE_READY` | Forces a ready queue of 1 |
| `PINDI_SPEEDHQ_DR1` | `1` (default) = direct DR1 into DRM buffers; `0` = cached RAM decode + 64B burst upload |
| `PINDI_SPEEDHQ_DRAIN=0` | Decode every SDK frame instead of only the newest |
| `PINDI_SPEEDHQ_ALLOW_SINGLE` | Let `--check` succeed without slice threads |
| `PINDI_HDMI_REFRESH` | Preferred HDMI refresh rate (20–120) |

The player logs the source format before it opens HDMI and exits with status 3
for other formats, sizes or interlaced video. It exits after five seconds
without video or HDMI updates so the service can restart it. The `fps=` line
reports `queue_video`, `stale_dropped` and the local frame age (`age_*_ms`)
from SDK hand-over to the completed plane update.

On a Pi 3B, the earlier three-frame queue with frame threading gave 29.83
HDMI fps over 63 seconds at about 263 Mbit/s, with no SDK video drops and no
replaced ready frames. These results are for a synthetic high-detail test
clip. The single-frame default and slice threading still need to be measured.
