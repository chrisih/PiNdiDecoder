#!/usr/bin/env bash
set -euo pipefail

if (( $# != 6 )); then
    echo "Usage: $0 BUILD_DIR SOURCE SECONDS CRTC PLANE FPS_NUM/FPS_DEN" >&2
    exit 2
fi
build=$1 source=$2 seconds=$3 crtc=$4 plane=$5 rate=$6
if [[ ! $rate =~ ^[1-9][0-9]*/[1-9][0-9]*$ ]]; then
    echo "FPS must be a positive ratio, for example 30000/1001" >&2
    exit 2
fi
"$build/pindi-advanced-hx-receive" "$source" "$seconds" |
    ffmpeg -nostdin -hide_banner -loglevel warning -probesize 65536 -analyzeduration 1000000 \
        -r "$rate" -f h264 -c:v h264_v4l2m2m -pixel_format nv12 -i pipe:0 \
        -an -pix_fmt nv12 -threads:v 1 -f rawvideo - |
    "$build/pindi-advanced-hx-render" nv12 "$crtc" "$plane" "${rate%/*}" "${rate#*/}"
