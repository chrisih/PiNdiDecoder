"""Shared service control and durable bundle transactions (journal format 1)."""
import base64
import contextlib
import fcntl
import hashlib
import io
import http.client
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tarfile
import tempfile
import time

ROOT = Path("/var/lib/pindi")
PLAYER = "pindi-player.service"
WEB = "pindi-webui.service"
RECOVERY = "pindi-recovery.service"
FILES = {
    "pindi": (Path("/usr/local/bin/pindi"), 0o755, 32 * 1024**2),
    "webui.py": (Path("/usr/local/bin/pindi-webui"), 0o755, 1024**2),
    "systemd/player-launch.py": (Path("/usr/local/lib/pindi/player-launch.py"), 0o644, 1024**2),
    "systemd/pindi_admin.py": (Path("/usr/local/lib/pindi/pindi_admin.py"), 0o644, 1024**2),
    "systemd/pindi-player.service": (Path("/etc/systemd/system/pindi-player.service"), 0o644, 64 * 1024),
    "systemd/pindi-webui.service": (Path("/etc/systemd/system/pindi-webui.service"), 0o644, 64 * 1024),
}
RECOVERY_UNIT = b"""[Unit]
Description=Restore interrupted PiNdiDecoder bundle transaction
After=local-fs.target
Before=pindi-player.service pindi-webui.service
[Service]
Type=oneshot
ExecStart=/usr/bin/python3 /usr/local/lib/pindi/pindi-recovery.py recover
RemainAfterExit=yes
UMask=0077
[Install]
WantedBy=multi-user.target
"""
PROFILES = {"performance": ["--performance"], "quality": ["--hwdec", "--play"], "software": ["--play"]}


def validate_selection(selection):
    if not isinstance(selection, dict):
        raise ValueError("Invalid selection")
    source, profile = selection.get("source"), selection.get("profile")
    if not isinstance(source, str) or not source.strip() or len(source) > 512 or "\x00" in source:
        raise ValueError("Invalid source")
    if not isinstance(profile, str) or profile not in PROFILES:
        raise ValueError("Invalid profile")
    return {"source": source, "profile": profile}


def ctl(*args):
    return subprocess.run(["systemctl", *args], check=True, timeout=30,
                          capture_output=True, text=True).stdout.strip()


def snapshot(unit, missing=False):
    result = subprocess.run(["systemctl", "show", "-p", "LoadState", "-p", "ActiveState",
                             "-p", "UnitFileState", unit], capture_output=True, text=True, timeout=30)
    props = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
    if props.get("LoadState") == "not-found" and missing and result.returncode in (0, 1, 4):
        return None
    result.check_returncode()
    if props.get("LoadState") != "loaded":
        raise RuntimeError(f"{unit}: unexpected LoadState {props}")
    active, enabled = props.get("ActiveState"), props.get("UnitFileState")
    if active not in ("active", "inactive", "failed") or enabled not in ("enabled", "disabled"):
        raise RuntimeError(f"{unit}: ambiguous state {props}")
    return {"running": active == "active", "enabled": enabled == "enabled"}


def sync_dir(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def atomic_write(path, data, mode):
    if not path.parent.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        sync_dir(path.parent.parent)
    fd, tmp = tempfile.mkstemp(dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as out:
            out.write(data)
            os.fchmod(out.fileno(), mode)
            out.flush()
            os.fsync(out.fileno())
        os.replace(tmp, path)
        sync_dir(path.parent)
    finally:
        Path(tmp).unlink(missing_ok=True)


def remove(path):
    if path.exists() or path.is_symlink():
        path.unlink()
        sync_dir(path.parent)


@contextlib.contextmanager
def locked():
    ROOT.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (ROOT / "transaction.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as exc:
            raise RuntimeError("Another PiNdiDecoder operation is in progress") from exc
        yield


def ensure_clean():
    if (ROOT / "transaction.json").exists():
        raise RuntimeError("Unfinished transaction; recover before continuing")


def file_snapshot(path):
    if not path.exists() and not path.is_symlink():
        return None
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"Not a regular file: {path}")
    return {"data": base64.b64encode(path.read_bytes()).decode("ascii"),
            "mode": stat.S_IMODE(path.stat().st_mode)}


def restore_file(path, old):
    if old is None:
        remove(path)
    else:
        atomic_write(path, base64.b64decode(old["data"], validate=True), old["mode"])


def wait_player():
    """Confirm the native executable, not just the Python launcher, stays alive."""
    deadline = time.monotonic() + 8
    stable_since = None
    stable_pid = None
    while time.monotonic() < deadline:
        props = dict(line.split("=", 1) for line in
                     ctl("show", "-p", "ActiveState", "-p", "MainPID", PLAYER).splitlines())
        pid = int(props.get("MainPID", "0"))
        try:
            native = pid > 0 and Path(f"/proc/{pid}/exe").resolve(strict=True) == FILES["pindi"][0].resolve()
        except OSError:
            native = False
        if props.get("ActiveState") == "active" and native:
            if pid != stable_pid:
                stable_pid, stable_since = pid, time.monotonic()
            elif time.monotonic() - stable_since >= 2:
                return
        else:
            stable_pid, stable_since = None, None
        time.sleep(0.2)
    raise RuntimeError("Native player did not stay running")


def wait_web():
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        conn = http.client.HTTPConnection("127.0.0.1", 8080, timeout=1)
        try:
            if snapshot(WEB)["running"]:
                conn.request("GET", "/")
                if conn.getresponse().status == 401:
                    return
        except (OSError, http.client.HTTPException):
            pass
        finally:
            conn.close()
        time.sleep(0.2)
    raise RuntimeError("Web controller did not respond")


def attempt(errors, fn, *args):
    try:
        fn(*args)
    except Exception as exc:
        errors.append(f"{getattr(fn, '__name__', fn)} {args[:1]}: {exc}")


def restore_service(unit, old, errors, boot=False):
    if old is None:
        return
    if not boot:
        attempt(errors, ctl, "enable" if old["enabled"] else "disable", unit)
        attempt(errors, ctl, "restart" if old["running"] else "stop", unit)
        if old["running"]:
            attempt(errors, wait_player if unit == PLAYER else wait_web)
        try:
            if snapshot(unit) != old:
                raise RuntimeError(f"Unexpected restored state: {unit}")
        except Exception as exc:
            errors.append(str(exc))


def change_selection(selection=None):
    """Start/stop with rollback; enablement is the persistent user intent."""
    with locked():
        ensure_clean()
        old = snapshot(PLAYER)
        path = ROOT / "selection.json"
        previous = file_snapshot(path)
        if selection is not None:
            selection = validate_selection(selection)
        try:
            if selection is None:
                ctl("disable", "--now", PLAYER)
            else:
                atomic_write(path, json.dumps(selection).encode(), 0o600)
                ctl("restart", PLAYER)
                wait_player()
                ctl("enable", PLAYER)
            expected = selection is not None
            if snapshot(PLAYER) != {"running": expected, "enabled": expected}:
                raise RuntimeError("Unexpected player state")
        except Exception as exc:
            errors = []
            attempt(errors, ctl, "stop", PLAYER)
            try:
                restore_file(path, previous)
            except Exception as restore_error:
                errors.append(str(restore_error))
                restored = False
            else:
                restored = True
            if restored:
                restore_service(PLAYER, old, errors)
            else:
                # Restore enablement only if the selection is known restored;
                # otherwise prevent an unintended boot.
                attempt(errors, ctl, "disable", PLAYER)
            if errors:
                raise RuntimeError("Selection rollback incomplete: " + "; ".join(errors)) from exc
            raise


def read_bundle(archive):
    if len(archive) > 32 * 1024**2:
        raise ValueError("Archive too large")
    result = {}
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as tar:
        for member in tar:
            name = member.name.removeprefix("./")
            if name not in FILES:
                if name in ("", ".", "systemd") and member.isdir():
                    continue
                if name == "README.md" and member.isfile() and member.size <= 1024**2:
                    continue
                raise ValueError(f"Unexpected archive member: {name}")
            if name in result or not member.isfile() or member.size > FILES[name][2]:
                raise ValueError(f"Invalid archive member: {name}")
            result[name] = tar.extractfile(member).read()
    if result.keys() != FILES.keys():
        raise ValueError("Incomplete bundle: " + ", ".join(FILES.keys() - result.keys()))
    binary = result["pindi"]
    if binary[:6] != b"\x7fELF\x02\x01" or binary[18:20] != b"\xb7\x00":
        raise ValueError("Not an ARM64 ELF binary")
    for name in ("webui.py", "systemd/player-launch.py", "systemd/pindi_admin.py"):
        compile(result[name], name, "exec")
    for name in ("systemd/pindi-player.service", "systemd/pindi-webui.service"):
        if b"[Service]" not in result[name] or b"ExecStart=" not in result[name]:
            raise ValueError("Invalid unit: " + name)
    return result


def preflight(bundle):
    with tempfile.TemporaryDirectory() as tmp:
        candidate = Path(tmp) / "pindi"
        candidate.write_bytes(bundle["pindi"])
        candidate.chmod(0o755)
        deps = subprocess.run(["ldd", str(candidate)], capture_output=True, text=True, timeout=10)
        if deps.returncode or "not found" in deps.stdout + deps.stderr:
            raise ValueError("Missing runtime dependencies")
        unit_paths = []
        for name in ("systemd/pindi-player.service", "systemd/pindi-webui.service"):
            path = Path(tmp) / Path(name).name
            path.write_bytes(bundle[name])
            unit_paths.append(str(path))
        recovery = Path(tmp) / RECOVERY
        recovery.write_bytes(RECOVERY_UNIT)
        subprocess.run(["systemd-analyze", "verify", *unit_paths, str(recovery)],
                       check=True, timeout=30, capture_output=True, text=True)


def paths():
    return {name: item[0] for name, item in FILES.items()} | {"checksum": ROOT / "installed-sha256"}


def rollback(journal, boot=False):
    if journal.get("version") != 1 or set(journal.get("files", {})) != set(paths()) or set(journal.get("units", {})) != {PLAYER, WEB}:
        raise RuntimeError("Invalid recovery journal")
    errors = []
    units = journal["units"]
    # On boot the recovery unit is ordered before both services, so no
    # synchronous stop/start calls (which could deadlock the boot job).
    if not boot:
        for unit in units:
            try:
                current = snapshot(unit, missing=True)
            except Exception:
                # A failed query is not evidence that the unit is stopped.
                attempt(errors, ctl, "stop", unit)
            else:
                if current is not None:
                    attempt(errors, ctl, "stop", unit)
    for name, path in paths().items():
        attempt(errors, restore_file, path, journal["files"][name])
    attempt(errors, ctl, "daemon-reload")
    if not errors:
        for unit, old in units.items():
            restore_service(unit, old, errors, boot)
    if errors:
        # Keep the durable journal, and never deliberately start a mixed bundle.
        raise RuntimeError("Rollback incomplete: " + "; ".join(errors))
    remove(ROOT / "transaction.json")


def apply_bundle(bundle, checksum, installer=False):
    with locked():
        ensure_clean()
        # Recovery must be installed and active before publishing a journal.
        if snapshot(RECOVERY) != {"running": True, "enabled": True}:
            raise RuntimeError("Boot recovery not available; run the installer first")
        units = {PLAYER: snapshot(PLAYER, missing=installer), WEB: snapshot(WEB, missing=installer)}
        journal = {"version": 1, "installer": installer, "units": units,
                   "files": {name: file_snapshot(path) for name, path in paths().items()}}
        atomic_write(ROOT / "transaction.json", json.dumps(journal).encode(), 0o600)
        try:
            if units[WEB] is not None:
                ctl("stop", WEB)
            if units[PLAYER] is not None:
                ctl("stop", PLAYER)
            for name, (path, mode, _) in FILES.items():
                atomic_write(path, bundle[name], mode)
            ctl("daemon-reload")
            if units[PLAYER] and units[PLAYER]["running"]:
                ctl("start", PLAYER)
                wait_player()
            if units[WEB] and units[WEB]["running"]:
                ctl("start", WEB)
                wait_web()
            for unit, old in units.items():
                expected = old or {"running": False, "enabled": False}
                if snapshot(unit) != expected:
                    raise RuntimeError("Unexpected state after bundle installation: " + unit)
            atomic_write(ROOT / "installed-sha256", checksum.encode(), 0o644)
            remove(ROOT / "transaction.json")
        except Exception as exc:
            try:
                rollback(journal)
            except Exception as recovery_error:
                raise RuntimeError(str(recovery_error)) from exc
            raise
        return bool(units[PLAYER] and units[PLAYER]["running"])


def bootstrap_recovery():
    """Install stable v1 recovery before any bundle mutations, including legacy migration."""
    with locked():
        ensure_clean()
        recovery = Path("/usr/local/lib/pindi/pindi-recovery.py")
        unit = Path("/etc/systemd/system/pindi-recovery.service")
        if not recovery.exists():
            atomic_write(recovery, Path(__file__).read_bytes(), 0o644)
        if not unit.exists():
            atomic_write(unit, RECOVERY_UNIT, 0o644)
        # Also gate older units (including the old controller) during migration.
        for service in (PLAYER, WEB):
            dropin = Path("/etc/systemd/system") / (service + ".d") / "10-pindi-recovery.conf"
            atomic_write(dropin, b"[Unit]\nRequires=pindi-recovery.service\nAfter=pindi-recovery.service\n", 0o644)
        ctl("daemon-reload")
        ctl("enable", RECOVERY)
    # The recovery process itself takes the lock, so start outside the lock.
    ctl("start", RECOVERY)


def recover_boot():
    with locked():
        path = ROOT / "transaction.json"
        if path.exists():
            journal = json.loads(path.read_text())
            if journal.get("version") != 1:
                raise RuntimeError("Unknown journal format")
            rollback(journal, boot=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["recover"]:
        recover_boot()
    elif len(sys.argv) == 3 and sys.argv[1] in ("install", "update"):
        installer = sys.argv[1] == "install"
        archive_path = Path(sys.argv[2])
        try:
            archive = archive_path.read_bytes()
            bundle = read_bundle(archive)
            preflight(bundle)
            if installer:
                bootstrap_recovery()
            apply_bundle(bundle, hashlib.sha256(archive).hexdigest(), installer=installer)
        finally:
            if not installer:
                archive_path.unlink(missing_ok=True)
    else:
        raise SystemExit("Usage: pindi_admin.py recover | install ARCHIVE | update ARCHIVE")
