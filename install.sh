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
mkdir "$tmp/player"
tar -xzf "$artifact" -C "$tmp/player"
test -f "$tmp/player/pindi"
# Require a matched service bundle before touching installed components.
for file in webui.py systemd/player-launch.py systemd/pindi-player.service; do
  test -f "$tmp/player/$file" || { echo "Artifact lacks $file; use a complete service-enabled build."; exit 1; }
done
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
web_active=0
player_active=0
if sudo systemctl is-active --quiet pindi-webui; then web_active=1; fi
if sudo systemctl is-active --quiet pindi-player; then player_active=1; fi
if ((web_active)); then sudo systemctl stop pindi-webui; fi
if ((player_active)); then sudo systemctl stop pindi-player; fi
sudo install -m755 "$tmp/player/pindi" /usr/local/bin/pindi
deps=$(ldd /usr/local/bin/pindi)
echo "$deps"
if grep -q 'not found' <<< "$deps"; then echo "Missing runtime dependencies"; exit 1; fi
if ((wired)); then
  cfg=/boot/firmware/config.txt
  test -f "$cfg"
  sudo cp -an "$cfg" "$cfg.pindi-backup"
  if ! grep -q '^# BEGIN PiNdiDecoder radios$' "$cfg"; then
    printf '\n[all]\n# BEGIN PiNdiDecoder radios\ndtoverlay=disable-wifi\ndtoverlay=disable-bt\n# END PiNdiDecoder radios\n' | sudo tee -a "$cfg" >/dev/null
  fi
  echo "Radio settings take effect after reboot. Backup: $cfg.pindi-backup"
fi
# Install web controller as an optional manually started service.
sudo install -d -m755 /usr/local/lib/pindi
sudo install -m644 "$tmp/player/systemd/player-launch.py" /usr/local/lib/pindi/player-launch.py
sudo install -m644 "$tmp/player/systemd/pindi-player.service" /etc/systemd/system/pindi-player.service
sudo install -m755 "$tmp/player/webui.py" /usr/local/bin/pindi-webui
sudo tee /etc/systemd/system/pindi-webui.service >/dev/null <<'UNIT'
[Unit]
Description=PiNdiDecoder Web UI
After=network-online.target avahi-daemon.service
[Service]
Type=simple
ExecStart=/usr/bin/python3 /usr/local/bin/pindi-webui
Restart=on-failure
UMask=0077
NoNewPrivileges=true
[Install]
WantedBy=multi-user.target
UNIT
sudo systemctl daemon-reload
if ((player_active)); then sudo systemctl start pindi-player; fi
if ((web_active)); then sudo systemctl start pindi-webui; fi
# Legacy selections are not automatically started: explicit Start enables autostart.
echo "Web UI: sudo systemctl start pindi-webui"
echo "Password: sudo cat /var/lib/pindi/web-token"
echo "Installed. Run: pindi --list"
echo "HDMI: sudo pindi --play SOURCE"
echo "Experimental H264 hardware: sudo pindi --hwdec --play SOURCE"
echo "Benchmark: pindi 'exact source name'"
pindi --list
