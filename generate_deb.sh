#!/usr/bin/env bash
# Build a self-contained Debian/Ubuntu (.deb) installer package for NaikAVPlayer.
#
# Linux-only packaging script — does not touch or depend on any Windows files.
#
# Usage:
#   ./generate_deb.sh [options]
#
# Options:
#   --build-dir <dir>    CMake build directory (default: build-deb)
#   --output-dir <dir>   Output directory for .deb (default: dist/linux)
#   --skip-build         Skip CMake configure/build and package existing --build-dir
#   -h, --help           Show this help text

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${REPO_ROOT}/build-deb"
OUTPUT_DIR="${REPO_ROOT}/dist/linux"
SKIP_BUILD=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir)
            BUILD_DIR="$2"
            shift 2
            ;;
        --output-dir)
            OUTPUT_DIR="$2"
            shift 2
            ;;
        --skip-build)
            SKIP_BUILD=1
            shift
            ;;
        -h|--help)
            sed -n '2,13p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "Error: Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

for cmd in cmake dpkg-deb dpkg readelf ldd sha256sum; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "Error: Required tool '$cmd' not found. Install dpkg/binutils/cmake first." >&2
        exit 1
    fi
done

# Read version directly from CMakeLists.txt project() declaration.
APP_VERSION="$(sed -nE 's/^project\(NaikAVPlayer VERSION ([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' "${REPO_ROOT}/CMakeLists.txt" | head -n1)"
if [[ -z "${APP_VERSION}" ]]; then
    APP_VERSION="1.0.0"
fi
ARCH="$(dpkg --print-architecture)"
PKG_NAME="naikavplayer"
DEB_BASENAME="${PKG_NAME}_${APP_VERSION}_${ARCH}.deb"
DEB_PATH="${OUTPUT_DIR}/${DEB_BASENAME}"
INSTALL_OPT="/opt/${PKG_NAME}"

echo "=== NaikAVPlayer Linux .deb Builder ==="
echo "Version:      ${APP_VERSION}"
echo "Architecture: ${ARCH}"
echo "Build dir:    ${BUILD_DIR}"
echo "Output:       ${DEB_PATH}"

if [[ "${SKIP_BUILD}" -eq 0 ]]; then
    GENERATOR_ARGS=()
    if command -v ninja >/dev/null 2>&1; then
        GENERATOR_ARGS=(-G Ninja)
    fi

    echo "[1/5] Configuring CMake (Release, Linux)..."
    cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" \
        "${GENERATOR_ARGS[@]}" \
        -DPLATFORM=LINUX \
        -DCMAKE_BUILD_TYPE=Release \
        -DTREAT_WARNINGS_AS_ERRORS=ON \
        -DENABLE_COVERAGE=OFF

    echo "[2/5] Building NaikAVPlayer (Release)..."
    cmake --build "${BUILD_DIR}" --target NaikAVPlayer --parallel
else
    echo "[1-2/5] Skipping build (--skip-build)."
fi

BIN_SRC="${BUILD_DIR}/NaikAVPlayer"
if [[ ! -x "${BIN_SRC}" ]]; then
    echo "Error: Executable not found at ${BIN_SRC}" >&2
    exit 1
fi

STAGE_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/naikavplayer-deb.XXXXXX")"
chmod 0755 "${STAGE_ROOT}"
cleanup() {
    rm -rf "${STAGE_ROOT}"
}
trap cleanup EXIT

echo "[3/5] Staging package tree..."
# Use CMake install so INSTALL_RPATH ($ORIGIN/lib) replaces BUILD_RPATH cleanly.
STAGE_INSTALL="${STAGE_ROOT}/cmake-install"
DESTDIR="${STAGE_INSTALL}" cmake --install "${BUILD_DIR}" --prefix /usr/local

OPT_DIR="${STAGE_ROOT}${INSTALL_OPT}"
mkdir -p \
    "${OPT_DIR}/lib" \
    "${OPT_DIR}/assets/fonts" \
    "${STAGE_ROOT}/usr/bin" \
    "${STAGE_ROOT}/usr/share/applications" \
    "${STAGE_ROOT}/usr/share/icons/hicolor/256x256/apps" \
    "${STAGE_ROOT}/usr/share/doc/${PKG_NAME}/licenses" \
    "${STAGE_ROOT}/DEBIAN"

# Main executable (already RPATH-rewritten to $ORIGIN/lib by cmake --install)
install -m 0755 "${STAGE_INSTALL}/usr/local/bin/NaikAVPlayer" "${OPT_DIR}/NaikAVPlayer"

# Strip debug symbols if strip is present (keeps package lean without altering behavior)
if command -v strip >/dev/null 2>&1; then
    strip --strip-unneeded "${OPT_DIR}/NaikAVPlayer" 2>/dev/null || true
fi

# Copy runtime shared libraries preserving symlinks (avoid duplicate copies)
if [[ -d "${STAGE_INSTALL}/usr/local/bin/lib" ]]; then
    # Copy real versioned .so files and their SONAME symlinks, skip bare .so dev links
    cp -a "${STAGE_INSTALL}/usr/local/bin/lib/." "${OPT_DIR}/lib/"
    rm -rf "${OPT_DIR}/lib/pkgconfig"
    find "${OPT_DIR}/lib" -maxdepth 1 -type l -name '*.so' -delete
    # Remove unused libavdevice if present
    rm -f "${OPT_DIR}/lib"/libavdevice.so*
fi

# Runtime assets loaded via SDL_GetBasePath()
install -m 0644 "${REPO_ROOT}/assets/app_icon.bmp" "${OPT_DIR}/assets/app_icon.bmp"
install -m 0644 "${REPO_ROOT}/assets/app_icon.png" "${OPT_DIR}/assets/app_icon.png"
cp -a "${REPO_ROOT}/assets/fonts/." "${OPT_DIR}/assets/fonts/"

# CLI symlink on PATH
ln -s "${INSTALL_OPT}/NaikAVPlayer" "${STAGE_ROOT}/usr/bin/${PKG_NAME}"

# Desktop entry & icon
cat > "${STAGE_ROOT}/usr/share/applications/${PKG_NAME}.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=NaikAVPlayer
Comment=Lightweight C++ media player
Exec=${INSTALL_OPT}/NaikAVPlayer %U
Icon=${PKG_NAME}
Terminal=false
Categories=AudioVideo;Video;Audio;Player;
MimeType=video/mp4;video/x-matroska;video/webm;video/avi;video/quicktime;audio/mpeg;audio/flac;audio/wav;audio/ogg;audio/mp4;
EOF
install -m 0644 "${REPO_ROOT}/assets/app_icon.png" \
    "${STAGE_ROOT}/usr/share/icons/hicolor/256x256/apps/${PKG_NAME}.png"

# Documentation & licenses
install -m 0644 "${REPO_ROOT}/LICENSE" "${STAGE_ROOT}/usr/share/doc/${PKG_NAME}/LICENSE"
install -m 0644 "${REPO_ROOT}/README.md" "${STAGE_ROOT}/usr/share/doc/${PKG_NAME}/README.md"
if [[ -f "${REPO_ROOT}/help.md" ]]; then
    install -m 0644 "${REPO_ROOT}/help.md" "${STAGE_ROOT}/usr/share/doc/${PKG_NAME}/help.md"
fi
if [[ -d "${REPO_ROOT}/licenses" ]]; then
    cp -a "${REPO_ROOT}/licenses/." "${STAGE_ROOT}/usr/share/doc/${PKG_NAME}/licenses/"
fi
if [[ -f "${REPO_ROOT}/thirdparty/ffmpeg/LICENSE.txt" ]]; then
    install -m 0644 "${REPO_ROOT}/thirdparty/ffmpeg/LICENSE.txt" \
        "${STAGE_ROOT}/usr/share/doc/${PKG_NAME}/licenses/FFMPEG_LICENSE.txt"
fi

echo "[4/5] Verifying staged binary RUNPATH & shared library resolution..."
RUNPATH_OUT="$(readelf -d "${OPT_DIR}/NaikAVPlayer" | grep -E 'RPATH|RUNPATH' || true)"
echo "  ${RUNPATH_OUT}"
if echo "${RUNPATH_OUT}" | grep -q "${REPO_ROOT}"; then
    echo "Error: Build tree path leaked into RUNPATH!" >&2
    exit 1
fi
if env -u LD_LIBRARY_PATH ldd "${OPT_DIR}/NaikAVPlayer" | grep -q "not found"; then
    echo "Error: Missing shared libraries in staged binary:" >&2
    env -u LD_LIBRARY_PATH ldd "${OPT_DIR}/NaikAVPlayer" >&2
    exit 1
fi
if env -u LD_LIBRARY_PATH ldd "${OPT_DIR}/NaikAVPlayer" | grep -q "${REPO_ROOT}"; then
    echo "Error: Staged binary still resolves libraries from repo/build tree!" >&2
    env -u LD_LIBRARY_PATH ldd "${OPT_DIR}/NaikAVPlayer" >&2
    exit 1
fi
echo "  OK: all shared libraries resolve cleanly."

INSTALLED_SIZE_KB="$(du -sk "${STAGE_ROOT}" | awk '{print $1}')"
# Exclude staging tmp helper dir from size calculation
CMAKE_INSTALL_KB="$(du -sk "${STAGE_INSTALL}" | awk '{print $1}')"
INSTALLED_SIZE_KB=$((INSTALLED_SIZE_KB - CMAKE_INSTALL_KB))
rm -rf "${STAGE_INSTALL}"

# Runtime dependencies matching Debian/Ubuntu t64 and non-t64 package names.
# On ARM64 Linux where CMake uses system FFmpeg by default, include distro FFmpeg libs.
EXTRA_FFMPEG_DEPENDS=""
if [[ "${ARCH}" == "arm64" ]]; then
    EXTRA_FFMPEG_DEPENDS=", libavcodec62 | libavcodec61 | libavcodec60 | libavcodec59, libavformat62 | libavformat61 | libavformat60 | libavformat59, libavutil60 | libavutil59 | libavutil58 | libavutil57, libswscale9 | libswscale8 | libswscale7 | libswscale6, libswresample6 | libswresample5 | libswresample4, libavfilter11 | libavfilter10 | libavfilter9 | libavfilter8"
fi

cat > "${STAGE_ROOT}/DEBIAN/control" <<EOF
Package: ${PKG_NAME}
Version: ${APP_VERSION}
Section: video
Priority: optional
Architecture: ${ARCH}
Installed-Size: ${INSTALLED_SIZE_KB}
Maintainer: Sanjeev Naik <sanjeevnaik.kumta@gmail.com>
Homepage: https://github.com/sanjeev-naik/NaikAVPlayer
Depends: libc6, libstdc++6, libgcc-s1, libgtk-3-0t64 | libgtk-3-0, libglib2.0-0t64 | libglib2.0-0, libasound2t64 | libasound2, libpulse0, libwayland-client0, libx11-6, libegl1, libgl1${EXTRA_FFMPEG_DEPENDS}
Recommends: libpipewire-0.3-0t64 | libpipewire-0.3-0, intel-media-va-driver, libva2, libva-drm2
Description: Lightweight C++ media player
 NaikAVPlayer is a lightweight cross-platform C++17 media player built on
 FFmpeg, SDL3, and Dear ImGui with hardware decoding support, HDR tone
 mapping, audio DSP, subtitles, and playlist management.
EOF

cat > "${STAGE_ROOT}/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database -q /usr/share/applications || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q -f /usr/share/icons/hicolor || true
fi
exit 0
EOF
chmod 0755 "${STAGE_ROOT}/DEBIAN/postinst"

cat > "${STAGE_ROOT}/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database -q /usr/share/applications || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q -f /usr/share/icons/hicolor || true
fi
exit 0
EOF
chmod 0755 "${STAGE_ROOT}/DEBIAN/postrm"

echo "[5/5] Building Debian package..."
find "${STAGE_ROOT}" -type d -exec chmod 0755 {} +
chmod 0644 "${STAGE_ROOT}/usr/share/applications/${PKG_NAME}.desktop"
mkdir -p "${OUTPUT_DIR}"
rm -f "${DEB_PATH}" "${DEB_PATH}.sha256"
if command -v fakeroot >/dev/null 2>&1; then
    fakeroot dpkg-deb --build --root-owner-group -Zxz "${STAGE_ROOT}" "${DEB_PATH}"
else
    dpkg-deb --build --root-owner-group -Zxz "${STAGE_ROOT}" "${DEB_PATH}"
fi

(cd "${OUTPUT_DIR}" && sha256sum "${DEB_BASENAME}" > "${DEB_BASENAME}.sha256")

echo ""
echo "=== Package Ready ==="
ls -lh "${DEB_PATH}" "${DEB_PATH}.sha256"
echo ""
echo "Install:   sudo apt install ./${DEB_PATH#"${REPO_ROOT}/"}"
echo "           (or: sudo dpkg -i ${DEB_PATH#"${REPO_ROOT}/"})"
echo "Run:       naikavplayer"
echo "Uninstall: sudo apt remove ${PKG_NAME}"
