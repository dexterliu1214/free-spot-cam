#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN_DIR="$SCRIPT_DIR/bin"
mkdir -p "$BIN_DIR"

chmod +x "$SCRIPT_DIR"/*.sh
mkdir -p "$SCRIPT_DIR/music"

echo "[1/6] Compiling fsc_owsp_feed (shared core + AEC3 -> FLV stdout)..."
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

echo "[2/6] Compiling fsc_talkback (shared core -> OWSP speaker uplink)..."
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
  echo "[3/6] Downloading go2rtc_linux_arm64..."
  curl -fSL "https://github.com/AlexxIT/go2rtc/releases/latest/download/go2rtc_linux_arm64" -o "$BIN_DIR/go2rtc"
  chmod 755 "$BIN_DIR/go2rtc"
else
  echo "[3/6] go2rtc already present."
fi

TUNNEL_MODE=""
if [[ -f "$SCRIPT_DIR/tunnel.env" ]]; then
  TUNNEL_MODE="$(grep -E '^TUNNEL_MODE=' "$SCRIPT_DIR/tunnel.env" | head -n 1 | cut -d= -f2- | tr -d '"' | tr -d "'" || true)"
fi

if [[ "$TUNNEL_MODE" == "tailscale" ]]; then
  echo "[4/6] Using Tailscale Funnel (skipping cloudflared download)."
elif [[ ! -x "$BIN_DIR/cloudflared" ]]; then
  echo "[4/6] Downloading cloudflared-linux-arm64..."
  curl -fSL "https://github.com/cloudflare/cloudflared/releases/latest/download/cloudflared-linux-arm64" -o "$BIN_DIR/cloudflared"
  chmod 755 "$BIN_DIR/cloudflared"
else
  echo "[4/6] cloudflared already present."
fi

echo "[5/6] Downloading baby auto-track OpenCV models (if missing)..."
MODELS_DIR="$SCRIPT_DIR/models"
mkdir -p "$MODELS_DIR"
download_model() {
  local fname="$1"
  local url="$2"
  local dest="$MODELS_DIR/$fname"
  if [[ -s "$dest" ]]; then
    echo "  Model already present: $fname"
    return 0
  fi
  if curl -fSL --connect-timeout 10 --max-time 120 "$url" -o "${dest}.tmp"; then
    mv "${dest}.tmp" "$dest"
    echo "  Downloaded: $fname"
  else
    rm -f "${dest}.tmp"
    echo "  WARN: Failed to download $fname (tracking will fallback cleanly)." >&2
  fi
}
download_model "face_detection_yunet_2023mar.onnx" \
  "https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx"
download_model "MobileNetSSD_deploy.prototxt" \
  "https://raw.githubusercontent.com/chuanqi305/MobileNet-SSD/master/deploy.prototxt"
download_model "MobileNetSSD_deploy.caffemodel" \
  "https://github.com/chuanqi305/MobileNet-SSD/raw/master/mobilenet_iter_73000.caffemodel"
if [[ ! -s "$MODELS_DIR/genderage.onnx" ]]; then
  echo "  Downloading InsightFace genderage.onnx (from buffalo_s.zip)..."
  TMP_ZIP="$MODELS_DIR/.buffalo_s.zip.tmp"
  if curl -fSL --connect-timeout 15 --max-time 180 \
    "https://github.com/deepinsight/insightface/releases/download/v0.7/buffalo_s.zip" \
    -o "$TMP_ZIP"; then
    python3 - "$TMP_ZIP" "$MODELS_DIR/genderage.onnx" <<'PY' || echo "  WARN: Failed extracting genderage.onnx." >&2
import os, sys, zipfile
zip_path, out_path = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(zip_path, "r") as zf:
    match = [n for n in zf.namelist() if n.endswith("genderage.onnx")]
    if not match:
        raise FileNotFoundError("genderage.onnx not found in zip")
    tmp_out = out_path + ".tmp"
    with zf.open(match[0]) as src, open(tmp_out, "wb") as dst:
        dst.write(src.read())
    os.replace(tmp_out, out_path)
print("  Extracted:", out_path)
PY
    rm -f "$TMP_ZIP"
  else
    rm -f "$TMP_ZIP"
    echo "  WARN: Failed to download buffalo_s.zip (anti-adult age filter unavailable)." >&2
  fi
else
  echo "  Model already present: genderage.onnx"
fi

echo "[6/6] Auth mode: Pi touchscreen approval whitelist (webrtc/approved_devices.json)."
echo "OK: Setup complete."
if [[ -x "$BIN_DIR/cloudflared" ]]; then
  "$BIN_DIR/cloudflared" --version
fi
"$BIN_DIR/go2rtc" --version 2>&1 | head -n 1 || true
