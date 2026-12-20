#!/usr/bin/env sh
# Compile + link evcore inside an illumos/OmniOS VM (run as root from /tmp/ilbuild).
set -eu
cd "$(dirname "$0")"
make -f /tmp/ilbuild/Makefile CC=/opt/gcc-14/bin/gcc LD=/usr/bin/ld evcore
ls -la evcore
