#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN_DIR="$SCRIPT_DIR/bin"
mkdir -p "$BIN_DIR"

chmod +x "$SCRIPT_DIR"/*.sh
mkdir -p "$SCRIPT_DIR/music"

echo "[1/5] Compiling fsc_owsp_feed (shared core + AEC3 -> FLV stdout)..."
AEC_CFLAGS="$(pkg-config --cflags webrtc-audio-processing-1)"
AEC_LIBS="$(pkg-config --libs webrtc-audio-processing-1)"
g++ -O2 -std=c++17 -Wall -Wextra -DFSC_ENABLE_AEC=1 \
  -I"$ROOT_DIR/core" $AEC_CFLAGS \
  "$SCRIPT_DIR/fsc_owsp_feed.cpp" \
  "$ROOT_DIR/core/freespotcam_core.cpp" \
  "$ROOT_DIR/core/fsc_aec.cpp" \
  $AEC_LIBS -lcurl -lpthread \
  -o "$SCRIPT_DIR/fsc_owsp_feed"
chmod 755 "$SCRIPT_DIR/fsc_owsp_feed"

echo "[2/5] Compiling fsc_talkback (shared core -> OWSP speaker uplink)..."
g++ -O2 -std=c++17 -Wall -Wextra \
  -I"$ROOT_DIR/core" \
  "$SCRIPT_DIR/fsc_talkback.cpp" \
  "$ROOT_DIR/core/freespotcam_core.cpp" \
  -lcurl -lpthread \
  -o "$SCRIPT_DIR/fsc_talkback"
chmod 755 "$SCRIPT_DIR/fsc_talkback"

ARCH="$(uname -m)"
if [[ "$ARCH" != "aarch64" && "$ARCH" != "arm64" ]]; then
  echo "WARN: Detected arch=$ARCH (scripts default to linux-arm64)." >&2
fi

if [[ ! -x "$BIN_DIR/go2rtc" ]]; then
  echo "[3/5] Downloading go2rtc_linux_arm64..."
  curl -fSL "https://github.com/AlexxIT/go2rtc/releases/latest/download/go2rtc_linux_arm64" -o "$BIN_DIR/go2rtc"
  chmod 755 "$BIN_DIR/go2rtc"
else
  echo "[3/5] go2rtc already present."
fi

TUNNEL_MODE=""
if [[ -f "$SCRIPT_DIR/tunnel.env" ]]; then
  TUNNEL_MODE="$(grep -E '^TUNNEL_MODE=' "$SCRIPT_DIR/tunnel.env" | head -n 1 | cut -d= -f2- | tr -d '"' | tr -d "'" || true)"
fi

if [[ "$TUNNEL_MODE" == "tailscale" ]]; then
  echo "[4/5] Using Tailscale Funnel (skipping cloudflared download)."
elif [[ ! -x "$BIN_DIR/cloudflared" ]]; then
  echo "[4/5] Downloading cloudflared-linux-arm64..."
  curl -fSL "https://github.com/cloudflare/cloudflared/releases/latest/download/cloudflared-linux-arm64" -o "$BIN_DIR/cloudflared"
  chmod 755 "$BIN_DIR/cloudflared"
else
  echo "[4/5] cloudflared already present."
fi

echo "[5/5] Auth mode: Pi touchscreen approval whitelist (webrtc/approved_devices.json)."
echo "OK: Setup complete."
if [[ -x "$BIN_DIR/cloudflared" ]]; then
  "$BIN_DIR/cloudflared" --version
fi
"$BIN_DIR/go2rtc" --version 2>&1 | head -n 1 || true
