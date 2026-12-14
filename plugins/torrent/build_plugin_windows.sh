#!/usr/bin/env bash
# Build optional PurePlayer torrent plugin on Windows (Git Bash + MinGW-w64)
# Outputs ../../bin/windows/plugins/pure_torrent.dll + runtime DLLs.
set -euo pipefail
cd "$(dirname "$0")"

MINGW_DIR='D:\Home\Projects\winlibs\mingw64'
if command -v cygpath >/dev/null 2>&1; then
    MINGW_DIR="$(cygpath -u "$MINGW_DIR")"
fi
if [ -d "$MINGW_DIR/bin" ]; then
    export PATH="$MINGW_DIR/bin:$PATH"
fi

CXX="${CXX:-g++}"
if ! command -v "$CXX" >/dev/null 2>&1; then
    echo "ERROR: g++ not found in $MINGW_DIR/bin" >&2
    exit 1
fi

if echo '#include <stdio.h>' | "$CXX" -dM -E - | grep -q '_UCRT'; then
    MSYS_SUB="ucrt64"
    PKG_PREFIX="mingw-w64-ucrt-x86_64"
else
    MSYS_SUB="mingw64"
    PKG_PREFIX="mingw-w64-x86_64"
fi

ROOT="../.."
DEPS_DIR="$ROOT/deps_win/torrent"
OUT_DIR="$ROOT/bin/windows/plugins"
mkdir -p "$DEPS_DIR" "$OUT_DIR"

extract_zip() {
    local zip="$1" dst="$2"
    if command -v unzip >/dev/null 2>&1; then
        unzip -oq "$zip" -d "$dst"
    elif command -v powershell.exe >/dev/null 2>&1; then
        powershell.exe -NoProfile -Command \
            "Expand-Archive -Path '$(cygpath -w "$zip")' -DestinationPath '$(cygpath -w "$dst")' -Force"
    else
        echo "ERROR: Need unzip or powershell.exe to extract $zip" >&2
        exit 1
    fi
}

get_zstd() {
    if command -v zstd >/dev/null 2>&1; then
        echo "zstd"
        return
    fi
    local exe="$DEPS_DIR/zstd-v1.5.6-win64/zstd.exe"
    if [ ! -f "$exe" ]; then
        echo "[deps] Downloading zstd..." >&2
        curl -fsSL "https://github.com/facebook/zstd/releases/download/v1.5.6/zstd-v1.5.6-win64.zip" -o "$DEPS_DIR/zstd.zip"
        extract_zip "$DEPS_DIR/zstd.zip" "$DEPS_DIR"
    fi
    echo "$exe"
}

if [ -n "${LIBTORRENT_DIR:-}" ]; then
    if command -v cygpath >/dev/null 2>&1; then
        LIBTORRENT_DIR="$(cygpath -u "$LIBTORRENT_DIR")"
    fi
    PREFIX="$LIBTORRENT_DIR"
else
    PREFIX="$DEPS_DIR/$MSYS_SUB"
    if [ ! -f "$PREFIX/include/libtorrent/session.hpp" ]; then
        ZSTD_CMD="$(get_zstd)"
        REPO="https://repo.msys2.org/mingw/$MSYS_SUB"
        echo "[deps] Resolving MSYS2 $MSYS_SUB packages (libtorrent-rasterbar, boost, openssl, zlib)..."
        INDEX="$(curl -fsSL "$REPO/")"
        for pkg in libtorrent-rasterbar boost-libs boost openssl zlib; do
            FILE="$(printf '%s\n' "$INDEX" | grep -oE "${PKG_PREFIX}-${pkg}-[0-9][^\"<>]+\.pkg\.tar\.zst" | head -n1 || true)"
            if [ -z "$FILE" ]; then
                echo "ERROR: Could not locate MSYS2 package for ${PKG_PREFIX}-${pkg} at $REPO" >&2
                exit 1
            fi
            ARC="$DEPS_DIR/$FILE"
            if [ ! -f "$ARC" ]; then
                echo "[deps] Downloading $FILE..."
                curl -fsSL "$REPO/$FILE" -o "$ARC"
            fi
            "$ZSTD_CMD" -dc "$ARC" | tar -xf - -C "$DEPS_DIR"
        done
    fi
fi

echo "[build] Compiling $OUT_DIR/pure_torrent.dll ($MSYS_SUB)..."
"$CXX" -O2 -std=c++17 -shared \
    -I"$PREFIX/include" \
    pure_torrent.cpp -o "$OUT_DIR/pure_torrent.dll" \
    -L"$PREFIX/lib" -ltorrent-rasterbar \
    -lws2_32 -liphlpapi -lcrypt32 -lstdc++

for dll in "$PREFIX/bin"/*.dll; do
    [ -f "$dll" ] && cp -u "$dll" "$OUT_DIR/"
done
for dll in "$MINGW_DIR/bin"/libstdc++-*.dll "$MINGW_DIR/bin"/libgcc_s_*.dll "$MINGW_DIR/bin"/libwinpthread-*.dll; do
    [ -f "$dll" ] && cp -u "$dll" "$OUT_DIR/"
done

echo "[done] Built $OUT_DIR/pure_torrent.dll"
