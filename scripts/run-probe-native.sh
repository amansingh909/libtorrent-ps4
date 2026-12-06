#!/bin/bash
# Build libtorrent (same source and patch, no OpenSSL, like the PS4 build) and the
# torrent probe natively, then run the probe on this machine.
# Usage: scripts/run-probe-native.sh   (log: build/native-run/probe.log)
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=streamio/native-builder:ubuntu-24.04

docker image inspect "$IMAGE" >/dev/null 2>&1 ||
	docker build -t "$IMAGE" -f "$ROOT/docker/native-builder.Dockerfile" "$ROOT/docker"

exec docker run --rm --network host --user "$(id -u):$(id -g)" -v "$ROOT:/streamio" -w /streamio "$IMAGE" bash -c '
set -euo pipefail
if [ ! -f build/native-prefix/lib/libtorrent-rasterbar.a ]; then
	rm -rf build/libtorrent-native-src && mkdir -p build/libtorrent-native-src
	tar -C build/libtorrent-native-src --strip-components=1 -xzf third_party/libtorrent-rasterbar-2.0.15.tar.gz
	patch -d build/libtorrent-native-src -p1 --quiet < patches/libtorrent-2.0.15-ps4.patch
	cmake -S build/libtorrent-native-src -B build/libtorrent-native -G Ninja \
		-DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$PWD/build/native-prefix \
		-DBUILD_SHARED_LIBS=OFF -Ddeprecated-functions=OFF -Di2p=OFF \
		-DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=ON -DCMAKE_DISABLE_FIND_PACKAGE_GnuTLS=ON \
		-DCMAKE_DISABLE_FIND_PACKAGE_LibGcrypt=ON
	cmake --build build/libtorrent-native
	cmake --install build/libtorrent-native
fi
cmake -S spike/torrent-probe -B build/probe-native -G Ninja -DCMAKE_BUILD_TYPE=Release \
	-DLibtorrentRasterbar_DIR=$PWD/build/native-prefix/lib/cmake/LibtorrentRasterbar
cmake --build build/probe-native
mkdir -p build/native-run
build/probe-native/probe build/native-run
'
