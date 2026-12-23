#!/usr/bin/env bash
# Build the Redox userspace driver shim `evcore` (links virtio-core + latest relibc sysroot).
#
# Redox drivers are userspace scheme services registered in the current namespace by init
# (`type = { scheme = "evcore" }` in a .service unit).  The binary uses the modern
# redox-scheme 0.12 Socket::create()/INIT_NOTIFY API.
#
# Env:
#   REDOXLIBS  directory with crt0.o/crti.o/crtn.o/libc.a/libm.a/libgcc.a (default /tmp/redoxlibs)
#   REDOX_TC   rust toolchain (default 1.99.1; RUSTC_BOOTSTRAP=1 is set for redox-scheme's #![feature])
set -euo pipefail
cd "$(dirname "$0")"
L="$(cd "${REDOXLIBS:-/tmp/redoxlibs}" && pwd)"
TC="${REDOX_TC:-1.99.1}"
RUSTFLAGS="-C linker=rust-lld -C link-arg=-static -C link-arg=-no-pie \
  -C link-arg=$L/crt0.o -C link-arg=$L/crti.o -C link-arg=$L/crtn.o -C link-arg=-L$L" \
  RUSTC_BOOTSTRAP=1 \
  cargo "+$TC" build --release --target x86_64-unknown-redox --offline
cp target/x86_64-unknown-redox/release/evcore ./evcore
ls -la ./evcore
