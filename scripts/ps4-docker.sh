#!/bin/bash
# Run a command inside the PS4 (OpenOrbis) build image, matching GMCA's CI (docker/ps4-builder.Dockerfile).
# The repo is mounted at /streamio and boost headers are mounted into the toolchain sysroot.
# Usage: scripts/ps4-docker.sh <command> [args...]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=streamio/ps4-builder:gmca-1.3.0

# build the GMCA-matched image on first use
docker image inspect "$IMAGE" >/dev/null 2>&1 ||
	docker build -t "$IMAGE" -f "$ROOT/docker/ps4-builder.Dockerfile" "$ROOT/docker"

exec docker run --rm --entrypoint bash \
	--user "$(id -u):$(id -g)" \
	-v "$ROOT:/streamio" \
	-v "$ROOT/third_party/boost_1_83_0/boost:/opt/pacbrew/ps4/openorbis/usr/include/boost:ro" \
	-w /streamio \
	"$IMAGE" -c "$*"
