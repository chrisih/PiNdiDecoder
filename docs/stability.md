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
