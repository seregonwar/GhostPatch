#!/usr/bin/env bash
# Install a PS5 payload SDK with firmware 14.42 and 10.01 support.
#
# The released ps5-payload-sdk zip (v0.50) contains the prebuilt libraries,
# stubs and compiler wrappers, while the rolling ps5-payload-dev/sdk master
# contains the 14.42 and 10.01 kernel offsets and runtime helpers. This script
# combines them by rebuilding crt1.o from master and copying it plus kernel.h
# into the release tree.
#
# Usage: tools/fetch-sdk-1442.sh [destination]
#   destination defaults to $HOME/ps5-payload-sdk
set -euo pipefail

DEST="${1:-$HOME/ps5-payload-sdk}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

if [ ! -f "$DEST/toolchain/prospero.mk" ]; then
  echo "fetch-sdk: downloading ps5-payload-sdk v0.50..."
  curl -fsSL -o "$TMP/sdk.zip" \
    https://github.com/ps5-payload-dev/sdk/releases/download/v0.50/ps5-payload-sdk.zip
  unzip -q "$TMP/sdk.zip" -d "$TMP"
  mkdir -p "$DEST"
  cp -a "$TMP/ps5-payload-sdk/." "$DEST/"
else
  echo "fetch-sdk: using existing SDK tree at $DEST"
fi

echo "fetch-sdk: building crt1.o from ps5-payload-dev/sdk master..."
git clone --depth 1 https://github.com/ps5-payload-dev/sdk "$TMP/sdk-src"
if [ -z "${LLVM_CONFIG:-}" ]; then
  for c in llvm-config-18 llvm-config-17 llvm-config-16 llvm-config-15 llvm-config; do
    if command -v "$c" >/dev/null 2>&1; then
      LLVM_CONFIG="$(command -v "$c")"
      break
    fi
  done
  export LLVM_CONFIG
fi
make -C "$TMP/sdk-src/crt" clean >/dev/null 2>&1 || true
make -C "$TMP/sdk-src/crt" -j"$(nproc)"
install -m 0644 "$TMP/sdk-src/crt/crt1.o" "$DEST/target/lib/crt1.o"
install -m 0644 "$TMP/sdk-src/include/ps5/kernel.h" "$DEST/target/include/ps5/kernel.h"

echo "fetch-sdk: SDK ready at $DEST"
