#!/usr/bin/env bash
# PurePlayer v2.1.0 - Single-script Linux build
# Configure compiler / dependency paths below if using custom toolchains.
set -euo pipefail

CC="${CC:-gcc}"
PKG_CONFIG="${PKG_CONFIG:-pkg-config}"
DEPS_DIR="${DEPS_DIR:-$PWD/deps}"
OUT_DIR="${OUT_DIR:-$PWD/bin/linux}"
OUT_BIN="${OUT_BIN:-$OUT_DIR/PurePlayer}"

# Optional manual overrides (leave empty to auto-detect via pkg-config / deps/)
FFMPEG_INC="${FFMPEG_INC:-}"
FFMPEG_LIB="${FFMPEG_LIB:-}"
GLFW_INC="${GLFW_INC:-}"
GLFW_LIB="${GLFW_LIB:-}"

MINIAUDIO_URL="https://raw.githubusercontent.com/mackron/miniaudio/0.11.21/miniaudio.h"
GLFW_URL="https://github.com/glfw/glfw/archive/refs/tags/3.4.tar.gz"

# Ensure system pkgconfig dirs remain visible even if a third-party pkg-config (e.g. Linuxbrew) is first in PATH
for _pcdir in /usr/local/lib/pkgconfig /usr/lib/x86_64-linux-gnu/pkgconfig /usr/lib/aarch64-linux-gnu/pkgconfig /usr/lib64/pkgconfig /usr/lib/pkgconfig /usr/share/pkgconfig; do
    if [ -d "$_pcdir" ] && [[ ":${PKG_CONFIG_PATH:-}:" != *":$_pcdir:"* ]]; then
        export PKG_CONFIG_PATH="${PKG_CONFIG_PATH:+${PKG_CONFIG_PATH}:}$_pcdir"
    fi
done

mkdir -p "$DEPS_DIR" "$OUT_DIR"

# 1. Fetch miniaudio.h if missing
if [ ! -f "src/miniaudio.h" ]; then
    echo "[deps] Downloading miniaudio.h..."
    curl -fsSL "$MINIAUDIO_URL" -o "src/miniaudio.h"
fi

# 2. Resolve FFmpeg flags
if [ -n "$FFMPEG_INC" ] && [ -n "$FFMPEG_LIB" ]; then
    FF_CFLAGS="-I$FFMPEG_INC"
    FF_LIBS="-L$FFMPEG_LIB -lavformat -lavcodec -lswscale -lswresample -lavutil"
elif $PKG_CONFIG --exists libavformat libavcodec libswscale libswresample libavutil; then
    FF_CFLAGS="$($PKG_CONFIG --cflags libavformat libavcodec libswscale libswresample libavutil)"
    FF_LIBS="$($PKG_CONFIG --libs libavformat libavcodec libswscale libswresample libavutil)"
else
    echo "ERROR: FFmpeg dev libraries not found. Install libavformat-dev libavcodec-dev libswscale-dev libswresample-dev libavutil-dev or set FFMPEG_INC / FFMPEG_LIB." >&2
    exit 1
fi

# 3. Resolve GLFW 3.4 flags (system pkg-config or local static build)
if [ -n "$GLFW_INC" ] && [ -n "$GLFW_LIB" ]; then
    GL_CFLAGS="-I$GLFW_INC"
    GL_LIBS="-L$GLFW_LIB -lglfw3"
elif $PKG_CONFIG --exists glfw3; then
    GL_CFLAGS="$($PKG_CONFIG --cflags glfw3)"
    GL_LIBS="$($PKG_CONFIG --libs glfw3)"
else
    GLFW_PREFIX="$DEPS_DIR/glfw-3.4-install"
    if [ ! -f "$GLFW_PREFIX/lib/libglfw3.a" ] && [ ! -f "$GLFW_PREFIX/lib64/libglfw3.a" ]; then
        echo "[deps] Building GLFW 3.4 into $DEPS_DIR..."
        if [ ! -d "$DEPS_DIR/glfw-3.4" ]; then
            rm -f "$DEPS_DIR/glfw-3.4.tar.gz"
            curl -fsSL "$GLFW_URL" -o "$DEPS_DIR/glfw-3.4.tar.gz"
            tar -xzf "$DEPS_DIR/glfw-3.4.tar.gz" -C "$DEPS_DIR"
        fi
        GLFW_CMAKE_EXTRA=()
        if $PKG_CONFIG --exists "wayland-client>=0.2.7" "wayland-cursor>=0.2.7" "wayland-egl>=0.2.7" "xkbcommon>=0.5.0"; then
            GLFW_CMAKE_EXTRA+=(-DGLFW_BUILD_WAYLAND=ON)
        else
            echo "[deps] Wayland dev packages not found; configuring GLFW 3.4 for X11 only."
            GLFW_CMAKE_EXTRA+=(-DGLFW_BUILD_WAYLAND=OFF)
        fi
        rm -rf "$DEPS_DIR/glfw-3.4-build"
        if ! cmake -S "$DEPS_DIR/glfw-3.4" -B "$DEPS_DIR/glfw-3.4-build" \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$GLFW_PREFIX" \
            -DGLFW_BUILD_EXAMPLES=OFF -DGLFW_BUILD_TESTS=OFF -DGLFW_BUILD_DOCS=OFF \
            "${GLFW_CMAKE_EXTRA[@]}"; then
            echo "ERROR: GLFW CMake failed. On Debian/Ubuntu install X11 dev libs: sudo apt install libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libgl1-mesa-dev" >&2
            exit 1
        fi
        cmake --build "$DEPS_DIR/glfw-3.4-build" -j"$(nproc)"
        cmake --install "$DEPS_DIR/glfw-3.4-build"
    fi
    GL_CFLAGS="-I$GLFW_PREFIX/include"
    if [ -f "$GLFW_PREFIX/lib64/libglfw3.a" ]; then
        GL_LIBS="$GLFW_PREFIX/lib64/libglfw3.a"
    else
        GL_LIBS="$GLFW_PREFIX/lib/libglfw3.a"
    fi
fi

# 4. Compile single identical C codebase
CORE_SRCS=(
    src/ff.c
    src/gl_render.c
    src/ui_core.c
    src/ui_draw.c
    src/plat.c
    src/db.c
)
PLUGIN_SRCS=(
    src/plugin_loader.c
)
PLUGINS=(
    torrent
)

echo "[build] Compiling $OUT_BIN with $CC..."
$CC -O2 -Wall -Wextra -std=c11 -D_GNU_SOURCE \
    -Isrc $FF_CFLAGS $GL_CFLAGS \
    "${CORE_SRCS[@]}" "${PLUGIN_SRCS[@]}" \
    -o "$OUT_BIN" \
    $FF_LIBS $GL_LIBS -lGL -lpthread -ldl -lm

echo "[done] Built $OUT_BIN"

for plug in "${PLUGINS[@]}"; do
    if [ -f "plugins/$plug/build_plugin_linux.sh" ]; then
        echo "[plugin] Building $plug..."
        bash "plugins/$plug/build_plugin_linux.sh" || echo "[warn] Plugin '$plug' build skipped/failed"
    fi
done
