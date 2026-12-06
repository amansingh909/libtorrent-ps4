#!/bin/bash
# Download pinned third-party sources into third_party/ and verify their checksums.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p third_party

fetch() { # url file sha256
	local url=$1 file=third_party/$2 sum=$3
	[ -f "$file" ] || curl -fsSL -o "$file" "$url"
	echo "$sum  $file" | sha256sum -c -
}

# libtorrent: sha256 pinned from the official GitHub release asset (no upstream checksum file)
fetch https://github.com/arvidn/libtorrent/releases/download/v2.0.15/libtorrent-rasterbar-2.0.15.tar.gz \
	libtorrent-rasterbar-2.0.15.tar.gz 5e2e79129823b7ea48721164c32b5aaf83d3fd733b5502100f6705b29f27bb02

# boost: sha256 from archives.boost.io/release/1.83.0/source/boost_1_83_0.tar.bz2.json
if [ ! -d third_party/boost_1_83_0/boost ]; then
	fetch https://archives.boost.io/release/1.83.0/source/boost_1_83_0.tar.bz2 \
		boost_1_83_0.tar.bz2 6478edfe2f3305127cffe8caf73ea0176c53769f4bf1585be237eb30798c3b8e
	# libtorrent only needs boost headers
	tar -C third_party -xjf third_party/boost_1_83_0.tar.bz2 boost_1_83_0/boost boost_1_83_0/LICENSE_1_0.txt
	rm third_party/boost_1_83_0.tar.bz2
fi
