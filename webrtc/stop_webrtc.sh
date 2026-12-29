#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

stop_pidfile() {
  local name="$1"
  local pf="$SCRIPT_DIR/${name}.pid"
  if [[ -f "$pf" ]]; then
    local pid
    pid="$(cat "$pf" 2>/dev/null || true)"
    if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
      pkill -TERM -P "$pid" 2>/dev/null || true
      kill -TERM "$pid" 2>/dev/null || true
      sleep 0.3
      kill -KILL "$pid" 2>/dev/null || true
    fi
    rm -f "$pf"
  fi
}

stop_pidfile cloudflared
stop_pidfile gateway
stop_pidfile go2rtc

# Clean up any leftover on-demand feeders or talkback sessions
pkill -TERM -x fsc_talkback 2>/dev/null || true
sleep 0.4
pkill -KILL -x fsc_talkback 2>/dev/null || true
pkill -x fsc_owsp_feed 2>/dev/null || true
rm -f "$SCRIPT_DIR/tunnel_url.txt"
echo "Stopped WebRTC gateway services."
