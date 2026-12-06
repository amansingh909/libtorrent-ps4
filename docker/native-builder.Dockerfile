# Native Linux build environment, for running spike code on a laptop before a PS4.
FROM ubuntu:24.04
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ cmake ninja-build libboost-dev ca-certificates patch \
 && rm -rf /var/lib/apt/lists/*
