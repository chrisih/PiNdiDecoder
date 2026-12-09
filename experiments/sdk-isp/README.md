# SDK → ISP → HDMI experiment

Build with the same SDK paths as the Advanced HX receiver, adding
`-DPINDI_BUILD_SDK_ISP_EXPERIMENT=ON` and selecting target `pindi-sdk-isp`.
Run `pindi-sdk-isp "Exact NDI source name"` with access to the idle display.
The benchmark exits after 30 seconds. It targets the Pi 3B bcm2835-codec-isp
device at /dev/video12 and progressive 1920×1080 UYVY input.

The Advanced SDK allocator supplies ISP-mapped UYVY buffers. The ISP converts
to NV12, reducing vertical chroma resolution. KMS imports the exported NV12
buffers. Input frames remain owned until the ISP returns their input slots;
the previously scanned capture slot is requeued after the next HDMI commit.
The test logs confirmed presentations and cumulative SDK counters.
