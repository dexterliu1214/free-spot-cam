#!/usr/bin/env bash
set -euo pipefail

# Play SpotCam LAN bridge stream on Raspberry Pi 3 using VLC
# Usage: ./play_on_pi.sh [MAC_IP] [mode: pi|flv|hls|raw|rtmp] [STREAM_SN] [--cli]

MAC_IP="${1:-192.168.1.100}"
MODE="${2:-pi}"
STREAM_SN="${3:-YOUR_CAMERA_SN}"
FORCE_CLI="${4:-}"

HTTP_PORT="8089"
RTMP_PORT="1935"

case "$MODE" in
  pi)
    URL="http://${MAC_IP}:${HTTP_PORT}/live?port=${RTMP_PORT}&app=pi&stream=${STREAM_SN}"
    CACHING="1500"
    ;;
  flv)
    URL="http://${MAC_IP}:${HTTP_PORT}/live?port=${RTMP_PORT}&app=vlc&stream=${STREAM_SN}"
    CACHING="1000"
    ;;
  hls)
    URL="http://${MAC_IP}:${HTTP_PORT}/hls/${STREAM_SN}.m3u8"
    CACHING="1500"
    ;;
  raw)
    URL="http://${MAC_IP}:${HTTP_PORT}/live?port=${RTMP_PORT}&app=live&stream=${STREAM_SN}"
    CACHING="1000"
    ;;
  rtmp)
    URL="rtmp://${MAC_IP}:${RTMP_PORT}/vlc/${STREAM_SN}"
    CACHING="1000"
    ;;
  *)
    echo "Usage: $0 [MAC_IP] [pi|flv|hls|raw|rtmp] [STREAM_SN] [--cli]" >&2
    exit 1
    ;;
esac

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
  if command -v vlc >/dev/null 2>&1; then
    PLAYER="vlc"
  else
    echo "ERROR: vlc/cvlc not found. Install with: sudo apt install vlc" >&2
    exit 1
  fi
fi

STOP=0
trap 'STOP=1; echo ""; echo "Stopping playback..."; exit 0' INT TERM

echo "Playing (${MODE}): ${URL}"
echo "Player: ${PLAYER}  |  Press Ctrl+C to quit."

VLC_ARGS=(
  --network-caching="$CACHING"
  --avcodec-codec=h264
  --avcodec-hw=none
  --no-video-title-show
)
if [[ "$PLAYER" == "vlc" ]]; then
  VLC_ARGS+=(--vout=gles2)
fi

while [[ "$STOP" -eq 0 ]]; do
  set +e
  "$PLAYER" "${VLC_ARGS[@]}" "$URL"
  RC=$?
  set -e

  if [[ "$STOP" -ne 0 || "$RC" -eq 0 || "$RC" -eq 130 ]]; then
    break
  fi
  echo "VLC exited (code=${RC}); reconnecting in 2s..."
  sleep 2
done
