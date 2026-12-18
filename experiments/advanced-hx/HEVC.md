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

Both players output DMABUF timing lines with presentation interval in
nanoseconds and SDK-to-fence age in microseconds. The timings omit sender,
network and panel delay.

The installer builds the HEVC player on Pi 4B when the local FFmpeg
development libraries are available. Quality automatically picks it for
an HEVC source if the player is installed and the rpi-hevc-dec device is
accessible. Decode or DRM failures fall back to standard Quality playback.
Set PINDI_HEVC=0 in the player service to disable this route. H.264 and
Full NDI keep their existing routes. A player update through the web UI
does not rebuild locally provisioned Advanced binaries.

HEVC uses a separate presentation thread and retains at most one waiting
decoded frame. The decoder briefly waits for a fresh frame to leave that
slot. When it ages beyond the wait budget, the newer frame can replace it. The
decoder still handles its own reference frames. Already submitted and scanned
frames remain referenced until the display no longer needs them.

DMABUF lines include decode time (packet submission to decoded frame) and
the cumulative count of replaced decoded frames. Set PINDI_HEVC_TIMING=1 to
also log HEVC_TIMING records with frame number, SDK receipt to decoder output,
decoder output to import start, and framebuffer import duration in
microseconds. The regular presentation duration includes atomic commit and
out-fence waiting. In service logs, sdk_queue_video samples the SDK queue
separately from queue_video, the receiver's own compressed packet queue.

PINDI_HX_PACE=1 optionally spaces early atomic presentations when HDMI
runs at twice the source frame rate. The same age budget applies to both
hardware paths.

After 750 ms of silence in an established HEVC connection, the receiver
requests a keyframe once for that gap. The existing delayed retry applies
afterward. The SDK receiver and the player retain their original lifetime.
