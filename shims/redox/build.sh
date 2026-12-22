#!/usr/bin/env bash
# Build the Redox userspace driver shim `evcore` (links virtio-core + relibc static sysroot).
#
# The support bundle (release scratch-support-v1, redox-support.tar.zst) carries `redoxlibs/`
# (libc.a/libm.a/libgcc.a + crt0/crti/crtn). Extract it and pass its path as REDOXLIBS.
#
# Env:
#   REDOXLIBS  directory with crt0.o/crti.o/crtn.o/libc.a/libm.a/libgcc.a (default ./redoxlibs)
set -euo pipefail
cd "$(dirname "$0")"
L="$(cd "${REDOXLIBS:-./redoxlibs}" && pwd)"
RUSTFLAGS="-C linker=rust-lld -C link-arg=-static -C link-arg=-no-pie \
  -C link-arg=$L/crt0.o -C link-arg=$L/crti.o -C link-arg=$L/crtn.o -C link-arg=-L$L" \
  cargo build --release --target x86_64-unknown-redox --offline
cp target/x86_64-unknown-redox/release/evcore ./evcore
ls -la ./evcore
