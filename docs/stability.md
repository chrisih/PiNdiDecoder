# Stability roadmap

Baseline: main f6a9bbd6, Actions build 42 successful (ARM64 build only).

## Phase 1 — in progress
Added an independent systemd unit and selection launcher on a development branch.
The launcher preserves the existing performance arguments and bandwidth setting.
It is intentionally not installed or enabled yet: the existing web controller still owns the player process and must be migrated before enabling the unit. Update handling and persistent stop/autostart semantics must be coordinated with that migration.

Next: add launcher tests and CI checks; migrate web controls and installer together, ensuring only one player owns DRM. Verify update behavior before merging. No hardware tests performed; production Pi untouched.

Phases 2–6 remain open: frame watchdog/reconnect, dashboard, persistent rollback, 24/7 hardening and endurance plan, native 1080p30/adaptive profiles.

2026-12-01: ARM64 PR build 43 passed at 15b51475. Added four launcher unit tests covering profile flags, invalid selections, argument/environment forwarding and malformed JSON; added separate Python/shell CI workflow. New CI result pending. Installer and web controller migration remain next; do not enable the standalone service alongside the old controller.

2026-12-01: ARM64 build 46 and Player service tests run 3 passed at 6105b199. Installer now requires a matched artifact containing the web UI, launcher and unit; CI packages the service files. Existing active services are stopped before replacement and restarted afterward. Legacy selections require explicit Start to enable autostart, avoiding unexpected playback. Installer failure recovery and web update migration still need work; do not merge or deploy yet. New CI pending; no hardware tests.

## 2026-12-01 — update lifecycle
ARM64 build 47 and Player service tests 4 passed for 03ed66bf. Removed legacy resume marker handling: restarting the web UI must not restart or re-enable playback. New CI pending. Remaining: transactional service state restoration, version-matched service/launcher updates, installer failure handling and hardware validation. No deployment.

2026-12-02: Both CI workflows passed at e716fef9. Commit e987f313 preserves enablement when stopping playback for updates and attempts to restore prior active/enabled state after failed selection changes or update rollback. New CI pending. Remaining: package-wide update transaction including unit and launcher, robust recovery if systemctl itself fails, and targeted failure-path tests. No deployment or hardware validation.

2026-12-02: ARM64 build 50 and Player service tests 7 passed at dee9abd8. Commit 894b59a3 requires all four matched bundle components before stopping playback, rejects duplicate/nonregular archive members, compiles both Python files, replaces files using same-directory temporary files and reloads systemd on update and rollback. Old incomplete releases are intentionally rejected. New CI pending; targeted transaction tests, recovery when systemctl fails, persistent rollback across power loss, and installer recovery remain open. No Pi deployment or hardware tests.

## 2026-12-18 — Phase 1 P0 hardening

- Installer and web updater share `systemd/pindi_admin.py`. Bundles now require six matched files: the native binary, web controller, launcher, administration module and both service units. Older bundles must be migrated through the installer using a complete artifact. Package verification includes ARM64 ELF header, Python compilation, runtime dependencies and systemd unit verification.
- Strict systemd state queries distinguish failed status retrieval from an inactive service. Start verifies that the native executable (not the Python launcher) owns the same MainPID for two seconds before enabling autostart. Invalid launcher configuration exits 78, excluded from automatic restart. This is process readiness, not proof of NDI frames or HDMI output. The three profile argument lists and bandwidth settings are unchanged.
- Start/stop and bundle changes are serialized by a file lock. The transaction records prior file contents/modes (including absence), checksum and service states in `/var/lib/pindi/transaction.json` before stopping services. Writes and directory entries are synchronized. An independent recovery service is installed/enabled before bundle replacement and ordered before both player and web units; a failed recovery blocks their boot-time start. Incomplete rollback leaves the journal for recovery; do not delete it to bypass the guard.
- Web updates run as a separate transient `pindi-update.service`, including stop/restart and HTTP response check of the web controller in the transaction. The web request only acknowledges scheduling; inspect `journalctl -u pindi-update.service` for the outcome. If recovery is required, inspect `journalctl -u pindi-recovery.service` and correct the reported problem before retrying boot recovery. The recovery copy is deliberately stable and not replaced in a bundle transaction: future changes must remain compatible with journal format 1 or explicitly migrate the recovery bootstrap.
- Installer rollback covers the PiNdiDecoder package files and both service states. Package-manager/NDI SDK setup, the optional radio configuration, and the recovery bootstrap itself are outside the bundle rollback. Legacy migration intentionally does not auto-enable/start playback. The old controller's child-player state is not captured separately; rollback restores its service/files, not a guaranteed legacy playing stream. During boot recovery the previous enablement governs autostart rather than reviving a previously active but disabled service.
- Local verification (Python 3.12): 25 unittest tests passed (including simulated interruption, component-by-component failures, stop/start/reload errors, timeout, rollback failure, checksum failure, first install/legacy migration, service state matrix, archive validation and static systemd unit verification); Python compilation, shell syntax and whitespace checks passed. No live systemd PID 1, ARM64 build/NDI SDK or Pi hardware in the local environment. Real boot ordering, power-loss durability, DRM exclusivity, HDMI/NDI output and performance still need integration tests. CI for the new commit must pass; keep PR in draft. No deployment.
