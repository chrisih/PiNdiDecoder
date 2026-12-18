# Pi 4 HEVC work log

## Re-entry point

* Main base: dd6a8d3 (transactional installer, recovery before systemd starts playback).
* Experimental presentation: feature/pi4-hevc-hardware at 8147e8d before this log.
* Release candidate: branch feature/pi4-hevc-release. Use the synchronous hardware decoder/display path from 6637155 as the baseline.
* Keep the asynchronous presenter on the experimental branch until repeatable comparisons support promotion.
* Pi target: pi@ndiplayer.local. Record the boot ID, HDMI connector, installed version and discovered sender at the start of each hardware run. Do not rely on /tmp surviving reboot.
* Source for comparison: KGRLAPTOP, HEVC Medium, 1920 × 1080 at 30000/1001. Full live-source outage requires a sender-side stop/start, rather than pausing the receiver.
* Existing raw logs are in the workspace under Messungen/Pi4-HEVC-Praesentation-8147e8d and Messungen/Pi4-HEVC-Fence.

## Verified baseline

HEVC stateless decode on rpi-hevc-dec, tiled NV12 imported using DRM PRIME,
and timestamps carried to the confirmed atomic out-fence. The managed test
selected hevc_dmabuf at 29.97 fps without SDK drops. The controlled replay
comparison found a mixed result for the separate thread (13.3 vs 21.9 ms
p95, 83.4 vs 66.7 ms maximum display interval). Pausing the real receiver for
two seconds produced about five seconds of display silence. An early
keyframe request did not shorten it and was removed.

## Remaining release checks

1. Build the installer bundle from the release-candidate commit and use an
   authorized SDK already on the Pi. Confirm both provision and rollback of
   the optional HEVC executable in the transaction, including compatibility
   with the recovery helper initially deployed by Main.
2. Run the Quality service with HEVC Medium, check hardware, HDMI, metrics
   and fallback. Test a real Pi reboot with saved source and active HDMI
   using isolated test units. Log the result separately from prior service
   recovery tests.
3. Stop and restart the sender. Capture the SDK gap, first decodable
   keyframe, first HDMI fence and whether either service process restarted.
4. Save logs outside /tmp before reboot. Append completed steps, actual
   command or script paths, and blockers here. Commit and push at each
   working milestone before starting the next hardware test.

## Release-candidate split

The release branch uses the synchronous implementation of hevc.cpp from
6637155. It retains HEVC codec detection, measured DRM fencing, SDK queue
metrics and the transactional installer from the integrated branch. The
first on-Pi checkpoint is the managed Quality smoke test. Logs are written
to a persistent directory under pi's home and then copied to the workspace.

Main and the installed player are outside the release-candidate tests.
