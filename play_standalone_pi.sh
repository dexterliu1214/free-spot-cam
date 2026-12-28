#!/usr/bin/env bash
set -euo pipefail

# 100% standalone SpotCam launcher for Raspberry Pi 3 (NO Mac bridge required)
# Usage: ./play_standalone_pi.sh [mode: 1=640x360 | 0=1080p] [--cli]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STREAM_MODE="${1:-1}"
FORCE_CLI="${2:-}"

LISTEN_PORT="8090"
STREAM_URL="http://127.0.0.1:${LISTEN_PORT}/live.flv"
HEALTH_URL="http://127.0.0.1:${LISTEN_PORT}/health"
DIRECT_LOG="${SCRIPT_DIR}/direct.log"
DIRECT_PID=""
STARTED_DIRECT=0

cleanup() {
  STOP=1
  if [[ "$STARTED_DIRECT" -eq 1 && -n "$DIRECT_PID" ]]; then
    kill "$DIRECT_PID" 2>/dev/null || true
    wait "$DIRECT_PID" 2>/dev/null || true
  fi
}

STOP=0
trap 'cleanup; echo ""; echo "Stopped."; exit 0' INT TERM EXIT

# Auto-detect active Wayland/X11 desktop session when launched over SSH
if [[ "$FORCE_CLI" != "--cli" ]]; then
  if [[ -z "${XDG_RUNTIME_DIR:-}" && -d "/run/user/$(id -u)" ]]; then
    export XDG_RUNTIME_DIR="/run/user/$(id -u)"
  fi
  if [[ -z "${WAYLAND_DISPLAY:-}" && -n "${XDG_RUNTIME_DIR:-}" && -S "${XDG_RUNTIME_DIR}/wayland-0" ]]; then
    export WAYLAND_DISPLAY="wayland-0"
    export XDG_SESSION_TYPE="wayland"
  fi
  if [[ -z "${DISPLAY:-}" && -S "/tmp/.X11-unix/X0" ]]; then
    export DISPLAY=":0"
  fi
  if [[ -z "${DBUS_SESSION_BUS_ADDRESS:-}" && -n "${XDG_RUNTIME_DIR:-}" && -S "${XDG_RUNTIME_DIR}/bus" ]]; then
    export DBUS_SESSION_BUS_ADDRESS="unix:path=${XDG_RUNTIME_DIR}/bus"
  fi
fi

if [[ "$FORCE_CLI" == "--cli" || ( -z "${WAYLAND_DISPLAY:-}" && -z "${DISPLAY:-}" ) ]]; then
  PLAYER="cvlc"
else
  PLAYER="vlc"
fi

if ! command -v "$PLAYER" >/dev/null 2>&1; then
  echo "ERROR: ${PLAYER} not found. Install with: sudo apt install vlc" >&2
  exit 1
fi

if ! curl -sf --max-time 1 "$HEALTH_URL" >/dev/null 2>&1; then
  echo "Starting spotcam_direct.py (mode=${STREAM_MODE})..."
  python3 "${SCRIPT_DIR}/spotcam_direct.py" \
    --config "${SCRIPT_DIR}/config.json" \
    --mode "$STREAM_MODE" \
    --listen-host 127.0.0.1 \
    --listen-port "$LISTEN_PORT" \
    </dev/null >>"$DIRECT_LOG" 2>&1 &
  DIRECT_PID=$!
  STARTED_DIRECT=1

  echo -n "Waiting for camera stream"
  READY=0
  for _ in $(seq 1 20); do
    if ! kill -0 "$DIRECT_PID" 2>/dev/null; then
      echo ""
      echo "ERROR: spotcam_direct.py exited unexpectedly. Check ${DIRECT_LOG}" >&2
      exit 1
    fi
    if curl -sf --max-time 1 "$HEALTH_URL" 2>/dev/null | grep -q '"has_avcc": true'; then
      READY=1
      break
    fi
    echo -n "."
    sleep 0.5
  done
  echo ""
  if [[ "$READY" -ne 1 ]]; then
    echo "WARNING: Stream not ready after 10s; VLC will retry when ready."
  fi
else
  echo "Reusing running spotcam_direct.py on port ${LISTEN_PORT}."
fi

VLC_ARGS=(
  --network-caching=1000
  --avcodec-codec=h264
  --avcodec-hw=none
  --no-video-title-show
)
if [[ "$PLAYER" == "vlc" ]]; then
  VLC_ARGS+=(--vout=gles2)
fi

echo "Playing standalone SpotCam stream: ${STREAM_URL}"
echo "Player: ${PLAYER}  |  Press Ctrl+C to quit."

while [[ "$STOP" -eq 0 ]]; do
  set +e
  "$PLAYER" "${VLC_ARGS[@]}" "$STREAM_URL"
  RC=$?
  set -e

  if [[ "$STOP" -ne 0 || "$RC" -eq 0 || "$RC" -eq 130 ]]; then
    break
  fi
  echo "VLC exited (code=${RC}); reconnecting in 2s..."
  sleep 2
done
