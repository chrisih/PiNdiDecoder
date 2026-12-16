#!/usr/bin/env bash
set -euo pipefail
repo=chrisih/PiNdiDecoder
wired=0
ram_logs=0
hw_watchdog=0
artifact=""
standard_sdk=""
advanced_sdk=""
check=0
temp_soft_limit=""
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
usage() {
  echo "Usage: bash install.sh [--standard-sdk ARCHIVE_OR_DIR] [--advanced-sdk ARCHIVE_OR_DIR]"
  echo "                       [--artifact FILE] [--check] [--wired-only] [--ram-logs] [--hardware-watchdog]"
  echo "                       [--temp-soft-limit 60-70]"
}
while (($#)); do
  case "$1" in
    --ram-logs) ram_logs=1; shift ;;
    --hardware-watchdog) hw_watchdog=1; shift ;;
    --wired-only) wired=1; shift ;;
    --temp-soft-limit)
      (($# >= 2)) && [[ $2 =~ ^(6[0-9]|70)$ ]] || { usage; exit 2; }
      temp_soft_limit=$2
      shift 2 ;;
    --artifact|--standard-sdk|--advanced-sdk)
      (($# >= 2)) || { usage; exit 2; }
      path=$(realpath -e -- "$2")
      case "$1" in
        --artifact) artifact=$path ;;
        --standard-sdk) standard_sdk=$path ;;
        --advanced-sdk) advanced_sdk=$path ;;
      esac
      shift 2 ;;
    --check) check=1; shift ;;
    --help|-h) usage; exit 0 ;;
    *) usage; exit 2 ;;
  esac
done
[[ $(id -u) != 0 ]] || { echo "Run as normal user (sudo is used when needed)."; exit 1; }
[[ $(dpkg --print-architecture) == arm64 ]] || { echo "64-bit Raspberry Pi OS required"; exit 1; }
. /etc/os-release
[[ ${VERSION_CODENAME:-} == bookworm || ${VERSION_CODENAME:-} == trixie ]] || { echo "Bookworm or Trixie required"; exit 1; }
model=$(tr -d '\0' < /proc/device-tree/model)
case "$model" in
  "Raspberry Pi 4 Model B"*) package_model=pi4b; cpu=cortex-a72 ;;
  *) package_model=pi3b; cpu=cortex-a53 ;;
esac
if [[ -n $temp_soft_limit ]]; then
  case "$model" in
    "Raspberry Pi 3 Model B Plus"*|"Raspberry Pi 3 Model A Plus"*) ;;
    *) echo "--temp-soft-limit requires a Raspberry Pi 3B+ or 3A+; detected: $model" >&2; exit 1 ;;
  esac
fi
if ((wired && !check)); then
  # Any wired default route counts, including USB Ethernet adapters (eth1, enx...).
  wired_route=0
  while read -r dev; do
    nic=/sys/class/net/$dev
    # Tunnels and bridges may route through Wi-Fi. Only a physical Ethernet
    # interface with carrier proves that a wired path will remain available.
    if [[ -e $nic/device && ! -e $nic/wireless && ! -e $nic/phy80211 ]] &&
       [[ $(cat "$nic/type") == 1 && $(cat "$nic/carrier" 2>/dev/null) == 1 ]]; then
      wired_route=1
      break
    fi
  done < <(ip -4 route show default | awk '{for (i = 1; i < NF; i++) if ($i == "dev") print $(i + 1)}')
  ((wired_route)) || { echo "Connect wired Ethernet (eth0 or a USB adapter) before disabling radios."; exit 1; }
  read -r -p "Disable Wi-Fi and Bluetooth after reboot? [y/N] " answer
  [[ $answer == y || $answer == Y ]] || exit 1
fi
if ((!check)); then
  sudo apt-get update
  packages=(curl ca-certificates avahi-daemon libavahi-client3 libavahi-common3 libdrm2 python3 v4l-utils)
  if [[ ${VERSION_CODENAME:-} == trixie ]]; then
    packages+=(libavcodec61 libavutil59)
    if [[ -n $advanced_sdk ]]; then packages+=(ffmpeg); fi
  fi
  if [[ -n $advanced_sdk ]]; then packages+=(g++ binutils pkg-config libdrm-dev); fi
  if [[ ${VERSION_CODENAME:-} == trixie ]]; then packages+=(libasound2t64); else packages+=(libasound2); fi
  sudo apt-get install -y "${packages[@]}"
  if [[ -n $advanced_sdk ]] && ! sudo apt-get install -y libavcodec-dev libavutil-dev; then
    echo "Warning: optional SpeedHQ development packages unavailable; continuing with HX." >&2
  fi
fi
tmp=$(mktemp -d)
was_running=0
cleanup() {
  if ((was_running)); then sudo systemctl start pindi-player || true; fi
  rm -rf "$tmp"
}
trap cleanup EXIT
if [[ -z $artifact ]]; then
  release="https://github.com/$repo/releases/latest/download"
  name="pindi-$package_model-arm64-bookworm.tar.gz"
  artifact="$tmp/$name"
  curl -fsSL --retry 3 "$release/$name.sha256" -o "$tmp/$name.sha256"
  curl -fsSL --retry 3 "$release/$name" -o "$artifact"
  (cd "$tmp" && sha256sum --check "$name.sha256")
fi
mkdir "$tmp/player"
tar -xzf "$artifact" -C "$tmp/player"
test -f "$tmp/player/pindi"
test -f "$tmp/player/webui.py"

unpack_sdk() {
  local input=$1 installer=$2 output=$3 entry
  local listing
  mkdir "$output"
  if [[ -d $input ]]; then
    printf '%s\n' "$input"
    return
  fi
  listing=$(tar -tzf "$input")
  if grep -qxF "$installer" <<< "$listing"; then
    entry=$installer
  elif grep -qxF "./$installer" <<< "$listing"; then
    entry=./$installer
  else
    echo "Expected official installer $installer in $input" >&2
    return 1
  fi
  tar -xzf "$input" -C "$output" -- "$entry"
  echo "Review and accept the NDI license in the official installer." >&2
  (cd "$output" && bash "./$installer" >&2)
  printf '%s\n' "$output"
}

sdk_library() {
  local directory=$1 soname=$2 candidate
  candidate=$(find "$directory" -type f -path "*/lib/aarch64-rpi4-linux-gnueabi/$soname.*" -print -quit)
  [[ -n $candidate ]] || { echo "Missing ARM64 $soname in $directory" >&2; return 1; }
  printf '%s\n' "$candidate"
}

std_lib=""
if [[ -n $standard_sdk ]] || ! /sbin/ldconfig -p | grep 'libndi.so.6 ' >/dev/null; then
  if [[ -z $standard_sdk ]]; then
    standard_sdk="$tmp/standard.tar.gz"
    curl -fsSL --retry 3 https://downloads.ndi.tv/SDK/NDI_SDK_Linux/Install_NDI_SDK_v6_Linux.tar.gz -o "$standard_sdk"
  fi
  standard_root=$(unpack_sdk "$standard_sdk" Install_NDI_SDK_v6_Linux.sh "$tmp/standard")
  std_lib=$(sdk_library "$standard_root" libndi.so.6)
  mkdir "$tmp/standard-runtime"
  install -m644 "$std_lib" "$tmp/standard-runtime/libndi.so.6"
fi

stage=""
if [[ -n $advanced_sdk ]]; then
  command -v ffmpeg >/dev/null || { echo "Install Raspberry Pi FFmpeg with h264_v4l2m2m NV12 support to use Advanced HX High."; exit 1; }
  decoder_help=$(ffmpeg -hide_banner -h decoder=h264_v4l2m2m 2>&1)
  grep -q 'pixel_format' <<< "$decoder_help" && grep -q 'nv12' <<< "$decoder_help" || {
    echo "Advanced HX High requires a Raspberry Pi FFmpeg decoder with NV12 output."; exit 1;
  }
  advanced_root=$(unpack_sdk "$advanced_sdk" Install_NDI_Advanced_SDK_v6_Linux.sh "$tmp/advanced")
  adv_lib=$(sdk_library "$advanced_root" libndi_advanced.so.6)
  header=$(find "$advanced_root" -type f -name Processing.NDI.Advanced.h -print -quit)
  test -n "$header"
  source="$tmp/player/advanced-receive.cpp"
  if [[ ! -f $source ]]; then source="$script_dir/experiments/advanced-hx/receive.cpp"; fi
  [[ -f $source ]] || { echo "Use a current release archive or run install.sh from the PiNdiDecoder checkout."; exit 1; }
  stage="$tmp/advanced-runtime"
  mkdir "$stage"
  install -m644 "$adv_lib" "$stage/libndi_advanced.so.6"
  if [[ -f $tmp/player/advanced-speedhq/direct_player.hpp ]]; then
    hx_includes=(-I "$tmp/player/advanced-speedhq")
  else
    hx_includes=(-I "$script_dir/src" -I "$script_dir/experiments/advanced-hx")
  fi
  hx_drm_flags=$(pkg-config --cflags --libs libdrm)
  g++ -std=c++17 -O3 -DNDEBUG -mcpu="$cpu" -pthread "${hx_includes[@]}" \
    -isystem "$(dirname "$header")" "$source" \
    "$stage/libndi_advanced.so.6" $hx_drm_flags -Wl,-rpath,'$ORIGIN' \
    -o "$stage/pindi-advanced-hx-receive"
  deps=$(ldd "$stage/pindi-advanced-hx-receive")
  grep -Fq "$stage/libndi_advanced.so.6" <<< "$deps"
  if grep -q 'not found' <<< "$deps"; then echo "$deps"; exit 1; fi
  LD_LIBRARY_PATH="$stage" "$stage/pindi-advanced-hx-receive" --check-drm
  isp_source="$tmp/player/advanced-speedhq/isp.cpp"
  if [[ ! -f $isp_source ]]; then isp_source="$script_dir/experiments/sdk-isp/player.cpp"; fi
  if [[ -f $isp_source ]]; then
    g++ -std=c++17 -O3 -mcpu="$cpu" -pthread "${hx_includes[@]}" -isystem "$(dirname "$header")" \
      "$isp_source" "$stage/libndi_advanced.so.6" $hx_drm_flags -Wl,-rpath,'$ORIGIN' -o "$stage/pindi-sdk-isp"
  fi
  # Build the HEVC player against local Raspberry Pi FFmpeg libraries.
  hevc_source="$tmp/player/advanced-speedhq/hevc.cpp"
  if [[ ! -f $hevc_source ]]; then hevc_source="$script_dir/experiments/advanced-hx/hevc.cpp"; fi
  if [[ $package_model == pi4b && -f $hevc_source ]] &&
     hevc_flags=$(pkg-config --cflags --libs libdrm libavcodec libavutil); then
    if ! g++ -std=c++17 -O3 -DNDEBUG -mcpu="$cpu" -pthread "${hx_includes[@]}" \
      -isystem "$(dirname "$header")" "$hevc_source" $hevc_flags -o "$stage/pindi-hevc-test"; then
      echo "Warning: HEVC DRM player could not be built." >&2
      rm -f "$stage/pindi-hevc-test"
    fi
  fi
  # Optional direct Full NDI (SpeedHQ) player; the service falls back to the standard player without it.
  speedhq_dir="$tmp/player/advanced-speedhq"
  if [[ ! -f $speedhq_dir/pipeline.cpp ]]; then speedhq_dir=""; fi
  if [[ -n $speedhq_dir ]]; then
    speedhq_source="$speedhq_dir/pipeline.cpp"; speedhq_include="$speedhq_dir"
  else
    speedhq_source="$script_dir/experiments/speedhq/pipeline.cpp"; speedhq_include="$script_dir/src"
  fi
  if [[ -f $speedhq_source ]] && speedhq_flags=$(pkg-config --cflags --libs libdrm libavcodec libavutil) &&
     g++ -std=c++17 -O3 -DNDEBUG -mcpu="$cpu" -pthread -I "$speedhq_include" -isystem "$(dirname "$header")" \
       "$speedhq_source" "$stage/libndi_advanced.so.6" $speedhq_flags -Wl,-rpath,'$ORIGIN' \
       -o "$stage/pindi-advanced-speedhq"; then
    LD_LIBRARY_PATH="$stage" "$stage/pindi-advanced-speedhq" --check ||
      echo "SpeedHQ decoder has no slice threads (FFmpeg 7.1 needed); Full NDI will use the standard player."
  else
    echo "Warning: direct Full NDI (SpeedHQ) player was not built; Full NDI will use the standard player." >&2
    rm -f "$stage/pindi-advanced-speedhq"
  fi
fi
if [[ -n $std_lib ]]; then
  deps=$(LD_LIBRARY_PATH="$tmp/standard-runtime" ldd "$tmp/player/pindi")
else
  deps=$(ldd "$tmp/player/pindi")
fi
echo "$deps"
if grep -q 'not found' <<< "$deps"; then echo "Missing runtime dependencies"; exit 1; fi
if ((check)); then
  echo "Validation complete. The release and selected SDKs are ready to install."
  exit 0
fi
install_atomic() {
  local mode=$1 input=$2 destination=$3 swap
  swap=$(sudo mktemp "${destination}.XXXXXX")
  sudo install -m "$mode" "$input" "$swap"
  sudo mv -fT -- "$swap" "$destination"
}
if sudo systemctl is-active --quiet pindi-player; then
  sudo systemctl stop pindi-player
  was_running=1
fi
if [[ -n $std_lib ]]; then
  sudo install -d /usr/local/lib
  std_name=$(basename "$std_lib")
  install_atomic 644 "$std_lib" "/usr/local/lib/$std_name"
  sudo ln -sfn "$std_name" /usr/local/lib/libndi.so.6
  sudo /sbin/ldconfig
fi
if [[ -n $stage ]]; then
  sudo install -d -m755 /opt/pindi-advanced
  install_atomic 644 "$stage/libndi_advanced.so.6" /opt/pindi-advanced/libndi_advanced.so.6
  install_atomic 755 "$stage/pindi-advanced-hx-receive" /opt/pindi-advanced/pindi-advanced-hx-receive
  if [[ -f $stage/pindi-hevc-test ]]; then
    install_atomic 755 "$stage/pindi-hevc-test" /opt/pindi-advanced/pindi-hevc-test
  fi
  if [[ -f $stage/pindi-sdk-isp ]]; then
    install_atomic 755 "$stage/pindi-sdk-isp" /opt/pindi-advanced/pindi-sdk-isp
  fi
  if [[ -f $stage/pindi-advanced-speedhq ]]; then
    install_atomic 755 "$stage/pindi-advanced-speedhq" /opt/pindi-advanced/pindi-advanced-speedhq
  else
    sudo rm -f /opt/pindi-advanced/pindi-advanced-speedhq
  fi
fi
sudo systemctl enable --now avahi-daemon
if [[ -f $tmp/player/libpindi-hwdec.so ]]; then
  install_atomic 755 "$tmp/player/libpindi-hwdec.so" /usr/local/bin/libpindi-hwdec.so
fi
install_atomic 755 "$tmp/player/pindi" /usr/local/bin/pindi
# Existing Full HD splash images use a standalone copy of the NV12 renderer.
splash=/opt/pindi-boot-splash
if [[ -f $tmp/player/pindi-advanced-hx-render && -f $splash/logo-strip.nv12 && -f $splash/start.sh &&
      -f $splash/render-fullhd && ! -L $splash/render-fullhd ]] &&
   grep -q 'render-fullhd' "$splash/start.sh"; then
  install_atomic 755 "$tmp/player/pindi-advanced-hx-render" "$splash/render-fullhd"
fi
if ((wired)); then
  cfg=/boot/firmware/config.txt
  test -f "$cfg"
  sudo cp -an "$cfg" "$cfg.pindi-backup"
  if ! grep -q '^# BEGIN PiNdiDecoder radios$' "$cfg"; then
    printf '\n[all]\n# BEGIN PiNdiDecoder radios\ndtoverlay=disable-wifi\ndtoverlay=disable-bt\n# END PiNdiDecoder radios\n' | sudo tee -a "$cfg" >/dev/null
  fi
  echo "Radio settings take effect after reboot. Backup: $cfg.pindi-backup"
fi
if [[ -n $temp_soft_limit ]]; then
  cfg=/boot/firmware/config.txt
  test -f "$cfg"
  sudo cp -an "$cfg" "$cfg.pindi-backup"
  if grep -q '^# BEGIN PiNdiDecoder thermal$' "$cfg"; then
    sudo sed -i "/^# BEGIN PiNdiDecoder thermal\$/,/^# END PiNdiDecoder thermal\$/s/^temp_soft_limit=.*/temp_soft_limit=$temp_soft_limit/" "$cfg"
  else
    printf '\n[all]\n# BEGIN PiNdiDecoder thermal\ntemp_soft_limit=%s\n# END PiNdiDecoder thermal\n' "$temp_soft_limit" | sudo tee -a "$cfg" >/dev/null
  fi
  echo "temp_soft_limit=$temp_soft_limit takes effect after reboot. Above 60 °C it can cause instability without good cooling. Backup: $cfg.pindi-backup"
fi
# Install the network controller and publish its API via DNS-SD.
install_atomic 755 "$tmp/player/webui.py" /usr/local/bin/pindi-webui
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
if ((ram_logs)); then
  sudo install -d /etc/systemd/journald.conf.d
  printf "[Journal]\nStorage=volatile\nRuntimeMaxUse=32M\n" | sudo tee /etc/systemd/journald.conf.d/90-pindi.conf >/dev/null
  sudo systemctl restart systemd-journald
fi
if ((hw_watchdog)); then
  if [[ ! -c /dev/watchdog0 ]]; then
    echo "Hardware watchdog unavailable; not enabling."
  else
    sudo install -d /etc/systemd/system.conf.d
    printf "[Manager]\nRuntimeWatchdogSec=30s\n" | sudo tee /etc/systemd/system.conf.d/90-pindi-watchdog.conf >/dev/null
    echo "Hardware watchdog configuration takes effect after reboot."
  fi
fi
sudo install -d /etc/sysctl.d
printf "net.core.rmem_max=8388608\nnet.core.rmem_default=2097152\n" | sudo tee /etc/sysctl.d/90-pindi-network.conf >/dev/null
sudo sysctl -q -p /etc/sysctl.d/90-pindi-network.conf || true
sudo systemctl daemon-reload
sudo systemctl enable pindi-webui
sudo systemctl restart pindi-webui
cat > "$tmp/pindi-control.service" <<'XML'
<?xml version="1.0" standalone="no"?>
<!DOCTYPE service-group SYSTEM "avahi-service.dtd">
<service-group>
  <name replace-wildcards="yes">PiNdiDecoder on %h</name>
  <service>
    <type>_pindi-ctrl._tcp</type>
    <port>8080</port>
    <txt-record>path=/api/v1</txt-record>
  </service>
</service-group>
XML
install_atomic 644 "$tmp/pindi-control.service" /etc/avahi/services/pindi-control.service
if ((was_running)); then
  sudo systemctl start pindi-player
  was_running=0
fi
echo "Web UI: sudo systemctl start pindi-webui"
echo "Password: sudo cat /var/lib/pindi/web-token"
echo "Installed. Run: pindi --list"
echo "HDMI: sudo pindi --play SOURCE"
echo "Experimental H264 hardware: sudo pindi --hwdec --play SOURCE"
echo "Benchmark: pindi 'exact source name'"
pindi --list
