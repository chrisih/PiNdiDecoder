"""Filesystem-backed failure injection, with systemctl and native player mocked."""
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import shutil
import tarfile
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "admin", Path(__file__).resolve().parents[1] / "systemd/pindi_admin.py")
admin = importlib.util.module_from_spec(spec)
spec.loader.exec_module(admin)


class TransactionTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        root = Path(self.temp.name)
        self.files = {name: (root / "installed" / name, mode, limit)
                      for name, (_, mode, limit) in admin.FILES.items()}
        for name, (path, _, _) in self.files.items():
            admin.atomic_write(path, ("old:" + name).encode(), 0o640)
        self.patchers = [patch.object(admin, "ROOT", root / "state"),
                         patch.object(admin, "FILES", self.files),
                         patch.object(admin, "OPTIONAL", {}),
                         patch.object(admin, "ADVANCED", {}),
                         patch.object(admin, "ctl", side_effect=self.ctl),
                         patch.object(admin, "snapshot", side_effect=self.snapshot),
                         patch.object(admin, "wait_player"),
                         patch.object(admin, "wait_web")]
        for p in self.patchers:
            p.start()
            self.addCleanup(p.stop)
        admin.atomic_write(admin.ROOT / "installed-sha256", b"old-checksum", 0o600)
        self.bundle = {name: ("new:" + name).encode() for name in self.files}
        self.units = {admin.PLAYER: {"running": True, "enabled": True},
                      admin.WEB: {"running": True, "enabled": False},
                      admin.RECOVERY: {"running": True, "enabled": True}}
        self.calls = []
        self.failure = None

    def snapshot(self, unit, missing=False):
        if unit not in self.units:
            if missing:
                return None
            # Installed but not previously known: disabled and inactive.
            self.units[unit] = {"running": False, "enabled": False}
        return self.units[unit].copy()

    def ctl(self, *args):
        self.calls.append(args)
        if args == self.failure:
            self.failure = None
            raise subprocess.CalledProcessError(1, args)
        if args[0] == "daemon-reload":
            return ""
        unit = args[-1]
        if unit not in self.units:
            self.units[unit] = {"running": False, "enabled": False}
        if args[0] in ("start", "restart", "stop"):
            self.units[unit]["running"] = args[0] != "stop"
        if args[0] in ("enable", "disable"):
            self.units[unit]["enabled"] = args[0] == "enable"
            if "--now" in args:
                self.units[unit]["running"] = args[0] == "enable"
        return ""

    def assert_old(self):
        for name, (path, _, _) in self.files.items():
            self.assertEqual(path.read_bytes(), ("old:" + name).encode())
            self.assertEqual(path.stat().st_mode & 0o777, 0o640)
        self.assertEqual((admin.ROOT / "installed-sha256").read_bytes(), b"old-checksum")
        self.assertFalse((admin.ROOT / "transaction.json").exists())

    def test_update_preserves_all_player_states(self):
        for running in (False, True):
            for enabled in (False, True):
                with self.subTest(running=running, enabled=enabled):
                    self.units[admin.PLAYER] = {"running": running, "enabled": enabled}
                    self.assertEqual(admin.apply_bundle(self.bundle, "new"), running)
                    self.assertEqual(self.units[admin.PLAYER], {"running": running, "enabled": enabled})
                    self.assertEqual(self.units[admin.WEB], {"running": True, "enabled": False})
                    self.assertFalse((admin.ROOT / "transaction.json").exists())
                    for name, (path, mode, _) in self.files.items():
                        self.assertEqual(path.read_bytes(), self.bundle[name])
                        self.assertEqual(path.stat().st_mode & 0o777, mode)

    def test_failure_after_each_component_restores_bundle(self):
        real = admin.atomic_write
        for name, (target, _, _) in self.files.items():
            with self.subTest(name=name):
                def fail(path, data, mode):
                    real(path, data, mode)
                    if path == target and data == self.bundle[name]:
                        raise OSError("injected replacement failure")
                with patch.object(admin, "atomic_write", side_effect=fail):
                    with self.assertRaises(OSError):
                        admin.apply_bundle(self.bundle, "new")
                self.assert_old()

    def test_service_failure_paths(self):
        for args in [("stop", admin.WEB), ("stop", admin.PLAYER), ("daemon-reload",),
                     ("start", admin.PLAYER), ("start", admin.WEB)]:
            with self.subTest(args=args):
                self.failure = args
                with self.assertRaises(subprocess.CalledProcessError):
                    admin.apply_bundle(self.bundle, "new")
                self.assert_old()
                self.assertEqual(self.units[admin.PLAYER], {"running": True, "enabled": True})
                self.assertEqual(self.units[admin.WEB], {"running": True, "enabled": False})

    def test_rollback_stop_failure_still_restores_files(self):
        real = admin.atomic_write
        def fail(path, data, mode):
            if path == self.files["webui.py"][0] and data == self.bundle["webui.py"]:
                self.failure = ("stop", admin.PLAYER)
                raise OSError("replacement failed")
            real(path, data, mode)
        with patch.object(admin, "atomic_write", side_effect=fail):
            with self.assertRaisesRegex(RuntimeError, "Rollback incomplete"):
                admin.apply_bundle(self.bundle, "new")
        for name, (path, _, _) in self.files.items():
            self.assertEqual(path.read_bytes(), ("old:" + name).encode())
        self.assertTrue((admin.ROOT / "transaction.json").exists())
        admin.recover_boot()
        self.assert_old()

    def test_service_timeout_rolls_back(self):
        original = self.ctl
        def timeout(*args):
            if args == ("start", admin.PLAYER):
                raise subprocess.TimeoutExpired(args, 30)
            return original(*args)
        admin.ctl.side_effect = timeout
        with self.assertRaises(subprocess.TimeoutExpired):
            admin.apply_bundle(self.bundle, "new")
        self.assert_old()

    def test_legacy_migration_keeps_player_off(self):
        del self.units[admin.PLAYER]
        self.files["systemd/pindi_admin.py"][0].unlink()
        self.files["systemd/pindi-player.service"][0].unlink()
        self.assertFalse(admin.apply_bundle(self.bundle, "new", installer=True))
        self.assertEqual(self.units[admin.PLAYER], {"running": False, "enabled": False})
        self.assertEqual(self.units[admin.WEB], {"running": True, "enabled": False})

    def test_web_health_failure_rolls_back(self):
        admin.wait_web.side_effect = [RuntimeError("new web unavailable"), None]
        with self.assertRaisesRegex(RuntimeError, "new web"):
            admin.apply_bundle(self.bundle, "new")
        self.assert_old()

    def test_player_health_failure_rolls_back(self):
        admin.wait_player.side_effect = [RuntimeError("new player unavailable"), None]
        with self.assertRaisesRegex(RuntimeError, "new player"):
            admin.apply_bundle(self.bundle, "new")
        self.assert_old()

    def test_interruption_restored_at_boot(self):
        real = admin.atomic_write
        target = self.files["webui.py"][0]
        def power_loss(path, data, mode):
            real(path, data, mode)
            if path == target:
                raise KeyboardInterrupt()
        with patch.object(admin, "atomic_write", side_effect=power_loss):
            with self.assertRaises(KeyboardInterrupt):
                admin.apply_bundle(self.bundle, "new")
        self.assertTrue((admin.ROOT / "transaction.json").exists())
        self.calls.clear()
        admin.recover_boot()
        self.assert_old()
        self.assertEqual(self.calls, [("daemon-reload",)])

    def test_boot_recovery_accepts_journal_without_hevc_entry(self):
        target = self.files["webui.py"][0]
        real = admin.atomic_write
        hevc = admin.ROOT / "pindi-hevc-test"
        hevc.write_bytes(b"existing HEVC player")

        def interrupt(path, data, mode):
            real(path, data, mode)
            if path == target:
                raise KeyboardInterrupt()

        with patch.object(admin, "ADVANCED", {"pindi-hevc-test": (hevc, 0o755, 100)}):
            with patch.object(admin, "atomic_write", side_effect=interrupt):
                with self.assertRaises(KeyboardInterrupt):
                    admin.apply_bundle(self.bundle, "new")
            journal = json.loads((admin.ROOT / "transaction.json").read_text())
            self.assertNotIn("pindi-hevc-test", journal["files"])
            admin.recover_boot()
        self.assertEqual(hevc.read_bytes(), b"existing HEVC player")
        self.assert_old()

    def test_failed_rollback_retains_journal_and_blocks_next_update(self):
        real = admin.atomic_write
        target = self.files["webui.py"][0]
        def fail(path, data, mode):
            if path == target:
                raise OSError("disk unavailable")
            real(path, data, mode)
        with patch.object(admin, "atomic_write", side_effect=fail):
            with self.assertRaisesRegex(RuntimeError, "Rollback incomplete"):
                admin.apply_bundle(self.bundle, "new")
        self.assertTrue((admin.ROOT / "transaction.json").exists())
        with self.assertRaisesRegex(RuntimeError, "Unfinished"):
            admin.apply_bundle(self.bundle, "new")
        admin.recover_boot()
        self.assert_old()

    def test_checksum_failure_rolls_back(self):
        real = admin.atomic_write
        def fail(path, data, mode):
            if path.name == "installed-sha256" and data == b"new":
                raise OSError("checksum write")
            real(path, data, mode)
        with patch.object(admin, "atomic_write", side_effect=fail):
            with self.assertRaises(OSError):
                admin.apply_bundle(self.bundle, "new")
        self.assert_old()

    def test_first_install_stays_stopped(self):
        del self.units[admin.PLAYER]
        del self.units[admin.WEB]
        for path, _, _ in self.files.values():
            path.unlink()
        self.assertFalse(admin.apply_bundle(self.bundle, "new", installer=True))
        self.assertEqual(self.units[admin.PLAYER], {"running": False, "enabled": False})
        self.assertEqual(self.units[admin.WEB], {"running": False, "enabled": False})

    def test_first_install_failure_removes_new_files(self):
        del self.units[admin.PLAYER]
        del self.units[admin.WEB]
        for path, _, _ in self.files.values():
            path.unlink()
        self.failure = ("daemon-reload",)
        with self.assertRaises(subprocess.CalledProcessError):
            admin.apply_bundle(self.bundle, "new", installer=True)
        self.assertTrue(all(not path.exists() for path, _, _ in self.files.values()))

    def test_selection_validation_and_restart_rollback(self):
        path = admin.ROOT / "selection.json"
        old = b'{"source":"old","profile":"performance"}'
        admin.atomic_write(path, old, 0o600)
        for failure in [("restart", admin.PLAYER), ("enable", admin.PLAYER)]:
            self.failure = failure
            with self.assertRaises(subprocess.CalledProcessError):
                admin.change_selection({"source": "new", "profile": "performance"})
            self.assertEqual(path.read_bytes(), old)
            self.assertEqual(self.units[admin.PLAYER], {"running": True, "enabled": True})
        with self.assertRaises(ValueError):
            admin.change_selection({"source": "  ", "profile": "performance"})
        self.assertEqual(path.read_bytes(), old)

    def test_failed_stop_restores_previous_state(self):
        self.failure = ("disable", "--now", admin.PLAYER)
        with self.assertRaises(subprocess.CalledProcessError):
            admin.change_selection()
        self.assertEqual(self.units[admin.PLAYER], {"running": True, "enabled": True})

    def test_stop_persistent_and_start(self):
        admin.change_selection()
        self.assertEqual(self.units[admin.PLAYER], {"running": False, "enabled": False})
        admin.change_selection({"source": "NDI", "profile": "performance"})
        self.assertEqual(self.units[admin.PLAYER], {"running": True, "enabled": True})
        self.assertEqual(json.loads((admin.ROOT / "selection.json").read_text())["source"], "NDI")

    def test_start_keeps_autostart_off_when_requested(self):
        admin.change_selection({"source": "camera", "profile": "quality"}, autostart=False)
        self.assertEqual(self.units[admin.PLAYER], {"running": True, "enabled": False})

    def test_staged_runtime_is_rolled_back_with_bundle(self):
        path = admin.ROOT / "decoder"
        path.write_bytes(b"old")
        with patch.object(admin, "ADVANCED", {"decoder": (path, 0o755, 100)}):
            with patch.object(admin, "wait_web", side_effect=[RuntimeError("test"), None]):
                with self.assertRaises(RuntimeError):
                    admin.apply_bundle(self.bundle, "new", staged={"decoder": b"new"})
        self.assertEqual(path.read_bytes(), b"old")
        self.assert_old()

    def test_lock_excludes_other_operation(self):
        with admin.locked():
            with self.assertRaisesRegex(RuntimeError, "in progress"):
                admin.change_selection()


class ValidationTests(unittest.TestCase):
    def make_archive(self, extra=None, omit=None):
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode="w:gz") as tar:
            for name in admin.FILES:
                if name == omit:
                    continue
                payload = (b"\x7fELF\x02\x01" + b"\x00" * 12 + b"\xb7\x00" if name == "pindi"
                           else b"[Service]\nExecStart=/bin/true\n" if name.endswith(".service")
                           else b"pass\n")
                info = tarfile.TarInfo(name)
                info.size = len(payload)
                tar.addfile(info, io.BytesIO(payload))
            if extra:
                tar.addfile(extra, io.BytesIO(b"x" * extra.size))
        return data.getvalue()

    def test_valid_bundle(self):
        self.assertEqual(admin.read_bundle(self.make_archive()).keys(), admin.FILES.keys())

    def test_reject_incomplete_duplicate_symlink_and_traversal(self):
        with self.assertRaises(ValueError):
            admin.read_bundle(self.make_archive(omit="systemd/pindi_admin.py"))
        for name, kind in [("./pindi", tarfile.REGTYPE), ("pindi", tarfile.SYMTYPE),
                           ("../../tmp/unsafe", tarfile.REGTYPE)]:
            with self.subTest(name=name, kind=kind):
                extra = tarfile.TarInfo(name)
                extra.type = kind
                with self.assertRaises(ValueError):
                    admin.read_bundle(self.make_archive(extra=extra))

    @unittest.skipUnless(shutil.which("systemd-analyze"), "systemd-analyze unavailable")
    def test_unit_syntax(self):
        directory = Path(__file__).resolve().parents[1] / "systemd"
        with tempfile.TemporaryDirectory() as tmp:
            recovery = Path(tmp) / admin.RECOVERY
            recovery.write_bytes(admin.RECOVERY_UNIT)
            subprocess.run(["systemd-analyze", "verify", str(directory / admin.PLAYER),
                            str(directory / admin.WEB), str(recovery)],
                           check=True, capture_output=True, text=True, timeout=30)

    def test_status_query_error_is_not_inactive(self):
        with patch.object(admin.subprocess, "run", return_value=subprocess.CompletedProcess(
                ["systemctl"], 1, "", "bus unavailable")):
            with self.assertRaises(subprocess.CalledProcessError):
                admin.snapshot(admin.PLAYER)


if __name__ == "__main__":
    unittest.main()
