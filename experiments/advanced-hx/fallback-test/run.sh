#!/bin/bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
source_name=$(python3 -c 'import json; print(json.load(open("/var/lib/pindi/selection.json"))["source"])')
source_name=${PINDI_TEST_SOURCE:-$source_name}
previous_state=$(systemctl show pindi-player -p ActiveState --value)
systemctl stop pindi-player
restore() {
  case "$previous_state" in
    active|activating|reloading) systemctl start pindi-player ;;
  esac
  date -Is > finished
}
trap restore EXIT
python3 -u fallback.py "$source_name" "$@" > playback.log 2>&1
