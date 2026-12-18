#!/usr/bin/env bash
set -euo pipefail
repo=chrisih/PiNdiDecoder
wired=0
artifact=""
while (($#)); do
  case "$1" in
    --wired-only) wired=1; shift ;;
    --artifact) artifact="$(realpath "$2")"; shift 2 ;;
    *) echo "Usage: bash install.sh [--wired-only] [--artifact FILE]"; exit 2 ;;
  esac
done
[[ $(id -u) != 0 ]] || { echo "Run as normal user (sudo is used when needed)."; exit 1; }
[[ $(dpkg --print-architecture) == arm64 ]] || { echo "64-bit Raspberry Pi OS required"; exit 1; }
. /etc/os-release
[[ ${VERSION_CODENAME:-} == bookworm || ${VERSION_CODENAME:-} == trixie ]] || { echo "Bookworm or Trixie required"; exit 1; }
if ((wired)); then
  ip -4 route show default | grep -q 'dev eth0' || { echo "Connect Ethernet (eth0) before disabling radios."; exit 1; }
  read -r -p "Disable Wi-Fi and Bluetooth after reboot? [y/N] " answer
  [[ $answer == y || $answer == Y ]] || exit 1
fi
sudo apt-get update
sudo apt-get install -y curl ca-certificates avahi-daemon libavahi-client3 libavahi-common3 unzip gh libdrm2 python3
if [[ ${VERSION_CODENAME:-} == trixie ]]; then
  sudo apt-get install -y libavcodec61 libavutil59
else
  echo "HX requires a compatible FFmpeg 7 runtime; Bookworm default FFmpeg is older."
fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if [[ -z $artifact ]]; then
  gh auth status || { echo "Run gh auth login, then retry, or use --artifact FILE."; exit 1; }
  run=$(gh run list -R "$repo" -w pi3-build.yml -b main -s success -L 1 --json databaseId --jq '.[0].databaseId')
  [[ $run =~ ^[0-9]+$ ]] || { echo "No successful build found"; exit 1; }
  gh run download "$run" -R "$repo" -n pindi-pi3b-arm64-bookworm -D "$tmp"
  artifact="$tmp/pindi-pi3b-arm64-bookworm.tar.gz"
fi
# Extract only the regular, unique transaction helper from the trusted artifact.
# It validates the complete bundle before touching any installed player files.
python3 - "$artifact" "$tmp/pindi_admin.py" <<'PYTHON'
import pathlib, sys, tarfile
with tarfile.open(sys.argv[1], "r:gz") as archive:
    entries = [m for m in archive if m.name in ("systemd/pindi_admin.py", "./systemd/pindi_admin.py")]
    if len(entries) != 1 or not entries[0].isfile() or entries[0].size > 1024**2:
        raise SystemExit("Artifact lacks a valid transaction helper")
    data = archive.extractfile(entries[0]).read()
    compile(data, sys.argv[2], "exec")
    pathlib.Path(sys.argv[2]).write_bytes(data)
PYTHON
# Reuse an already installed NDI v6 runtime on updates.
if ! ldconfig -p | grep 'libndi.so.6 ' >/dev/null; then
  cd "$tmp"
  curl -fL --retry 3 https://downloads.ndi.tv/SDK/NDI_SDK_Linux/Install_NDI_SDK_v6_Linux.tar.gz -o sdk.tar.gz
  tar -xzf sdk.tar.gz
  echo "Review and accept the NDI SDK license in the official installer."
  bash ./Install_NDI_SDK_v6_Linux.sh
  lib="$tmp/NDI SDK for Linux/lib/aarch64-rpi4-linux-gnueabi"
  test -d "$lib"
  sudo install -d /usr/local/lib
  sudo cp -a "$lib"/libndi.so* /usr/local/lib/
  sudo ldconfig
else
  echo "Existing NDI v6 runtime found; skipping SDK installation."
fi
sudo systemctl enable --now avahi-daemon
# The helper snapshots files and service states, verifies the candidate,
# and rolls back automatically on failure. No player service is enabled
# on a first install or a legacy migration.
sudo python3 "$tmp/pindi_admin.py" install "$artifact"
if ((wired)); then
  cfg=/boot/firmware/config.txt
  test -f "$cfg"
  sudo cp -an "$cfg" "$cfg.pindi-backup"
  if ! grep -q '^# BEGIN PiNdiDecoder radios$' "$cfg"; then
    printf '\n[all]\n# BEGIN PiNdiDecoder radios\ndtoverlay=disable-wifi\ndtoverlay=disable-bt\n# END PiNdiDecoder radios\n' | sudo tee -a "$cfg" >/dev/null
  fi
  echo "Radio settings take effect after reboot. Backup: $cfg.pindi-backup"
fi
echo "Web UI: sudo systemctl start pindi-webui"
echo "Password: sudo cat /var/lib/pindi/web-token"
echo "Installed. Run: pindi --list"
echo "HDMI: sudo pindi --play SOURCE"
echo "Experimental H264 hardware: sudo pindi --hwdec --play SOURCE"
echo "Benchmark: pindi 'exact source name'"
pindi --list || echo "Installation committed; source discovery failed."
