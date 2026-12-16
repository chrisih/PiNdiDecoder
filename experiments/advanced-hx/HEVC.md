# Pi 4 HEVC hardware experiment

Enable PINDI_BUILD_ADVANCED_HX_TEST and PINDI_BUILD_HEVC_EXPERIMENT with
the usual CMake SDK settings. The FFmpeg development libraries need
Raspberry Pi stateless V4L2 Request support. Run with the display free.

    export LD_LIBRARY_PATH=/opt/pindi-advanced
    timeout -s INT 35 build/pindi-advanced-hx-receive --hevc-pipe "$source" 2>hevc-rx.log |
      build/pindi-hevc-test 30000 1001 2>hevc-display.log
    PINDI_RT_PRIORITY=0 timeout -s INT 35 build/pindi-advanced-hx-receive --drm "$source" 2>h264.log

Set the sender to HEVC Medium for the first command and H.264 Medium for
the second. Both experiments expect progressive 1920 × 1080. Pass the
source frame rate from the receiver log to the HEVC player.

The HEVC pipe sends two native signed 64-bit values (access unit size and
monotonic SDK receipt time in microseconds), then the access unit bytes.
The HEVC player imports DRM PRIME surfaces with their modifiers and retains
the previous frame until the replacement's DRM out-fence signals.

The HEVC log reports frame number, interval and SDK-to-fence age in
microseconds. The H.264 DMABUF log uses nanoseconds for the interval
and microseconds for age. Both omit sender, network and panel delay.

HEVC decodes and presents on one thread. H.264 has a separate presentation
thread. The comparison measures these two pipelines. The managed service
and the existing H.264 path do not opt into this experiment.
