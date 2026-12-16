# SDK → ISP → HDMI playback

Build with the same SDK paths as the Advanced HX receiver, adding
`-DPINDI_BUILD_SDK_ISP_EXPERIMENT=ON` and selecting target `pindi-sdk-isp`.
Run `pindi-sdk-isp "Exact NDI source name"` with access to the idle display.
The benchmark defaults to 30 seconds. Pass a duration in seconds (1–3600) as the second argument. It targets the Pi 3B and Pi 4B bcm2835-codec-isp
device at /dev/video12 and progressive 1920×1080 UYVY input.

The Advanced SDK allocator supplies ISP-mapped UYVY buffers. The ISP converts
to NV12, reducing vertical chroma resolution. KMS imports the exported NV12
buffers. Input frames remain owned until the ISP returns their input slots;
the previously scanned capture slot is requeued after the next HDMI commit.
The test logs confirmed presentations and cumulative SDK counters.
The age summary measures SDK handoff to completed presentation using timestamps copied by V4L2. Compare age_samples to shown to check timestamp coverage.

Advanced installs build this player for the Quality profile. The supervisor passes `--continuous` for normal playback and falls back to the standard player on failure.

`PINDI_ISP_DEPTH` (2 or 3) sets how many input frames are queued before
the first ISP result is shown. The Pi 4 Model B defaults to 2. Pi 3 and unknown boards default to 3. Depth 2 can show each picture up to one
frame interval earlier. A depth that the ISP cannot sustain ends in the
2-second dequeue timeout and the fallback to the standard player. The player
logs the active depth as `[isp] pipeline depth N`.

Continuous playback reports `isp_depth` and the SDK video queue length
(`queue_video`) once per interval. The queue reading is a snapshot. A zero
reading cannot rule out a short backlog between samples.

On a Pi 4B, a test with successive luma values 20, 40, 60, ... returned
the image with luma 40 and its own timestamp while releasing the input slot
with luma 20. Use the capture timestamp to measure local age. The input
slot index alone cannot identify the image on HDMI.
