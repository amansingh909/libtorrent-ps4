# PS4 build environment matching GMCA's CI (build-ps4 job in its build.yaml):
# the pacbrew OpenOrbis image plus GMCA's updated PS4 packages.
FROM xfangfang/pacbrew:250221

ARG DEPS_URL=https://github.com/thcolin/gamepad-media-center-aggregator/releases/download/ci-deps

# checksums from ${DEPS_URL}/SHA256SUMS
RUN cd /tmp && cat > SHA256SUMS <<'EOF' \
 && cut -d' ' -f3 SHA256SUMS | while read -r f; do curl -fsSLO "$DEPS_URL/$f"; done \
 && sha256sum -c SHA256SUMS \
 && pacman --noconfirm -U $(cut -d' ' -f3 SHA256SUMS) \
 && rm -f ps4-openorbis-*.pkg.tar.gz SHA256SUMS
97d4b53f2eb1aa79fbcfdf115b471cc56c2b175184cae474c12a38445d113d5e  ps4-openorbis-musl-1.5-3-any.pkg.tar.gz
593468bf5d1d33b81b4419f0f832308e2f36e9971aa4784adeefd46e8a20703e  ps4-openorbis-mbedtls-2.28.10-2-any.pkg.tar.gz
0581f0bf69209cf503ec4c863fcc1a19bc9b5816a95257dd4c3edaf74b754b63  ps4-openorbis-sdl2-2.0.18-19-any.pkg.tar.gz
6607be106302c9b494944511525c9d485662a5175a19e8bc4f6af5e4fc151e8e  ps4-openorbis-libcurl-7.80.0-5-any.pkg.tar.gz
0930c246f24a7d8dae0a27d1e545a487afa94d22e1acd62b17493283bb11a975  ps4-openorbis-dav1d-1.5.4-1-any.pkg.tar.gz
c65087857510b7f59b226c02185ba3ca24424cdc18a4767cff52649e426560ec  ps4-openorbis-ffmpeg-7.1.5-3-any.pkg.tar.gz
1873780169d345a77c7089d67984d226c59b58a0ec6f4280878f48f2da9339a8  ps4-openorbis-libmpv-0.36.0-2-any.pkg.tar.gz
EOF

ENV OPENORBIS=/opt/pacbrew/ps4/openorbis
ENTRYPOINT []
