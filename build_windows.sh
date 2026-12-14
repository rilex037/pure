#!/usr/bin/env bash
# PurePlayer v2.1.0 - Single-script Windows (MinGW-w64) build
set -euo pipefail

# Set your MinGW-w64 root folder (Windows or Unix path format):
MINGW_DIR='D:\Home\Projects\winlibs\mingw64'

if [ -n "${MINGW_DIR:-}" ]; then
    MINGW_CLEAN="${MINGW_DIR%\"}"
    MINGW_CLEAN="${MINGW_CLEAN#\"}"
    if command -v cygpath >/dev/null 2>&1; then
        MINGW_CLEAN="$(cygpath -u "$MINGW_CLEAN")"
    fi
    export PATH="$MINGW_CLEAN/bin:$PATH"
fi

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        CC="${CC:-gcc}"
        WINDRES="${WINDRES:-windres}"
        ;;
    *)
        CC="${CC:-x86_64-w64-mingw32-gcc}"
        WINDRES="${WINDRES:-x86_64-w64-mingw32-windres}"
        ;;
esac

DEPS_DIR="${DEPS_DIR:-$PWD/deps_win}"
FFMPEG_DIR="${FFMPEG_DIR:-$DEPS_DIR/ffmpeg}"
GLFW_DIR="${GLFW_DIR:-$DEPS_DIR/glfw}"
OUT_DIR="${OUT_DIR:-$PWD/bin/windows}"
OUT_EXE="${OUT_EXE:-PurePlayer.exe}"

MINIAUDIO_URL="https://raw.githubusercontent.com/mackron/miniaudio/0.11.21/miniaudio.h"
GLFW_WIN_URL="https://github.com/glfw/glfw/releases/download/3.4/glfw-3.4.bin.WIN64.zip"
FFMPEG_WIN_URL="https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-lgpl-shared.zip"

extract_zip() {
    if command -v unzip >/dev/null 2>&1; then
        unzip -q -o "$1" -d "$2"
    elif command -v tar >/dev/null 2>&1; then
        tar -xf "$1" -C "$2"
    else
        powershell.exe -NoProfile -Command "Expand-Archive -Force '$1' '$2'"
    fi
}

mkdir -p "$DEPS_DIR" "$OUT_DIR"

# 1. Fetch miniaudio.h if missing
if [ ! -f "src/miniaudio.h" ]; then
    echo "[deps] Downloading miniaudio.h..."
    curl -fsSL "$MINIAUDIO_URL" -o "src/miniaudio.h"
fi

# 2. Fetch GLFW 3.4 Win64 binaries if missing
if [ ! -d "$GLFW_DIR/include/GLFW" ]; then
    echo "[deps] Downloading GLFW 3.4 Win64..."
    curl -fsSL "$GLFW_WIN_URL" -o "$DEPS_DIR/glfw-win64.zip"
    extract_zip "$DEPS_DIR/glfw-win64.zip" "$DEPS_DIR"
    rm -rf "$GLFW_DIR"
    mv "$DEPS_DIR/glfw-3.4.bin.WIN64" "$GLFW_DIR"
fi

# 3. Fetch FFmpeg Win64 shared dev package if missing
if [ ! -d "$FFMPEG_DIR/include/libavformat" ]; then
    echo "[deps] Downloading FFmpeg Win64 shared..."
    curl -fsSL "$FFMPEG_WIN_URL" -o "$DEPS_DIR/ffmpeg-win64.zip"
    extract_zip "$DEPS_DIR/ffmpeg-win64.zip" "$DEPS_DIR"
    rm -rf "$FFMPEG_DIR"
    mv "$DEPS_DIR"/ffmpeg-master-latest-win64-* "$FFMPEG_DIR"
fi

# 4. Compile Windows resources (app icons)
echo "[build] Compiling resources with $WINDRES..."
$WINDRES assets/app.rc -O coff -o "$DEPS_DIR/app_res.o"

# 5. Compile single identical C codebase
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

echo "[build] Compiling $OUT_DIR/$OUT_EXE with $CC..."
$CC -O2 -Wall -Wextra -std=c11 -mwindows -DUNICODE -D_UNICODE \
    -Isrc -I"$GLFW_DIR/include" -I"$FFMPEG_DIR/include" \
    "${CORE_SRCS[@]}" "${PLUGIN_SRCS[@]}" \
    "$DEPS_DIR/app_res.o" \
    -o "$OUT_DIR/$OUT_EXE" \
    -L"$GLFW_DIR/lib-mingw-w64" -lglfw3 \
    -L"$FFMPEG_DIR/lib" -lavformat -lavcodec -lswscale -lswresample -lavutil \
    -lopengl32 -lgdi32 -luser32 -lcomdlg32 -lole32 -luuid -lwinmm -lm

# 6. Copy runtime FFmpeg DLLs alongside executable
cp -f "$FFMPEG_DIR"/bin/*.dll "$OUT_DIR/"

echo "[done] Built $OUT_DIR/$OUT_EXE"

for plug in "${PLUGINS[@]}"; do
    if [ -f "plugins/$plug/build_plugin_windows.sh" ]; then
        echo "[plugin] Building $plug..."
        bash "plugins/$plug/build_plugin_windows.sh" || echo "[warn] Plugin '$plug' build skipped/failed"
    fi
done
