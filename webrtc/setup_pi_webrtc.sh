#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN_DIR="$SCRIPT_DIR/bin"
mkdir -p "$BIN_DIR"

chmod +x "$SCRIPT_DIR"/*.sh

echo "[1/4] Compiling fsc_owsp_feed (shared core -> FLV stdout)..."
g++ -O2 -std=c++17 -Wall -Wextra \
  -I"$ROOT_DIR/core" \
  "$SCRIPT_DIR/fsc_owsp_feed.cpp" \
  "$ROOT_DIR/core/freespotcam_core.cpp" \
  -lcurl -lpthread \
  -o "$SCRIPT_DIR/fsc_owsp_feed"
chmod 755 "$SCRIPT_DIR/fsc_owsp_feed"

ARCH="$(uname -m)"
if [[ "$ARCH" != "aarch64" && "$ARCH" != "arm64" ]]; then
  echo "WARN: Detected arch=$ARCH (scripts default to linux-arm64)." >&2
fi

if [[ ! -x "$BIN_DIR/go2rtc" ]]; then
  echo "[2/4] Downloading go2rtc_linux_arm64..."
  curl -fSL "https://github.com/AlexxIT/go2rtc/releases/latest/download/go2rtc_linux_arm64" -o "$BIN_DIR/go2rtc"
  chmod 755 "$BIN_DIR/go2rtc"
else
  echo "[2/4] go2rtc already present."
fi

if [[ ! -x "$BIN_DIR/cloudflared" ]]; then
  echo "[3/4] Downloading cloudflared-linux-arm64..."
  curl -fSL "https://github.com/cloudflare/cloudflared/releases/latest/download/cloudflared-linux-arm64" -o "$BIN_DIR/cloudflared"
  chmod 755 "$BIN_DIR/cloudflared"
else
  echo "[3/4] cloudflared already present."
fi

echo "[4/4] Checking web login credentials..."
if [[ -f "$SCRIPT_DIR/web_auth.json" ]]; then
  echo "  web_auth.json already exists (keeping current password)."
elif [[ -n "${FSC_WEB_PASSWORD:-}" ]]; then
  python3 "$SCRIPT_DIR/fsc_web_gateway.py" \
    --config "$ROOT_DIR/config.json" \
    --cloud-auth "$ROOT_DIR/cloud_auth.json" \
    --auth-file "$SCRIPT_DIR/web_auth.json" \
    --set-password "$FSC_WEB_PASSWORD"
else
  echo "  Will auto-generate and print initial password on first start_webrtc.sh run."
fi
echo "OK: Setup complete."
"$BIN_DIR/cloudflared" --version
"$BIN_DIR/go2rtc" --version 2>&1 | head -n 1 || true
