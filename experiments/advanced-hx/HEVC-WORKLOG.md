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


## Verified package checkpoint

* Baseline player and local HEVC decoder compiled on Pi 4. All 32 Python tests passed.
* Candidate source 0b45b4c passed the real installer check with the authorized local Advanced SDK and installed Raspberry Pi FFmpeg libraries. The test reused the unchanged audio and display tools from checksum-verified Main build 101-1.
* Persistent Pi directory: /home/pi/.local/state/pindi-hevc-release/f1f2dd5. Re-run build-checkpoint.sh and package-checkpoint.sh from there. The matched test artifact is release-candidate.tar.gz, SHA-256 3589e4dc9b89f04be81b076490b6d3aef712cf032fca672f13fbc75f53e5fab4.
* The next test is quality-checkpoint.sh in the same directory. Check quality-checkpoint.log and quality-raw.log before repeating it.
* Installer check mode does not start the player. A populated boot test and an actual sender interruption remain pending.

## Boot test in progress

The 35-second Quality smoke test selected HEVC hardware and atomic DRM.
The isolated pindi-hevc-rc services in /var/tmp/pindi-hevc-rc reached 29.97 fps.
The boot checkpoint now has an intentionally damaged HEVC executable and
the transaction journal. After reboot, compare old-boot-id with the live
boot ID, confirm recovery removed the journal and compare the restored
decoder with staged/pindi-hevc-test. Read the boot journal for recovery
ordering and output=hevc_dmabuf. Test logs and boot-checkpoint.sh are in
the persistent Pi directory above. Stop and disable the four test units
before clearing the test setup.

## Boot test passed

After the real reboot, recovery finished at boot +14.95 s, before the
player started at +26.84 s. Recovery removed the transaction journal and
restored the decoder byte-for-byte (SHA-256 begins 7c49b67a). The saved
KGRLAPTOP selection resumed with HEVC stateless decode on /dev/video19 and
29.97 HDMI fps. The web, recovery and player units all reported active.
The original installed services and files were outside this test.

Boot and build logs are copied to Messungen/Pi4-HEVC-Release-Kandidat.
The remaining manual test is a genuine sender stop/restart. Baseline
service state before that test was MainPID 1166, NRestarts 0. Read the
pindi-hevc-rc-player boot journal and outage-before.txt.

The sender-stop capture is armed in the isolated service boot journal.
Run collect-outage.sh in the persistent Pi directory to compare the
before/after process IDs and display counters. A three-minute systemd
timer runs finish-outage.sh, preserves the journal and summary in the same
persistent directory, then removes the isolated player, web and recovery
units. The timer and manual test do not change the production installation.
If no sender outage is recorded before cleanup, rerun the isolated setup
in a fresh namespace or remove the old test directory after saving its logs.

## Live outage observation

The KGRLAPTOP HDMI path resumed after a 2.903 s output gap and a 3.052 s
SDK delivery gap. The next interval at the nominal rate reported 29.97
HDMI fps. MainPID remained 1166, NRestarts remained 0, and the SDK drop
counter rose from 6 to 96 across the gap. This observation alone does not
identify what stopped the source. The raw journal and state snapshots
are under Messungen/Pi4-HEVC-Release-Kandidat.

A repeatable sender stop/restart fixture is staged in the persistent Pi
directory under synthetic-outage. Run run.py from the parent directory
after freeing HDMI. It starts a local SDK HEVC publisher, stops its
process for three seconds, restarts it with the same source name and
records the two receiver process IDs and the DRM fence gap.

## Controlled sender restart passed

The local SDK HEVC publisher stopped for 3.001 s and returned under the
same source name. Peak SDK delivery interval was 4.061 s. The atomic
HDMI fence interval was 4.054 s, with 12.1 ms age on the first new frame
and 270 further presentations. Both receiver and decoder kept their
PIDs, with zero SDK drops and queue flushes. The approximately one second
beyond the deliberate downtime occurred before decoder delivery.

Synthetic fixture code and receiver/DRM logs are copied to
Messungen/Pi4-HEVC-Release-Kandidat/synthetic-outage. The live test units
were stopped and removed. The installed player was outside the test.
