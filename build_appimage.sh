#!/usr/bin/env bash
# PurePlayer v2.1.0 - Zero-sudo, local-deps-only portable Linux AppImage builder
# Downloads/extracts everything into deps/ and outputs bin/linux/PurePlayer-x86_64.AppImage.
set -euo pipefail

CC="${CC:-gcc}"
CXX="${CXX:-g++}"
PKG_CONFIG="${PKG_CONFIG:-pkg-config}"
DEPS_DIR="${DEPS_DIR:-$PWD/deps}"
OUT_DIR="${OUT_DIR:-$PWD/bin/linux}"
APPDIR="${APPDIR:-$DEPS_DIR/PurePlayer.AppDir}"
ARCH="${ARCH:-$(uname -m)}"
OUT_APPIMAGE="${OUT_APPIMAGE:-$OUT_DIR/PurePlayer-$ARCH.AppImage}"

MINIAUDIO_URL="https://raw.githubusercontent.com/mackron/miniaudio/0.11.21/miniaudio.h"
GLFW_URL="https://github.com/glfw/glfw/archive/refs/tags/3.4.tar.gz"
APPIMAGETOOL_URL="https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-$ARCH.AppImage"

mkdir -p "$DEPS_DIR" "$OUT_DIR"

# 1. Fetch miniaudio.h into src/ if missing
if [ ! -f "src/miniaudio.h" ]; then
    echo "[deps] Downloading miniaudio.h..."
    curl -fsSL "$MINIAUDIO_URL" -o "src/miniaudio.h"
fi

# 2. Resolve FFmpeg flags
if $PKG_CONFIG --exists libavformat libavcodec libswscale libswresample libavutil; then
    FF_CFLAGS="$($PKG_CONFIG --cflags libavformat libavcodec libswscale libswresample libavutil)"
    FF_LIBS="$($PKG_CONFIG --libs libavformat libavcodec libswscale libswresample libavutil)"
elif [ -x /usr/bin/pkg-config ] && /usr/bin/pkg-config --exists libavformat libavcodec libswscale libswresample libavutil; then
    FF_CFLAGS="$(/usr/bin/pkg-config --cflags libavformat libavcodec libswscale libswresample libavutil)"
    FF_LIBS="$(/usr/bin/pkg-config --libs libavformat libavcodec libswscale libswresample libavutil)"
else
    echo "ERROR: FFmpeg dev libraries not found via pkg-config." >&2
    exit 1
fi

# 3. Resolve GLFW 3.4 static lib (system or local deps/ build, X11-only if Wayland headers missing)
if $PKG_CONFIG --exists glfw3; then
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
            GLFW_CMAKE_EXTRA+=(-DGLFW_BUILD_WAYLAND=OFF)
        fi
        rm -rf "$DEPS_DIR/glfw-3.4-build"
        cmake -S "$DEPS_DIR/glfw-3.4" -B "$DEPS_DIR/glfw-3.4-build" \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$GLFW_PREFIX" \
            -DGLFW_BUILD_EXAMPLES=OFF -DGLFW_BUILD_TESTS=OFF -DGLFW_BUILD_DOCS=OFF \
            "${GLFW_CMAKE_EXTRA[@]}"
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

# 4. Prepare AppDir layout
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin/plugins" "$APPDIR/usr/lib"

# 5. Compile PurePlayer with RPATH pointing to ../lib
CORE_SRCS=(
    src/ff.c
    src/gl_render.c
    src/ui_core.c
    src/ui_draw.c
    src/plat.c
    src/db.c
    src/plugin_loader.c
)
echo "[build] Compiling AppDir PurePlayer..."
$CC -O2 -Wall -Wextra -Wno-unused-result -std=c11 -D_GNU_SOURCE \
    -Isrc $FF_CFLAGS $GL_CFLAGS \
    "${CORE_SRCS[@]}" \
    -o "$APPDIR/usr/bin/PurePlayer" \
    -Wl,-rpath,'$ORIGIN/../lib' \
    $FF_LIBS $GL_LIBS -lGL -lpthread -ldl -lm

# 6. Build torrent plugin using local deps/lt-root (fetched without sudo/global install)
LT_ROOT="$DEPS_DIR/lt-root"
LT_CFLAGS=""
LT_LIBS=""
LT_LIB_PATH=""

if $PKG_CONFIG --exists libtorrent-rasterbar; then
    LT_CFLAGS="$($PKG_CONFIG --cflags libtorrent-rasterbar)"
    LT_LIBS="$($PKG_CONFIG --libs libtorrent-rasterbar)"
elif [ -x /usr/bin/pkg-config ] && /usr/bin/pkg-config --exists libtorrent-rasterbar; then
    LT_CFLAGS="$(/usr/bin/pkg-config --cflags libtorrent-rasterbar)"
    LT_LIBS="$(/usr/bin/pkg-config --libs libtorrent-rasterbar)"
elif command -v apt-get >/dev/null 2>&1 && command -v dpkg-deb >/dev/null 2>&1; then
    if [ ! -d "$LT_ROOT/usr/include/libtorrent" ]; then
        echo "[deps] Downloading libtorrent-rasterbar + boost into $LT_ROOT (local only, no install)..."
        mkdir -p "$DEPS_DIR/lt-debs" "$LT_ROOT"
        PKGS="$(apt-cache depends --recurse --no-recommends --no-suggests --no-conflicts --no-breaks --no-replaces --no-enhances libtorrent-rasterbar-dev \
            | grep -E '^\s*(libtorrent|libboost)' | awk '{print $NF}' | sort -u)"
        (cd "$DEPS_DIR/lt-debs" && apt-get download $PKGS)
        for deb in "$DEPS_DIR/lt-debs/"*.deb; do
            dpkg-deb -x "$deb" "$LT_ROOT"
        done
    fi
    MULTIARCH="$(gcc -dumpmachine 2>/dev/null || echo x86_64-linux-gnu)"
    LT_LIB_PATH="$LT_ROOT/usr/lib/$MULTIARCH"
    [ -d "$LT_LIB_PATH" ] || LT_LIB_PATH="$LT_ROOT/usr/lib"
    LT_CFLAGS="-I$LT_ROOT/usr/include -I$LT_ROOT/usr/include/$MULTIARCH"
    LT_LIBS="-L$LT_LIB_PATH -Wl,-rpath-link,$LT_LIB_PATH -ltorrent-rasterbar"
fi

if [ -n "$LT_LIBS" ]; then
    echo "[plugin] Compiling libpure_torrent.so..."
    $CXX -O2 -std=c++17 -fPIC -shared \
        plugins/torrent/pure_torrent.cpp \
        -o "$APPDIR/usr/bin/plugins/libpure_torrent.so" \
        -Wl,-rpath,'$ORIGIN/../../lib' \
        $LT_CFLAGS $LT_LIBS -lpthread
else
    echo "[warn] libtorrent-rasterbar unavailable; building AppImage without torrent plugin."
fi

# 7. Bundle non-ABI shared library dependencies into AppDir/usr/lib/
bundle_deps() {
    local target="$1"
    local line libpath base
    while IFS= read -r line; do
        libpath="$(echo "$line" | sed -n 's/.*=> \([^ ]*\) (.*/\1/p')"
        [ -n "$libpath" ] && [ -f "$libpath" ] || continue
        base="$(basename "$libpath")"
        case "$base" in
            linux-vdso.so*|ld-linux*|libc.so*|libm.so*|libpthread.so*|libdl.so*|librt.so*|libutil.so*|\
            libstdc++.so*|libgcc_s.so*|libGL.so*|libGLX.so*|libGLdispatch.so*|libEGL.so*|libOpenGL.so*|\
            libX11.so*|libX11-xcb.so*|libXext.so*|libxcb*.so*|libXau.so*|libXdmcp.so*|libdrm.so*|\
            libwayland-*.so*|libxkbcommon*.so*|libasound.so*|libpulse*.so*)
                continue
                ;;
        esac
        if [ ! -f "$APPDIR/usr/lib/$base" ]; then
            cp -L "$libpath" "$APPDIR/usr/lib/$base"
            chmod 755 "$APPDIR/usr/lib/$base"
        fi
    done < <(LD_LIBRARY_PATH="${LT_LIB_PATH:+$LT_LIB_PATH:}/home/linuxbrew/.linuxbrew/lib:${LD_LIBRARY_PATH:-}" ldd "$target" 2>/dev/null || true)
}

echo "[bundle] Collecting shared libraries..."
bundle_deps "$APPDIR/usr/bin/PurePlayer"
if [ -f "$APPDIR/usr/bin/plugins/libpure_torrent.so" ]; then
    bundle_deps "$APPDIR/usr/bin/plugins/libpure_torrent.so"
fi
for so in "$APPDIR/usr/lib/"*.so*; do
    [ -f "$so" ] && bundle_deps "$so"
done

# 8. Generate AppDir icon, desktop file, and AppRun
LD_LIBRARY_PATH="$APPDIR/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$APPDIR/usr/bin/PurePlayer" --write-icons "$APPDIR"
mv "$APPDIR/pure-video.png" "$APPDIR/PurePlayer.png"
rm -f "$APPDIR/pure-music.png"

cat > "$APPDIR/PurePlayer.desktop" << 'EOF'
[Desktop Entry]
Type=Application
Name=PurePlayer
Comment=Minimal hardware-accelerated media player
Exec=PurePlayer %U
Icon=PurePlayer
Categories=AudioVideo;Player;Video;
MimeType=video/mp4;video/x-matroska;video/webm;video/avi;audio/mpeg;audio/flac;x-scheme-handler/magnet;
Terminal=false
EOF

cat > "$APPDIR/AppRun" << 'EOF'
#!/usr/bin/env bash
HERE="$(dirname "$(readlink -f "$0")")"
export LD_LIBRARY_PATH="$HERE/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$HERE/usr/bin/PurePlayer" "$@"
EOF
chmod +x "$APPDIR/AppRun"

# 9. Fetch appimagetool (zero sudo, runs without libfuse2 via --appimage-extract-and-run)
APPIMAGETOOL="$DEPS_DIR/appimagetool-$ARCH.AppImage"
if [ ! -x "$APPIMAGETOOL" ]; then
    echo "[deps] Downloading appimagetool..."
    curl -fsSL "$APPIMAGETOOL_URL" -o "$APPIMAGETOOL"
    chmod +x "$APPIMAGETOOL"
fi

echo "[pack] Creating $OUT_APPIMAGE..."
ARCH="$ARCH" "$APPIMAGETOOL" --appimage-extract-and-run "$APPDIR" "$OUT_APPIMAGE"
chmod +x "$OUT_APPIMAGE"
echo "[done] Built $OUT_APPIMAGE"
