#!/usr/bin/env bash
set -euo pipefail

BUNDLE_FFMPEG=0
for arg in "$@"; do
  case "$arg" in
    --bundle-ffmpeg) BUNDLE_FFMPEG=1 ;;
    -h|--help)
      echo "Usage: $0 [--bundle-ffmpeg]"
      echo "  default          Slim AppImage (~2-3 MB) using system FFmpeg (libavcodec/libavutil/libswscale)"
      echo "  --bundle-ffmpeg  Full offline AppImage (~44 MB) bundling system FFmpeg & all codecs"
      exit 0
      ;;
    *)
      echo "Unknown argument: $arg" >&2
      exit 1
      ;;
  esac
done

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$SCRIPT_DIR/build"
APPDIR="$BUILD_DIR/AppDir"
OUT_APPIMAGE="${OUT_APPIMAGE:-$ROOT_DIR/FreeSpotCam-aarch64.AppImage}"
APPIMAGETOOL="$BUILD_DIR/appimagetool-aarch64.AppImage"
APPIMAGETOOL_URL="https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-aarch64.AppImage"

mkdir -p "$BUILD_DIR"

echo "[1/5] Building freespotcam binary..."
make -C "$SCRIPT_DIR"

echo "[2/5] Preparing AppDir structure..."
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/lib"

cp "$SCRIPT_DIR/freespotcam" "$APPDIR/usr/bin/freespotcam"
strip --strip-unneeded "$APPDIR/usr/bin/freespotcam" 2>/dev/null || true
chmod 755 "$APPDIR/usr/bin/freespotcam"

ICON_SRC=""
for cand in "$SCRIPT_DIR/icon.png" "$ROOT_DIR/icon.png" "/home/pi/free-spot-cam/icon.png"; do
  if [[ -f "$cand" ]]; then
    ICON_SRC="$cand"
    break
  fi
done
if [[ -z "$ICON_SRC" ]]; then
  echo "ERROR: icon.png not found" >&2
  exit 1
fi
cp "$ICON_SRC" "$APPDIR/freespotcam.png"
ln -sf freespotcam.png "$APPDIR/.DirIcon"

cat > "$APPDIR/FreeSpotCam.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=FreeSpotCam
Comment=SpotCam Direct LAN Native Player (1080p)
Exec=freespotcam
Icon=freespotcam
Categories=AudioVideo;Video;Player;
Terminal=false
EOF

cat > "$APPDIR/AppRun" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

HERE="$(dirname "$(readlink -f "$0")")"
export APPDIR="${APPDIR:-$HERE}"
export LD_LIBRARY_PATH="${APPDIR}/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

if [[ -z "${SDL_VIDEODRIVER:-}" ]]; then
  UID_NUM="$(id -u)"
  if [[ -n "${WAYLAND_DISPLAY:-}" || -S "/run/user/${UID_NUM}/wayland-0" ]]; then
    export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/${UID_NUM}}"
    export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
    export XDG_SESSION_TYPE="${XDG_SESSION_TYPE:-wayland}"
    export SDL_VIDEODRIVER="wayland"
  fi
fi

BIN="${APPDIR}/usr/bin/freespotcam"

if command -v ldd >/dev/null 2>&1; then
  if MISSING="$(ldd "$BIN" 2>/dev/null | grep 'not found' || true)"; then
    if [[ -n "$MISSING" ]]; then
      echo "FreeSpotCam: Missing system library:" >&2
      echo "$MISSING" >&2
      echo "Hint (Raspberry Pi OS): sudo apt install -y ffmpeg" >&2
      exit 1
    fi
  fi
fi

if [[ $# -eq 0 ]]; then
  # Desktop double-click mode: stop any older instance and launch fullscreen 1080p
  pkill -x freespotcam 2>/dev/null || true
  sleep 0.3
  exec "$BIN" --mode "${SPOTCAM_MODE:-0}" --fullscreen
else
  exec "$BIN" "$@"
fi
EOF
chmod 755 "$APPDIR/AppRun"

MODE_LABEL="slim (system FFmpeg)"
if [[ "$BUNDLE_FFMPEG" -eq 1 ]]; then
  MODE_LABEL="full (bundled FFmpeg)"
fi
echo "[3/5] Bundling non-system shared libraries via readelf BFS [$MODE_LABEL]..."

is_excluded_lib() {
  local name="$1"
  if [[ "$BUNDLE_FFMPEG" -eq 0 ]]; then
    case "$name" in
      libavcodec.so*|libavutil.so*|libswscale.so*|libswresample.so*)
        return 0
        ;;
    esac
  fi
  case "$name" in
    ld-linux*|linux-vdso*|\
    libc.so*|libm.so*|libmvec.so*|libdl.so*|libpthread.so*|librt.so*|libresolv.so*|\
    libstdc++.so*|libgcc_s.so*|libatomic.so*|\
    libdrm.so*|libgbm.so*|libGL*.so*|libEGL*.so*|libGLES*.so*|\
    libwayland-*.so*|libX11*.so*|libxcb*.so*|libXext.so*|libXau.so*|libXdmcp.so*|\
    libasound.so*|libpulse*.so*|\
    libsystemd.so*|libudev.so*|libdbus*.so*|\
    libcap.so*|libselinux.so*|libmount.so*|libblkid.so*|libuuid.so*|libnss*.so*|\
    libz.so*|libexpat.so*|libfontconfig.so*|libfreetype.so*|libharfbuzz.so*|\
    libgmp.so*|libp11-kit.so*|libgpg-error.so*|libcom_err.so*|libkeyutils.so*|\
    libthai.so*|libfribidi.so*|libgraphite2.so*|libdatrie.so*|\
    libssl.so*|libcrypto.so*|libgnutls.so*|libhogweed.so*|libnettle.so*|\
    libtasn1.so*|libunistring.so*)
      return 0
      ;;
  esac
  return 1
}

# Build SONAME -> resolved absolute path lookup from the binary's ldd output
declare -A LIB_MAP=()
while IFS=$'\t' read -r soname lpath; do
  if [[ -n "$soname" && -n "$lpath" && -e "$lpath" ]]; then
    LIB_MAP["$soname"]="$lpath"
  fi
done < <(ldd "$APPDIR/usr/bin/freespotcam" | awk '/=> \//{print $1 "\t" $3}')

resolve_soname() {
  local parent="$1"
  local soname="$2"
  if [[ -n "${LIB_MAP[$soname]:-}" ]]; then
    echo "${LIB_MAP[$soname]}"
    return 0
  fi
  local p
  p="$(ldd "$parent" 2>/dev/null | awk -v s="$soname" '$1 == s && $2 == "=>" && $3 ~ /^\// {print $3; exit}')"
  if [[ -n "$p" && -e "$p" ]]; then
    LIB_MAP["$soname"]="$p"
    echo "$p"
    return 0
  fi
  return 1
}

declare -A VISITED=()
QUEUE=("$APPDIR/usr/bin/freespotcam")
BUNDLED_COUNT=0

while [[ ${#QUEUE[@]} -gt 0 ]]; do
  cur="${QUEUE[0]}"
  QUEUE=("${QUEUE[@]:1}")

  while IFS= read -r needed; do
    [[ -z "$needed" ]] && continue
    if [[ -n "${VISITED[$needed]:-}" ]]; then
      continue
    fi
    VISITED["$needed"]=1

    if is_excluded_lib "$needed"; then
      # Crucially stop traversing excluded system/FFmpeg libraries
      continue
    fi

    if lib_path="$(resolve_soname "$cur" "$needed")"; then
      dest="$APPDIR/usr/lib/$needed"
      if [[ ! -e "$dest" ]]; then
        cp -L "$lib_path" "$dest"
        strip --strip-unneeded "$dest" 2>/dev/null || true
        chmod 755 "$dest"
        BUNDLED_COUNT=$((BUNDLED_COUNT + 1))
        QUEUE+=("$dest")
      fi
    else
      echo "  WARN: could not resolve $needed (from $(basename "$cur"))" >&2
    fi
  done < <(readelf -d "$cur" 2>/dev/null | awk -F'[][]' '/\(NEEDED\)/{print $2}')
done

echo "  Bundled $BUNDLED_COUNT shared library file(s):"
ls -lhS "$APPDIR/usr/lib" | tail -n +2 | awk '{print "    " $5 "  " $9}'

echo "[4/5] Checking appimagetool (aarch64 static FUSE3 runtime)..."
if [[ ! -x "$APPIMAGETOOL" ]]; then
  curl -fSL "$APPIMAGETOOL_URL" -o "$APPIMAGETOOL"
  chmod 755 "$APPIMAGETOOL"
fi

echo "[5/5] Packaging $OUT_APPIMAGE..."
rm -f "$OUT_APPIMAGE"
if ! ARCH=aarch64 "$APPIMAGETOOL" --no-appstream "$APPDIR" "$OUT_APPIMAGE"; then
  echo "  Retrying appimagetool with --appimage-extract-and-run..."
  ARCH=aarch64 "$APPIMAGETOOL" --appimage-extract-and-run --no-appstream "$APPDIR" "$OUT_APPIMAGE"
fi
chmod 755 "$OUT_APPIMAGE"

SIZE="$(ls -lh "$OUT_APPIMAGE" | awk '{print $5}')"
echo "OK: Built $OUT_APPIMAGE ($SIZE, $BUNDLED_COUNT bundled libs)"
