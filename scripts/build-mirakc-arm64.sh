#!/bin/sh
set -eu

# Build a static Linux ARM64 (aarch64-unknown-linux-musl) mirakc binary with
# LG webOS ISDB-S3 support, tuner-limits, and resilient BS4K-first EPG collection.
# The static ARM64 binary runs directly on LG webOS TVs with an AArch64 kernel
# and 32-bit ARM userspace.

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MIRAKC_REPO="${MIRAKC_REPO:-https://github.com/makeding/mirakc.git}"
MIRAKC_COMMIT="${MIRAKC_COMMIT:-5c2a470}"
LIBARIBTLV_REPO="${LIBARIBTLV_REPO:-https://github.com/makeding/libaribtlv.git}"
LIBARIBTLV_COMMIT="${LIBARIBTLV_COMMIT:-ceb09cd}"
JOBS="${JOBS:-8}"

mkdir -p "$ROOT/build" "$ROOT/bin"

if [ ! -d "$ROOT/build/libaribtlv/.git" ]; then
    git clone "$LIBARIBTLV_REPO" "$ROOT/build/libaribtlv"
fi
git -C "$ROOT/build/libaribtlv" fetch --quiet origin || true
git -C "$ROOT/build/libaribtlv" checkout --quiet "$LIBARIBTLV_COMMIT"

if [ ! -d "$ROOT/build/mirakc/.git" ]; then
    git clone "$MIRAKC_REPO" "$ROOT/build/mirakc"
fi
git -C "$ROOT/build/mirakc" fetch --quiet origin || true
git -C "$ROOT/build/mirakc" reset --hard --quiet "$MIRAKC_COMMIT"
git -C "$ROOT/build/mirakc" clean -fdq
git -C "$ROOT/build/mirakc" apply "$ROOT/patches/mirakc-webos-lg.patch"

docker run --rm --platform linux/arm64 \
    -v "$ROOT:/workspace" \
    -v mirakc-webos-cargo:/usr/local/cargo/registry \
    -v mirakc-webos-target:/tmp/mirakc-target \
    -w /workspace \
    rust:alpine sh -euxc "
        apk add --no-cache build-base cmake curl file pkgconf zlib-dev zlib-static git linux-headers
        git config --global --add safe.directory /workspace/build/mirakc
        cmake -S build/libaribtlv -B /tmp/aribtlv -DCMAKE_BUILD_TYPE=Release \
            -DBUILD_TESTING=OFF -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_PREFIX=/usr/local
        cmake --build /tmp/aribtlv --parallel $JOBS
        cmake --install /tmp/aribtlv
        export PKG_CONFIG_PATH=/usr/local/lib/pkgconfig
        export LIBARIBTLV_STATIC=1
        export CXXSTDLIB=static=stdc++
        export RUSTFLAGS='-C linker=g++ -C target-feature=+crt-static'
        export CARGO_PROFILE_RELEASE_LTO=thin
        export CARGO_TARGET_DIR=/tmp/mirakc-target
        cargo build --manifest-path build/mirakc/Cargo.toml \
            --target aarch64-unknown-linux-musl --locked --release --bin mirakc --jobs $JOBS
        install /tmp/mirakc-target/aarch64-unknown-linux-musl/release/mirakc bin/mirakc
        install build/mirakc/resources/strings.yml bin/strings.yml
        file bin/mirakc
    "
