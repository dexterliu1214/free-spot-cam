#!/usr/bin/env bash
set -euo pipefail

MODE="${1:-0}"
OUTPUT="${2:-}"
if [[ -z "$OUTPUT" ]]; then
  echo "Usage: $0 <mode:0|1> <rtsp_output_url>" >&2
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
CONFIG_PATH="${FSC_CONFIG_PATH:-$ROOT_DIR/config.json}"
FEED_BIN="$SCRIPT_DIR/fsc_owsp_feed"

PIPE_PID=""
cleanup() {
  if [[ -n "$PIPE_PID" ]]; then
    pkill -TERM -P "$PIPE_PID" 2>/dev/null || true
    kill -TERM "$PIPE_PID" 2>/dev/null || true
  fi
  wait 2>/dev/null || true
}
trap cleanup TERM INT EXIT

# Run pipeline in a subshell so cleanup kills both fsc_owsp_feed and ffmpeg cleanly.
(
  "$FEED_BIN" --config "$CONFIG_PATH" --mode "$MODE" | \
    exec ffmpeg -hide_banner -loglevel warning \
      -fflags +nobuffer+genpts -flags low_delay \
      -analyzeduration 500000 -probesize 500000 \
      -f flv -i pipe:0 \
      -c:v copy -c:a copy \
      -f rtsp -rtsp_transport tcp "$OUTPUT"
) &
PIPE_PID=$!
wait "$PIPE_PID"
