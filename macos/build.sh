#!/usr/bin/env bash
set -euo pipefail

# Build native FreeSpotCam.app backed by the shared C/C++ core (zero Homebrew dependencies).
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
CORE_DIR="${PROJECT_DIR}/core"
APP_DIR="${PROJECT_DIR}/FreeSpotCam.app"
MACOS_DIR="${APP_DIR}/Contents/MacOS"
RESOURCES_DIR="${APP_DIR}/Contents/Resources"
OUT_BIN="${MACOS_DIR}/FreeSpotCam"
CORE_OBJ="/tmp/freespotcam_core.o"
VERSION_FILE="${PROJECT_DIR}/VERSION"
APP_VER="${FSC_APP_VERSION:-$(cat "$VERSION_FILE" 2>/dev/null || echo "2.0.0")}"
APP_VER="${APP_VER#v}"
APP_VER="$(echo "$APP_VER" | tr -d '[:space:]')"
REPO_FLAG=()
if [[ -n "${FSC_GITHUB_REPO:-}" ]]; then
  REPO_FLAG+=("-DFSC_GITHUB_REPO=\"${FSC_GITHUB_REPO}\"")
fi

mkdir -p "$MACOS_DIR" "$RESOURCES_DIR"

echo "Compiling shared C++ core (arm64, v${APP_VER})..."
clang++ -O2 -std=c++17 -arch arm64 -mmacosx-version-min=13.0 \
  -Wall -Wextra \
  -DFSC_APP_VERSION="\"${APP_VER}\"" \
  ${REPO_FLAG[@]+"${REPO_FLAG[@]}"} \
  -I"${CORE_DIR}" \
  -c "${CORE_DIR}/freespotcam_core.cpp" \
  -o "$CORE_OBJ"

echo "Compiling FreeSpotCam native macOS Swift UI..."
swiftc -O -swift-version 5 \
  -module-cache-path /tmp/swift_module_cache \
  -target arm64-apple-macosx13.0 \
  -import-objc-header "${CORE_DIR}/freespotcam_core.h" \
  "${SCRIPT_DIR}/Sources/CoreBridge.swift" \
  "${SCRIPT_DIR}/Sources/MediaEngine.swift" \
  "${SCRIPT_DIR}/Sources/AppMain.swift" \
  "$CORE_OBJ" \
  -lc++ -lcurl \
  -framework AppKit \
  -framework AVFoundation \
  -framework CoreMedia \
  -framework CoreVideo \
  -framework VideoToolbox \
  -framework CoreImage \
  -framework QuartzCore \
  -o "$OUT_BIN"

rm -f "$CORE_OBJ"
chmod +x "$OUT_BIN"

# Remove obsolete Python wrapper and embedded config inside bundle if present
rm -f "${RESOURCES_DIR}/spotcam_direct.py" "${RESOURCES_DIR}/config.json"

# Copy bundle metadata and icon from repo source (required for clean CI builds)
cp "${SCRIPT_DIR}/Info.plist" "${APP_DIR}/Contents/Info.plist"
cp "${SCRIPT_DIR}/AppIcon.icns" "${RESOURCES_DIR}/AppIcon.icns"

# Sync version into Info.plist
/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString ${APP_VER}" "${APP_DIR}/Contents/Info.plist" 2>/dev/null || true

# Ad-hoc sign the app bundle
codesign --force --deep --sign - "$APP_DIR"
touch "$APP_DIR"

echo "Built: ${APP_DIR}"
