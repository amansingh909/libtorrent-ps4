#!/bin/bash
# Build the torrent probe .pkg. Runs inside the build image after build-libtorrent-ps4.sh:
#   scripts/ps4-docker.sh scripts/build-probe-ps4.sh
# Output: build/probe-ps4/IV0001-STRM00001_00-*.pkg
# Then, on the host: scripts/check-oelf-data.py build/probe-ps4/probe build/probe-ps4/probe.oelf
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
export OPENORBIS=/opt/pacbrew/ps4/openorbis

# same flags libtorrent was built with, so its headers see the same platform
export CXXFLAGS="-include $ROOT/ps4/ps4_compat.h \
	-DBOOST_ASIO_DISABLE_KQUEUE -DBOOST_ASIO_DISABLE_EPOLL -DBOOST_ASIO_DISABLE_EVENTFD"

# OpenOrbis' link.x only collects `.data`, not `.data.*`. The leftovers become
# separate sections that create-fself doesn't load, so they read as zero on the
# console (Boost.Asio divided by a zeroed table). Link with a copy that merges them.
mkdir -p build
sed -E 's/^([[:space:]]*)\*\(\.data\)$/\1*(.data .data.*)/' $OPENORBIS/link.x > build/ps4-link.x
grep -q '\*(.data .data.\*)' build/ps4-link.x || { echo "patching link.x failed"; exit 1; }

rm -rf build/probe-ps4
cmake -S spike/torrent-probe -B build/probe-ps4 \
	-DCMAKE_TOOLCHAIN_FILE=$OPENORBIS/cmake/ps4.cmake \
	-DCMAKE_BUILD_TYPE=Release \
	-DPS4_LINKER_SCRIPT="$ROOT/build/ps4-link.x" \
	-DLibtorrentRasterbar_DIR="$ROOT/build/ps4-prefix/lib/cmake/LibtorrentRasterbar"
cmake --build build/probe-ps4 -j"$(nproc)"
ls -la build/probe-ps4/*.pkg
