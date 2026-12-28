#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PORT="${FSC_WEB_PORT:-8088}"
LAN_IP="$(hostname -I 2>/dev/null | awk '{print $1}' || echo "127.0.0.1")"

if [[ -f "$SCRIPT_DIR/tunnel.env" ]]; then
  set -a
  # shellcheck disable=SC1091
  source "$SCRIPT_DIR/tunnel.env"
  set +a
fi

echo "LAN URL:    http://${LAN_IP}:${PORT}"
if [[ "${TUNNEL_MODE:-}" == "tailscale" ]] && command -v tailscale >/dev/null 2>&1; then
  TS_URL="$(tailscale funnel status 2>/dev/null | grep -Eo 'https://[a-zA-Z0-9.-]+\.ts\.net(:[0-9]+)?' | head -n 1 || true)"
  if [[ -n "$TS_URL" ]]; then
    echo "Public URL: $TS_URL"
  else
    echo "Public URL: Tailscale Funnel not yet enabled (run: tailscale funnel --bg ${PORT})"
  fi
elif [[ -f "$SCRIPT_DIR/tunnel_url.txt" ]]; then
  echo "Public URL: $(cat "$SCRIPT_DIR/tunnel_url.txt")"
elif [[ -f "$SCRIPT_DIR/tunnel.env" ]] || [[ -n "${CLOUDFLARE_TUNNEL_TOKEN:-}" ]]; then
  CONNS=0
  if [[ -f "$SCRIPT_DIR/cloudflared.log" ]]; then
    CONNS="$(grep -c "Registered tunnel connection" "$SCRIPT_DIR/cloudflared.log" 2>/dev/null || echo 0)"
  fi
  if [[ -f "$SCRIPT_DIR/cloudflared.pid" ]] && kill -0 "$(cat "$SCRIPT_DIR/cloudflared.pid" 2>/dev/null || echo 0)" 2>/dev/null; then
    echo "Public URL: Named Cloudflare Tunnel active (${CONNS} connection(s)) — use the Public Hostname configured in Cloudflare Zero Trust."
  else
    echo "Public URL: Named Cloudflare Tunnel configured, but cloudflared is not running."
  fi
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
