#!/bin/bash
# Cross-compile libtorrent for PS4. Runs inside the build image:
#   scripts/ps4-docker.sh scripts/build-libtorrent-ps4.sh
# Output: static lib + headers in build/ps4-prefix
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
export OPENORBIS=/opt/pacbrew/ps4/openorbis

SRC=build/libtorrent-src
rm -rf "$SRC" && mkdir -p "$SRC"
tar -C "$SRC" --strip-components=1 -xzf third_party/libtorrent-rasterbar-2.0.15.tar.gz
patch -d "$SRC" -p1 --quiet < patches/libtorrent-2.0.15-ps4.patch

# The PS4 kernel has no epoll and the headers have no kqueue, so Asio uses select().
export CXXFLAGS="-include $ROOT/ps4/ps4_compat.h \
	-DBOOST_ASIO_DISABLE_KQUEUE -DBOOST_ASIO_DISABLE_EPOLL -DBOOST_ASIO_DISABLE_EVENTFD"
export CFLAGS="-include $ROOT/ps4/ps4_compat.h"

cmake -S "$SRC" -B build/libtorrent-ps4 \
	-DCMAKE_TOOLCHAIN_FILE=$OPENORBIS/cmake/ps4.cmake \
	-DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_INSTALL_PREFIX="$ROOT/build/ps4-prefix" \
	-DCMAKE_CXX_STANDARD=14 \
	-DBUILD_SHARED_LIBS=OFF \
	-Ddeprecated-functions=OFF \
	-Di2p=OFF \
	-DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=ON \
	-DCMAKE_DISABLE_FIND_PACKAGE_GnuTLS=ON \
	-DCMAKE_DISABLE_FIND_PACKAGE_LibGcrypt=ON

cmake --build build/libtorrent-ps4 -j"$(nproc)" -- -k
cmake --install build/libtorrent-ps4
