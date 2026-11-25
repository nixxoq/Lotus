#!/bin/sh
set -eu

CDPATH= cd "$(dirname "$0")/.."

cargo build --locked --release --manifest-path server/Cargo.toml

# CMake builds the Rust FFI crate offline.
host=$(rustc --print host-tuple)
cargo fetch --locked --target "$host" --manifest-path shared/ffi/Cargo.toml

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build build --config Release --target vault_slice
