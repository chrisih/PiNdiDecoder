#!/usr/bin/env python3
"""Read the saved selection and replace this process with the player."""
import json
import os
import sys
from pathlib import Path

PROFILES = {
    "performance": ["--performance"],
    "quality": ["--hwdec", "--play"],
    "software": ["--play"],
}
PLAYER = "/usr/local/bin/pindi"


def command(selection):
    if not isinstance(selection, dict):
        raise ValueError("Invalid selection")
    source = selection.get("source")
    profile = selection.get("profile")
    if not isinstance(source, str) or not source.strip() or len(source) > 512 or "\x00" in source:
        raise ValueError("Invalid source")
    if not isinstance(profile, str) or profile not in PROFILES:
        raise ValueError("Invalid profile")
    return [PLAYER, *PROFILES[profile], source], "low" if profile == "performance" else "high"


def main():
    try:
        args, bandwidth = command(json.loads(Path("/var/lib/pindi/selection.json").read_text()))
    except (OSError, ValueError, AttributeError) as exc:
        print(f"Invalid player configuration: {exc}", file=sys.stderr)
        return 78
    env = os.environ.copy()
    env["PINDI_BANDWIDTH"] = bandwidth
    os.execve(PLAYER, args, env)


if __name__ == "__main__":
    sys.exit(main())
