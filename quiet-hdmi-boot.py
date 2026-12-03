#!/usr/bin/env python3
"""Hide Raspberry Pi OS boot messages on the foreground HDMI console."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


OPTIONS = {
    "quiet": "quiet",
    "loglevel": "loglevel=3",
    "systemd.show_status": "systemd.show_status=false",
    "rd.systemd.show_status": "rd.systemd.show_status=false",
    "vt.global_cursor_default": "vt.global_cursor_default=0",
    "logo.nologo": "logo.nologo",
}
GETTY = "getty@tty1.service"
MASK = Path("/etc/systemd/system") / GETTY


def quiet_cmdline(original):
    lines = original.decode().splitlines()
    if len(lines) != 1 or not lines[0].strip():
        raise ValueError("Expected a single nonempty kernel command line")
    args = [
        "console=tty3" if arg == "console=tty1" else arg
        for arg in lines[0].split()
        if arg.partition("=")[0] not in OPTIONS
    ]
    return (" ".join(args + list(OPTIONS.values())) + "\n").encode()


def replace_cmdline(path, content):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as temp:
        staged = Path(temp.name)
        try:
            temp.write(content)
            temp.flush()
            os.fsync(temp.fileno())
            os.chmod(staged, path.stat().st_mode & 0o777)
            staged.replace(path)
        finally:
            staged.unlink(missing_ok=True)


def main(path=Path("/boot/firmware/cmdline.txt")):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("enable", "disable"))
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.exit(1, "Run this command with sudo.\n")
    backup = path.with_name("cmdline.txt.pindi-quiet-hdmi.backup")
    try:
        current = path.read_bytes()
        if args.action == "enable":
            if backup.exists():
                if current != quiet_cmdline(backup.read_bytes()) or (
                    not MASK.is_symlink() or os.readlink(MASK) != "/dev/null"
                ):
                    raise ValueError("Existing quiet-boot configuration needs manual review")
            elif os.path.lexists(MASK):
                raise ValueError(f"{MASK} is already customized")
            else:
                updated = quiet_cmdline(current)
                with backup.open("xb") as file:
                    file.write(current)
                try:
                    subprocess.run(["systemctl", "mask", GETTY], check=True)
                    replace_cmdline(path, updated)
                except (OSError, subprocess.SubprocessError):
                    restored = subprocess.run(["systemctl", "unmask", GETTY])
                    if restored.returncode == 0:
                        backup.unlink()
                    raise
        else:
            original = backup.read_bytes()
            if current not in (original, quiet_cmdline(original)):
                raise ValueError(f"Boot parameters changed since enable. Review {backup} manually.")
            if os.path.lexists(MASK) and (
                not MASK.is_symlink() or os.readlink(MASK) != "/dev/null"
            ):
                raise ValueError(f"{MASK} was customized since enable")
            replace_cmdline(path, original)
            subprocess.run(["systemctl", "unmask", GETTY], check=True)
            backup.unlink()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"{error}\n")
    print("Reboot the Raspberry Pi to apply the HDMI console change.")


if __name__ == "__main__":
    main()
