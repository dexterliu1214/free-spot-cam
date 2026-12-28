#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN_DIR="$SCRIPT_DIR/bin"
PORT="${FSC_WEB_PORT:-8088}"

if [[ -f "$SCRIPT_DIR/tunnel.env" ]]; then
  set -a
  # shellcheck disable=SC1091
  source "$SCRIPT_DIR/tunnel.env"
  set +a
fi

"$SCRIPT_DIR/stop_webrtc.sh" >/dev/null 2>&1 || true
sleep 0.4

if [[ ! -f "$SCRIPT_DIR/web_auth.json" ]]; then
  NEW_PW="$(python3 -c 'import secrets; a="abcdefghjkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789"; print("".join(secrets.choice(a) for _ in range(12)))')"
  python3 "$SCRIPT_DIR/fsc_web_gateway.py" --auth-file "$SCRIPT_DIR/web_auth.json" --set-password "$NEW_PW"
  echo "INITIAL_WEB_PASSWORD=$NEW_PW"
fi

echo "[1/3] Starting go2rtc (127.0.0.1:1984 / RTSP 127.0.0.1:8554 / WebRTC :8555)..."
setsid nohup "$BIN_DIR/go2rtc" -config "$SCRIPT_DIR/go2rtc.yaml" \
  >"$SCRIPT_DIR/go2rtc.log" 2>&1 </dev/null &
echo $! > "$SCRIPT_DIR/go2rtc.pid"

for _ in $(seq 1 30); do
  if curl -fsS "http://127.0.0.1:1984/api/streams" >/dev/null 2>&1; then
    break
  fi
  sleep 0.2
done

echo "[2/3] Starting authenticated WebRTC gateway (0.0.0.0:${PORT})..."
setsid nohup python3 "$SCRIPT_DIR/fsc_web_gateway.py" \
  --host 0.0.0.0 --port "$PORT" \
  --go2rtc 127.0.0.1:1984 \
  --config "$ROOT_DIR/config.json" \
  --cloud-auth "$ROOT_DIR/cloud_auth.json" \
  --auth-file "$SCRIPT_DIR/web_auth.json" \
  >"$SCRIPT_DIR/gateway.log" 2>&1 </dev/null &
echo $! > "$SCRIPT_DIR/gateway.pid"

for _ in $(seq 1 30); do
  if curl -fsS "http://127.0.0.1:${PORT}/health" >/dev/null 2>&1; then
    break
  fi
  sleep 0.2
done

echo "[3/3] Starting public tunnel..."
rm -f "$SCRIPT_DIR/cloudflared.log" "$SCRIPT_DIR/tunnel_url.txt"
if [[ "${TUNNEL_MODE:-}" == "tailscale" ]]; then
  echo "OK: Using Tailscale Funnel (managed by tailscaled)."
elif [[ -n "${CLOUDFLARE_TUNNEL_TOKEN:-}" ]]; then
  setsid nohup "$BIN_DIR/cloudflared" tunnel --no-autoupdate run --token "$CLOUDFLARE_TUNNEL_TOKEN" \
    >"$SCRIPT_DIR/cloudflared.log" 2>&1 </dev/null &
  echo $! > "$SCRIPT_DIR/cloudflared.pid"
  OK=0
  for _ in $(seq 1 30); do
    if [[ -f "$SCRIPT_DIR/cloudflared.log" ]] && grep -q "Registered tunnel connection" "$SCRIPT_DIR/cloudflared.log"; then
      OK=1
      break
    fi
    sleep 0.5
  done
  if [[ "$OK" -eq 1 ]]; then
    echo "OK: Named Cloudflare Tunnel connected."
  else
    echo "WARN: Named Cloudflare Tunnel started, still waiting for registration. Check $SCRIPT_DIR/cloudflared.log" >&2
  fi
else
  setsid nohup "$BIN_DIR/cloudflared" tunnel --no-autoupdate --url "http://127.0.0.1:${PORT}" \
    >"$SCRIPT_DIR/cloudflared.log" 2>&1 </dev/null &
  echo $! > "$SCRIPT_DIR/cloudflared.pid"

  URL=""
  for _ in $(seq 1 40); do
    if [[ -f "$SCRIPT_DIR/cloudflared.log" ]]; then
      URL="$(grep -Eo 'https://[a-zA-Z0-9.-]+\.trycloudflare\.com' "$SCRIPT_DIR/cloudflared.log" | head -n 1 || true)"
      if [[ -n "$URL" ]]; then
        break
      fi
    fi
    sleep 0.5
  done
  if [[ -n "$URL" ]]; then
    echo "$URL" > "$SCRIPT_DIR/tunnel_url.txt"
    echo "TUNNEL_URL=$URL"
  else
    echo "WARN: Timed out waiting for trycloudflare.com URL. Check $SCRIPT_DIR/cloudflared.log" >&2
  fi
fi

"$SCRIPT_DIR/show_url.sh"
