#!/usr/bin/env bash
set -euo pipefail

APP_DIR="/home/pi/free-spot-cam"
if [[ -x "/usr/bin/freespotcam" ]]; then
  BIN="/usr/bin/freespotcam"
else
  BIN="${APP_DIR}/freespotcam"
fi
CONFIG="${APP_DIR}/config.json"

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}"
export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
export XDG_SESSION_TYPE="${XDG_SESSION_TYPE:-wayland}"
export DISPLAY="${DISPLAY:-:0}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/1000/bus}"
export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-wayland}"

# Stop any previous FreeSpotCam / Python+VLC instances cleanly (avoid matching caller cmdline).
pkill -x freespotcam 2>/dev/null || true
pkill -f "[s]potcam_direct.py" 2>/dev/null || true
pkill -f "[p]lay_standalone_pi.sh" 2>/dev/null || true
pkill -f "[1]27.0.0.1:8090/live.flv" 2>/dev/null || true
sleep 0.5

exec "${BIN}" --config "${CONFIG}" --mode "${SPOTCAM_MODE:-0}" --fullscreen "$@"
