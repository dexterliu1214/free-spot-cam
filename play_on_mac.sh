#!/usr/bin/env bash
set -euo pipefail

# Standalone SpotCam direct LAN player for macOS (NO SpotCam.app required)
# Usage: ./play_on_mac.sh [mode: 0=1080p | 1=360p] [player: vlc | mpv]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STREAM_MODE="${1:-0}"
PLAYER_CHOICE="${2:-vlc}"
CONFIG_PATH="${SCRIPT_DIR}/config.json"
LOG_FILE="/tmp/freespotcam_direct.log"

find_python() {
  for candidate in /opt/homebrew/bin/python3 /usr/local/bin/python3 /usr/bin/python3; do
    if [[ -x "$candidate" ]]; then
      echo "$candidate"
      return 0
    fi
  done
  command -v python3 2>/dev/null || return 1
}

find_vlc() {
  for candidate in /Applications/VLC.app/Contents/MacOS/VLC /opt/homebrew/bin/vlc /usr/local/bin/vlc; do
    if [[ -x "$candidate" ]]; then
      echo "$candidate"
      return 0
    fi
  done
  command -v vlc 2>/dev/null || return 1
}

find_mpv() {
  for candidate in /opt/homebrew/bin/mpv /usr/local/bin/mpv; do
    if [[ -x "$candidate" ]]; then
      echo "$candidate"
      return 0
    fi
  done
  command -v mpv 2>/dev/null || return 1
}

PYTHON_BIN="$(find_python)" || {
  echo "ERROR: python3 not found." >&2
  exit 1
}

case "$PLAYER_CHOICE" in
  vlc)
    PLAYER_BIN="$(find_vlc)" || {
      echo "ERROR: VLC not found. Install VLC or pass 'mpv'." >&2
      exit 1
    }
    ;;
  mpv)
    PLAYER_BIN="$(find_mpv)" || {
      echo "ERROR: mpv not found. Install mpv or pass 'vlc'." >&2
      exit 1
    }
    ;;
  *)
    echo "Usage: $0 [0=1080p | 1=360p] [vlc | mpv]" >&2
    exit 1
    ;;
esac

if [[ -f "${HOME}/Library/Application Support/FreeSpotCam/config.json" ]]; then
  CONFIG_PATH="${HOME}/Library/Application Support/FreeSpotCam/config.json"
fi

# Reuse port 8090 if spotcam_direct.py is already running there; otherwise pick 8090 or 8091
LISTEN_PORT=""
STARTED_DIRECT=0
DIRECT_PID=""

if curl -sf --max-time 1 "http://127.0.0.1:8090/health" 2>/dev/null | grep -q '"camera_ip"'; then
  LISTEN_PORT="8090"
else
  for p in 8090 8091; do
    if ! curl -sf --max-time 1 "http://127.0.0.1:${p}/health" >/dev/null 2>&1 && \
       ! lsof -nP -iTCP:"${p}" -sTCP:LISTEN >/dev/null 2>&1; then
      LISTEN_PORT="$p"
      break
    fi
  done
fi

if [[ -z "$LISTEN_PORT" ]]; then
  echo "ERROR: Ports 8090 and 8091 are both busy." >&2
  exit 1
fi

STREAM_URL="http://127.0.0.1:${LISTEN_PORT}/live.flv"
HEALTH_URL="http://127.0.0.1:${LISTEN_PORT}/health"

cleanup() {
  if [[ "$STARTED_DIRECT" -eq 1 && -n "$DIRECT_PID" ]]; then
    kill "$DIRECT_PID" 2>/dev/null || true
    wait "$DIRECT_PID" 2>/dev/null || true
  fi
}
trap cleanup INT TERM EXIT

if ! curl -sf --max-time 1 "$HEALTH_URL" 2>/dev/null | grep -q '"camera_ip"'; then
  : > "$LOG_FILE"
  echo "Starting spotcam_direct.py (mode=${STREAM_MODE}, port=${LISTEN_PORT})..."
  "$PYTHON_BIN" "${SCRIPT_DIR}/spotcam_direct.py" \
    --config "$CONFIG_PATH" \
    --mode "$STREAM_MODE" \
    --listen-host 127.0.0.1 \
    --listen-port "$LISTEN_PORT" \
    </dev/null >>"$LOG_FILE" 2>&1 &
  DIRECT_PID=$!
  STARTED_DIRECT=1

  echo -n "Connecting to camera"
  READY=0
  for _ in $(seq 1 20); do
    if ! kill -0 "$DIRECT_PID" 2>/dev/null; then
      echo ""
      echo "ERROR: spotcam_direct.py exited unexpectedly. Check ${LOG_FILE}" >&2
      cat "$LOG_FILE" >&2 || true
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
    echo "WARNING: Stream not ready after 10s; launching player anyway."
  fi
else
  echo "Reusing running spotcam_direct.py on port ${LISTEN_PORT}."
fi

echo "Playing ${STREAM_URL} with ${PLAYER_CHOICE} (quit player to stop cleanly)..."
if [[ "$PLAYER_CHOICE" == "vlc" ]]; then
  "$PLAYER_BIN" --network-caching=500 --no-video-title-show "$STREAM_URL"
else
  "$PLAYER_BIN" --profile=low-latency --cache=no "$STREAM_URL"
fi
