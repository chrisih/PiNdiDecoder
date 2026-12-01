# Stability roadmap

Baseline: main f6a9bbd6, Actions build 42 successful (ARM64 build only).

## Phase 1 — in progress
Added an independent systemd unit and selection launcher on a development branch.
The launcher preserves the existing performance arguments and bandwidth setting.
It is intentionally not installed or enabled yet: the existing web controller still owns the player process and must be migrated before enabling the unit. Update handling and persistent stop/autostart semantics must be coordinated with that migration.

Next: add launcher tests and CI checks; migrate web controls and installer together, ensuring only one player owns DRM. Verify update behavior before merging. No hardware tests performed; production Pi untouched.

Phases 2–6 remain open: frame watchdog/reconnect, dashboard, persistent rollback, 24/7 hardening and endurance plan, native 1080p30/adaptive profiles.

2026-12-01: ARM64 PR build 43 passed at 15b51475. Added four launcher unit tests covering profile flags, invalid selections, argument/environment forwarding and malformed JSON; added separate Python/shell CI workflow. New CI result pending. Installer and web controller migration remain next; do not enable the standalone service alongside the old controller.
