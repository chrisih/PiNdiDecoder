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
for Full NDI sources only when `PINDI_FULL_NDI_PLAYER=speedhq` is set and
`--check` succeeds (see "Optional playback paths" in the main README);
The default Full NDI path uses the ISP when available. `PINDI_SPEEDHQ_THREADS=slice|frame`
selects the threading mode the service passes to the player.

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
delays output by N − 1 frames, because FFmpeg returns the first picture only
once every thread has work. `slice` is therefore the low-latency choice and
`frame` the throughput choice. The player sets `AV_CODEC_FLAG_LOW_DELAY` only
for `slice`: FFmpeg refuses frame threading together with that flag and
silently falls back to one thread. The `decoder` line reports the threading
FFmpeg really activated (`active=`, `threads=`), and the player warns when it
differs from the request.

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
from SDK hand-over to the completed plane update. The age excludes the time a
frame waited in the SDK queue, so read it together with `queue_video`. In
`frame` mode `decode_ms` is only the time the main thread waited for the oldest
frame, not the decode time of one frame.

A frame can be lost in three places: in the SDK queue (`sdk_video_drops`) and
by the drain loop (`stale_dropped`), both before the decoder, and by the ready
queue after it (`ready_replaced`). `lost_total` is their sum and `lost_pct` its
share of all frames offered (decoded + `sdk_video_drops` + `stale_dropped`).
To compare `slice` and `frame`, run each for a few minutes and compare
`display_fps`, `age_p50_ms` / `age_p95_ms` and `lost_pct`.

On a Pi 3B with a USB Gigabit Ethernet adapter (the built-in port is limited
to 100 Mbit/s), the earlier three-frame queue with frame threading gave 29.83
HDMI fps over 63 seconds at about 263 Mbit/s, with no SDK video drops and no
replaced ready frames. All USB devices share the Pi 3's 480 Mbit/s USB 2.0
bus, so this is close to the practical limit. These results are for a
synthetic high-detail test clip.

A Full NDI 1080p29.97 source on a Pi 3B (commit `73cdb8d`) gave:

| Threading | HDMI fps | Local p95 age | Lost frames |
|---|---:|---:|---:|
| `slice` (default) | 25.99 | 58 ms | 123 (13.5 %) |
| `frame`, run 1 | 29.04 | 159 ms | 41 (4.5 %) |
| `frame`, run 2 | 27.76 | 166 ms | 69 (7.5 %) |

`frame` ran with four decoder threads and showed more frames with fewer losses,
but its local age was about 100 ms higher, matching the three extra frames of
delay. Before the `AV_CODEC_FLAG_LOW_DELAY` fix, `frame` silently ran on one
thread and reached 10.38 fps. Both modes still lose frames on this source, so
`frame` is the throughput choice and `slice` stays the low-latency default.
