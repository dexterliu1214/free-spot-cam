#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
WIN_DIR="$ROOT_DIR/windows"
BUILD_DIR="$WIN_DIR/build"
OUT_EXE="$ROOT_DIR/FreeSpotCam.exe"

mkdir -p "$BUILD_DIR"

CXX="${MINGW_CXX:-x86_64-w64-mingw32-g++}"
WINDRES="${MINGW_WINDRES:-x86_64-w64-mingw32-windres}"
OBJDUMP="${MINGW_OBJDUMP:-x86_64-w64-mingw32-objdump}"

echo "[1/3] Compiling resources (icon + DPI manifest)..."
"$WINDRES" -I"$WIN_DIR" "$WIN_DIR/FreeSpotCam.rc" -O coff -o "$BUILD_DIR/FreeSpotCam.res"

VERSION_FILE="$ROOT_DIR/VERSION"
APP_VER="${FSC_APP_VERSION:-$(cat "$VERSION_FILE" 2>/dev/null || echo "2.0.0")}"
APP_VER="${APP_VER#v}"
APP_VER="$(echo "$APP_VER" | tr -d '[:space:]')"
REPO_FLAG=()
if [[ -n "${FSC_GITHUB_REPO:-}" ]]; then
  REPO_FLAG+=("-DFSC_GITHUB_REPO=\"${FSC_GITHUB_REPO}\"")
fi

echo "[2/3] Cross-compiling standalone FreeSpotCam.exe (v${APP_VER})..."
"$CXX" -O2 -s -std=c++17 -Wall -Wextra \
  -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 \
  -DFSC_APP_VERSION="\"${APP_VER}\"" \
  ${REPO_FLAG[@]+"${REPO_FLAG[@]}"} \
  -mwindows -municode -static \
  -I"$ROOT_DIR/core" \
  "$ROOT_DIR/core/freespotcam_core.cpp" \
  "$WIN_DIR/FreeSpotCamWin.cpp" \
  "$BUILD_DIR/FreeSpotCam.res" \
  -o "$OUT_EXE" \
  -lws2_32 -liphlpapi -lwinhttp -lwinmm -lmfplat -lmfuuid -lole32 \
  -ld2d1 -ldwrite -ldwmapi -lcomctl32 -lshell32 -lgdi32 -luser32

echo "[3/3] Auditing DLL imports (must contain ONLY built-in Windows OS DLLs)..."
DLLS="$("$OBJDUMP" -p "$OUT_EXE" | awk '/DLL Name:/{print $3}')"
echo "$DLLS" | sed 's/^/  - /'

BAD="$(echo "$DLLS" | grep -iE 'libstdc|libgcc|libwinpthread|libcurl|msvcrt\.dll\.|cygwin|msys' || true)"
if [[ -n "$BAD" ]]; then
  echo "ERROR: Non-Windows runtime DLL(s) detected:" >&2
  echo "$BAD" >&2
  exit 1
fi

SIZE="$(ls -lh "$OUT_EXE" | awk '{print $5}')"
echo "OK: Built standalone single-file $OUT_EXE ($SIZE)"
