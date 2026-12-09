#!/usr/bin/env python3
"""Include the project-owned HDMI helpers in the web UI release asset."""
import base64
import hashlib
import sys
from pathlib import Path


build, destination = map(Path, sys.argv[1:])
source = Path(__file__).parent
files = (source / "service.py", build / "pindi-hdmi-audio", build / "pindi-advanced-hx-render",
         build / "libpindi-advanced-hx-dmabuf.so")
hwdec = build / "libpindi-hwdec.so"
if hwdec.is_file():
    files += (hwdec,)
assets = {path.name: base64.b64encode(path.read_bytes()).decode() for path in files}
digest = hashlib.sha256(repr(assets).encode()).hexdigest()[:16]
ui = (source.parents[1] / "webui.py").read_text(encoding="utf-8")
ui = ui.replace('ADVANCED_RELEASE_ID=""', f"ADVANCED_RELEASE_ID={digest!r}", 1)
ui = ui.replace("ADVANCED_RELEASE_TOOLS={}", f"ADVANCED_RELEASE_TOOLS={assets!r}", 1)
compile(ui, str(destination), "exec")
destination.write_text(ui, encoding="utf-8", newline="\n")
