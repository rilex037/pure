#!/usr/bin/env bash
# Build optional PurePlayer torrent plugin on Linux -> ../../bin/linux/plugins/libpure_torrent.so
set -euo pipefail
cd "$(dirname "$0")"

CXX="${CXX:-g++}"
PKG_CONFIG="${PKG_CONFIG:-pkg-config}"

if ! $PKG_CONFIG --exists libtorrent-rasterbar; then
    echo "ERROR: libtorrent-rasterbar not found. Install libtorrent-rasterbar-dev." >&2
    exit 1
fi

OUT_DIR="../../bin/linux/plugins"
mkdir -p "$OUT_DIR"

$CXX -O2 -std=c++17 -fPIC -shared \
    pure_torrent.cpp -o "$OUT_DIR/libpure_torrent.so" \
    $($PKG_CONFIG --cflags --libs libtorrent-rasterbar) \
    -lpthread

echo "[done] Built $OUT_DIR/libpure_torrent.so"
