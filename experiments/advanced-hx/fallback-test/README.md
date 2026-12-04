# Experimental HX High recovery

The standalone test runner starts the Advanced H.264 receiver and DMA-BUF output. After playback starts, one second without accepted H.264 packets while the SDK still reports a connection triggers HX Low. The runner waits for an HDMI frame in HX Low, then starts a fresh Advanced receiver and waits for a compatible keyframe while HX Low is still displaying. It releases HX Low before starting DMA-BUF output with that receiver. If the receiver or DMA-BUF handoff fails, the runner uses HX Low. Each run attempts the handoff once.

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

On the Pi, the injected test triggered after 1.006 seconds of silence while the SDK reported one connection. HX Low displayed a frame 1.264 seconds after the trigger, and the replacement DMA-BUF pipeline displayed a frame 2.595 seconds after the trigger. Recovery from the observed 30-minute outage has not been verified by this experiment.
