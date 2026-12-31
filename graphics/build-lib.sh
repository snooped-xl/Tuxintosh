#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
export CARGO_TARGET_DIR="$PWD/build-rust"
export CARGO_PROFILE_RELEASE_LTO=off CARGO_PROFILE_RELEASE_OPT_LEVEL=3 CARGO_PROFILE_RELEASE_CODEGEN_UNITS=8 CARGO_PROFILE_RELEASE_DEBUG=0 CARGO_BUILD_JOBS=3 CARGO_INCREMENTAL=0
export CARGO_NET_RETRY=3 CARGO_HTTP_TIMEOUT=55
export enable_zone_allocator=no
args=(--locked --manifest-path reims-vgpu/Cargo.toml --release --no-default-features)
cargo +1.99.1 rustc "${args[@]}" -p reims-vgpu-c --lib --crate-type cdylib --features vulkan -- -C link-arg=-Wl,-soname,libreims_vgpu.so
install -m 755 "$CARGO_TARGET_DIR/release/libreims_vgpu_c.so" lib/libreims_vgpu.so
cargo +1.99.1 build "${args[@]}" -p reims-vgpu-c -p reims-vgpu-vulkan --features reims-vgpu-c/vulkan --bin reims-vgpu-compile
install -m 755 "$CARGO_TARGET_DIR/release/reims-vgpu-compile" bin/reims-vgpu-compile
