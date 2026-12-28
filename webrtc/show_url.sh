#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PORT="${FSC_WEB_PORT:-8088}"
LAN_IP="$(hostname -I 2>/dev/null | awk '{print $1}' || echo "127.0.0.1")"

echo "LAN URL:    http://${LAN_IP}:${PORT}"
if [[ -f "$SCRIPT_DIR/tunnel_url.txt" ]]; then
  echo "Public URL: $(cat "$SCRIPT_DIR/tunnel_url.txt")"
elif [[ -f "$SCRIPT_DIR/cloudflared.log" ]]; then
  URL="$(grep -Eo 'https://[a-zA-Z0-9.-]+\.trycloudflare\.com' "$SCRIPT_DIR/cloudflared.log" | head -n 1 || true)"
  if [[ -n "$URL" ]]; then
    echo "Public URL: $URL"
  else
    echo "Public URL: (not ready yet - check webrtc/cloudflared.log)"
  fi
else
  echo "Public URL: (tunnel not running)"
fi
