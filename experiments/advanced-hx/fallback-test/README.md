# Experimental HX High recovery

The standalone runner starts the Advanced H.264 receiver and DMA-BUF output. It detects a one-second H.264 packet stall while the SDK still reports a connection, and separately logs a DMA-BUF output stall if packets are still arriving. It probes the same source in HX Low without opening HDMI. After the probe confirms video, it starts a fresh Advanced receiver and waits for a compatible keyframe while the old DMA-BUF pipeline still owns HDMI. It then releases the old pipeline and confirms an HDMI frame from the replacement. If replacement fails, HX Low takes over the display. A failed headless probe ends the experiment and the runner restores the regular service state.

The runner requires an already provisioned PiNdiDecoder installation, active 1080p HDMI output, a 1920 × 1080 H.264 NDI source, and the matching authorized SDK headers. On the Pi, from this directory:

```sh
python3 build.py
ln -s /opt/pindi-advanced/libndi_advanced.so.6 libndi_advanced.so.6
g++ -std=c++17 -O3 -mcpu=cortex-a53 -pthread -isystem "$SDK_INCLUDE" \
    receive-test.cpp ./libndi_advanced.so.6 -Wl,-rpath,'$ORIGIN' -o receiver
sudo env PINDI_TEST_SOURCE='Exact NDI source name' bash run.sh --inject
```

Set `SDK_INCLUDE` to the SDK's header directory. Omit `PINDI_TEST_SOURCE` to use the current player selection. The runner pauses the active player service for the experiment and restarts it when the run ends. Results are written to `playback.log`.

With `--inject`, only the first test receiver suppresses accepted video packets after eight seconds. Without it, the runner waits for a real outage, for up to 1,900 seconds. After a successful handoff it observes the replacement for 12 seconds.

In the injected test on the Pi, the recovery triggered after 1.010 seconds of silence while the SDK reported one connection. The headless HX Low probe confirmed 26 received frames 1.093 seconds after the trigger. The replacement DMA-BUF pipeline displayed its first frame 2.679 seconds after the trigger, with no intermediate HX Low output. Recovery from the observed 30-minute outage remains unverified.
