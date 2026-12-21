#!/usr/bin/env bash
# Build NxEmu and pack it as a single AppImage.
# Usage: src/script/build-appimage.sh [--skip-build]
# --skip-build packages the existing output without configuring or compiling.
# Output: build/appimage/NxEmu-<arch>.AppImage

set -euo pipefail

skip_build=false
case "${1:-}" in
    --skip-build) skip_build=true; shift ;;
esac
if [[ $# -ne 0 ]]; then
    echo "Usage: $0 [--skip-build]" >&2
    exit 1
fi

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build_type="${CMAKE_BUILD_TYPE:-Release}"
build_dir="${BUILD_DIR:-"$root/build/appimage-build"}"
work_dir="${APPIMAGE_WORK:-"$root/build/appimage"}"
appdir="$work_dir/AppDir"
tools="$work_dir/tools"
meta="$work_dir/meta"

case "$(uname -m)" in
    x86_64)
        arch="x86_64"
        platform="x64"
        ;;
    aarch64 | arm64)
        arch="aarch64"
        platform="arm64"
        ;;
    *)
        echo "Unsupported machine: $(uname -m)" >&2
        exit 1
        ;;
esac

out="$work_dir/NxEmu-${arch}.AppImage"

need() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "Missing required tool: $1" >&2
        exit 1
    fi
}

need curl

if ! $skip_build; then
    need cmake
    need ninja
    need pkg-config
    if ! pkg-config --exists wayland-client wayland-egl wayland-cursor egl xkbcommon x11 xext xcursor xi xfixes xrandr xscrnsaver xtst dbus-1; then
        echo "Missing build packages: wayland-client, wayland-egl, wayland-cursor, egl, xkbcommon, x11 (xext, xcursor, xi, xfixes, xrandr, xscrnsaver, xtst) and dbus-1 development files." >&2
        exit 1
    fi
    jobs="${NXEMU_BUILD_JOBS:-2}"
    case "$jobs" in
        ''|0|*[!0-9]*) echo "NXEMU_BUILD_JOBS must be a positive integer" >&2; exit 1 ;;
    esac
    echo "Configuring ${build_type} (${arch})"
    cmake -S "$root" -B "$build_dir" -G Ninja \
        -DCMAKE_BUILD_TYPE="$build_type"
    echo "Building"
    cmake --build "$build_dir" --target nxemu --parallel "$jobs"
fi

exe="$root/bin/${platform}/${build_type}/nxemu"
if [[ ! -x "$exe" ]]; then
    echo "Built executable not found: $exe" >&2
    exit 1
fi
runtime_dir="$(dirname "$exe")"
if [[ ! -s "$runtime_dir/nxemu.lang" || ! -f "$runtime_dir/ui/main_window.rml" ]]; then
    echo "Built interface pack or assets not found in: $runtime_dir" >&2
    exit 1
fi

install_module() {
    local dir_name="$1"
    local file_name="$2"
    local src="$root/bin/${platform}/${build_type}/modules/${dir_name}/${file_name}"
    local dest="$appdir/usr/bin/modules/${dir_name}"
    if [[ ! -f "$src" ]]; then
        echo "Built module not found: $src" >&2
        exit 1
    fi
    mkdir -p "$dest"
    cp -L "$src" "$dest/${file_name}"
    chmod 755 "$dest/${file_name}"
}

fetch_tool() {
    local url="$1"
    local dest="$2"
    if [[ -x "$dest" ]]; then
        return
    fi
    mkdir -p "$(dirname "$dest")"
    echo "Downloading $(basename "$dest")"
    # GitHub's release asset endpoint can temporarily return 5xx responses.
    curl -fL --retry 6 --retry-max-time 120 -o "${dest}.partial" "$url"
    mv "${dest}.partial" "$dest"
    chmod +x "$dest"
}

fetch_tool \
    "https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-${arch}.AppImage" \
    "$tools/linuxdeploy.AppImage"
fetch_tool \
    "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-${arch}.AppImage" \
    "$tools/appimagetool.AppImage"

mkdir -p "$meta"
cp "$root/src/nxemu/linux/io.github.N3xoX1.nxemu.desktop" "$meta/"
cp "$root/src/nxemu/ui/assets/images/window-icon.png" "$meta/io.github.N3xoX1.nxemu.png"

rm -rf "$appdir"
mkdir -p "$appdir"

export APPIMAGE_EXTRACT_AND_RUN=1
export ARCH="$arch"

echo "Collecting libraries"
# OpenGL, EGL, GLES, Vulkan and VA-API stay on the system so the AppImage uses the host GPU driver.
# A bundled libva older than the host's VA-API driver cannot load it.
"$tools/linuxdeploy.AppImage" --appdir "$appdir" \
    --executable "$exe" \
    --desktop-file "$meta/io.github.N3xoX1.nxemu.desktop" \
    --icon-file "$meta/io.github.N3xoX1.nxemu.png" \
    --exclude-library 'libGL.so*' \
    --exclude-library 'libGLESv2.so*' \
    --exclude-library 'libEGL.so*' \
    --exclude-library 'libGLdispatch.so*' \
    --exclude-library 'libvulkan.so*' \
    --exclude-library 'libva.so*' \
    --exclude-library 'libva-drm.so*'

# Modules load from ./modules/<name>/ next to the executable, and the
# interface's files from ./ui/. user/ is omitted so data goes to XDG dirs
# instead of the read-only AppImage mount.
install_module loader libnxemu-loader.so
install_module cpu libnxemu-cpu.so
install_module video libnxemu-video.so
install_module operating_system libnxemu-os.so
install_module input libnxemu-input.so
install_module audio libnxemu-audio.so
rm -rf "$appdir/usr/bin/ui" "$appdir/usr/bin/user"
cp "$runtime_dir/nxemu.lang" "$appdir/usr/bin/nxemu.lang"
cp "$root/config/game_defaults.json" "$appdir/usr/bin/game_defaults.json"
cp -a "$runtime_dir/ui" "$appdir/usr/bin/ui"
# The mods that ship with NxEmu: the game folders of external/nxemu-switch-mods, with their licenses.
rm -rf "$appdir/usr/bin/mods"
mkdir -p "$appdir/usr/bin/mods"
for game in "$root/external/nxemu-switch-mods"/*\]; do
    [[ -d "$game" ]] && cp -a "$game" "$appdir/usr/bin/mods/"
done

# Deploy dependencies of the files that stay beside the executable, and point
# their runpath at usr/lib. linuxdeploy does not copy those files again.
"$tools/linuxdeploy.AppImage" --appdir "$appdir" \
    --deploy-deps-only "$appdir/usr/bin/modules/loader/libnxemu-loader.so" \
    --deploy-deps-only "$appdir/usr/bin/modules/cpu/libnxemu-cpu.so" \
    --deploy-deps-only "$appdir/usr/bin/modules/video/libnxemu-video.so" \
    --deploy-deps-only "$appdir/usr/bin/modules/operating_system/libnxemu-os.so" \
    --deploy-deps-only "$appdir/usr/bin/modules/input/libnxemu-input.so" \
    --deploy-deps-only "$appdir/usr/bin/modules/audio/libnxemu-audio.so" \
    --exclude-library 'libGL.so*' \
    --exclude-library 'libGLESv2.so*' \
    --exclude-library 'libEGL.so*' \
    --exclude-library 'libGLdispatch.so*' \
    --exclude-library 'libvulkan.so*' \
    --exclude-library 'libva.so*' \
    --exclude-library 'libva-drm.so*'

echo "Packing $out"
"$tools/appimagetool.AppImage" "$appdir" "$out"
chmod +x "$out"

echo "AppImage ready: $out"
if [[ ! -e /usr/lib/libfuse.so.2 && ! -e /lib/libfuse.so.2 ]]; then
    echo "This machine has no libfuse.so.2. Run it with:"
    echo "  APPIMAGE_EXTRACT_AND_RUN=1 $out"
fi
