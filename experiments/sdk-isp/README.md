# SDK → ISP → HDMI playback

Build with the same SDK paths as the Advanced HX receiver, adding
`-DPINDI_BUILD_SDK_ISP_EXPERIMENT=ON` and selecting target `pindi-sdk-isp`.
Run `pindi-sdk-isp "Exact NDI source name"` with access to the idle display.
The benchmark defaults to 30 seconds. Pass a duration in seconds (1–3600) as the second argument. It targets the Pi 3B bcm2835-codec-isp
device at /dev/video12 and progressive 1920×1080 UYVY input.

The Advanced SDK allocator supplies ISP-mapped UYVY buffers. The ISP converts
to NV12, reducing vertical chroma resolution. KMS imports the exported NV12
buffers. Input frames remain owned until the ISP returns their input slots;
the previously scanned capture slot is requeued after the next HDMI commit.
The test logs confirmed presentations and cumulative SDK counters.
The age summary measures SDK handoff to completed presentation using timestamps copied by V4L2. Compare age_samples to shown to check timestamp coverage.

Advanced installs build this player for the Quality profile. The supervisor passes `--continuous` for normal playback and falls back to the standard player on failure.

`PINDI_ISP_DEPTH` (1–3, default 3) sets how many input frames are queued before
the first ISP result is shown. Lower values can show each picture up to one
frame interval earlier per step. A depth that the ISP cannot sustain ends in the
2-second dequeue timeout and the fallback to the standard player. The player
logs the active depth as `[isp] pipeline depth N`.
