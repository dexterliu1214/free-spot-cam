#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$SCRIPT_DIR/build"
STAGE_DIR="$BUILD_DIR/deb-root"
SHLIBS_DIR="$BUILD_DIR/shlibs-tmp"

APP_VER="${FSC_APP_VERSION:-$(cat "$ROOT_DIR/VERSION" 2>/dev/null || echo 2.0.0)}"
APP_VER="$(echo "$APP_VER" | tr -d '[:space:]')"
APP_VER="${APP_VER#v}"

ARCH="$(dpkg --print-architecture 2>/dev/null || echo arm64)"
OUT_DEB="${OUT_DEB:-$ROOT_DIR/freespotcam_${ARCH}.deb}"

echo "[1/4] Building freespotcam binary (v${APP_VER}, ${ARCH})..."
make -C "$SCRIPT_DIR" FSC_APP_VERSION="$APP_VER"

echo "[2/4] Staging Debian package tree..."
rm -rf "$STAGE_DIR" "$SHLIBS_DIR"
mkdir -p \
  "$STAGE_DIR/DEBIAN" \
  "$STAGE_DIR/usr/bin" \
  "$STAGE_DIR/usr/share/applications" \
  "$STAGE_DIR/usr/share/icons/hicolor/256x256/apps" \
  "$STAGE_DIR/usr/share/pixmaps"

cp "$SCRIPT_DIR/freespotcam" "$STAGE_DIR/usr/bin/freespotcam"
strip --strip-unneeded "$STAGE_DIR/usr/bin/freespotcam" 2>/dev/null || true
chmod 0755 "$STAGE_DIR/usr/bin/freespotcam"

cat > "$STAGE_DIR/usr/bin/freespotcam-launch" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

if [[ -z "${SDL_VIDEODRIVER:-}" ]]; then
  UID_NUM="$(id -u)"
  if [[ -n "${WAYLAND_DISPLAY:-}" || -S "/run/user/${UID_NUM}/wayland-0" ]]; then
    export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/${UID_NUM}}"
    export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
    export XDG_SESSION_TYPE="${XDG_SESSION_TYPE:-wayland}"
    export DISPLAY="${DISPLAY:-:0}"
    export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/${UID_NUM}/bus}"
    export SDL_VIDEODRIVER="wayland"
  fi
fi

# Stop any older instance so touchscreen double-click never spawns duplicates
pkill -x freespotcam 2>/dev/null || true
sleep 0.3
exec /usr/bin/freespotcam --mode "${SPOTCAM_MODE:-0}" --fullscreen "$@"
EOF
chmod 0755 "$STAGE_DIR/usr/bin/freespotcam-launch"

ICON_SRC=""
for cand in "$SCRIPT_DIR/icon.png" "$ROOT_DIR/icon.png"; do
  if [[ -f "$cand" ]]; then
    ICON_SRC="$cand"
    break
  fi
done
if [[ -n "$ICON_SRC" ]]; then
  cp "$ICON_SRC" "$STAGE_DIR/usr/share/icons/hicolor/256x256/apps/freespotcam.png"
  cp "$ICON_SRC" "$STAGE_DIR/usr/share/pixmaps/freespotcam.png"
  chmod 0644 "$STAGE_DIR/usr/share/icons/hicolor/256x256/apps/freespotcam.png" "$STAGE_DIR/usr/share/pixmaps/freespotcam.png"
fi

cat > "$STAGE_DIR/usr/share/applications/freespotcam.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=FreeSpotCam
Comment=SpotCam Direct LAN Native Player (1080p)
Exec=/usr/bin/freespotcam-launch
Icon=freespotcam
Categories=AudioVideo;Video;Player;
Terminal=false
StartupNotify=false
EOF
chmod 0644 "$STAGE_DIR/usr/share/applications/freespotcam.desktop"

echo "[3/4] Computing package dependencies..."
DEPENDS="libsdl2-2.0-0, libavcodec61 | libavcodec60 | libavcodec59, libavutil59 | libavutil58 | libavutil57, libswscale8 | libswscale7 | libswscale6, libcurl4t64 | libcurl4"
if command -v dpkg-shlibdeps >/dev/null 2>&1; then
  mkdir -p "$SHLIBS_DIR/debian"
  cat > "$SHLIBS_DIR/debian/control" <<'EOF'
Source: freespotcam

Package: freespotcam
Architecture: any
EOF
  if (cd "$SHLIBS_DIR" && dpkg-shlibdeps -O "$STAGE_DIR/usr/bin/freespotcam" > "$SHLIBS_DIR/substvars" 2>/dev/null); then
    COMPUTED="$(grep '^shlibs:Depends=' "$SHLIBS_DIR/substvars" | sed 's/^shlibs:Depends=//' || true)"
    if [[ -n "$COMPUTED" ]]; then
      DEPENDS="$COMPUTED"
    fi
  fi
fi

INSTALLED_SIZE="$(du -sk "$STAGE_DIR" | awk '{print $1}')"

cat > "$STAGE_DIR/DEBIAN/control" <<EOF
Package: freespotcam
Version: ${APP_VER}
Architecture: ${ARCH}
Maintainer: FreeSpotCam <noreply@github.com>
Section: video
Priority: optional
Installed-Size: ${INSTALLED_SIZE}
Depends: ${DEPENDS}
Homepage: https://github.com/dexterliu1214/free-spot-cam
Description: Direct LAN native player for SpotCam cameras (1080p)
 FreeSpotCam plays SpotCam streams directly over LAN using SDL2 and FFmpeg
 hardware decoding (h264_v4l2m2m on Raspberry Pi), with touch PTZ controls,
 WebRTC pairing approval, and camera speaker music playback.
EOF

cat > "$STAGE_DIR/DEBIAN/postinst" <<'EOF'
#!/usr/bin/env bash
set -e
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database -q /usr/share/applications || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -q -t -f /usr/share/icons/hicolor || true
fi
exit 0
EOF
chmod 0755 "$STAGE_DIR/DEBIAN/postinst"

echo "[4/4] Building ${OUT_DEB}..."
rm -f "$OUT_DEB"
dpkg-deb --root-owner-group --build "$STAGE_DIR" "$OUT_DEB"
ls -lh "$OUT_DEB"
dpkg-deb --info "$OUT_DEB"
