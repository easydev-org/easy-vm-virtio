#!/usr/bin/env bash
# Build the Rust virtio core for the Windows WDM shuttle driver (x64 only).
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$(cd ../.. && pwd)"
TARGET=x86_64-pc-windows-gnu
( cd "$ROOT" && PATH="$HOME/.cargo/bin:$PATH" cargo +nightly build --release \
	--no-default-features --features freestanding \
	--target "$TARGET" -Z build-std=core,alloc,compiler_builtins )
LIB="$ROOT/target/$TARGET/release/libvirtio_core.a"
cp -f "$LIB" virtio_core_x86_64.a
echo "built $PWD/virtio_core_x86_64.a"
