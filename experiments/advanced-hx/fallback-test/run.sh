#!/bin/bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
source_name=$(python3 -c 'import json; print(json.load(open("/var/lib/pindi/selection.json"))["source"])')
source_name=${PINDI_TEST_SOURCE:-$source_name}
systemctl is-active --quiet pindi-player
systemctl stop pindi-player
restore() {
  systemctl start pindi-player
  date -Is > finished
}
trap restore EXIT
python3 -u fallback.py "$source_name" "$@" > playback.log 2>&1
