#!/bin/bash
set -euo pipefail

VEUX_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
HAKIOS_DIR=${1:?usage: apply-to-hakios.sh /path/to/hakios}

echo "Applying patches to $HAKIOS_DIR ..."
for p in \
  "$VEUX_DIR/xnu/patches/0001-build-lists.patch" \
  "$VEUX_DIR/xnu/patches/0002-arm64-platform.patch" \
  "$VEUX_DIR/xnu/patches/0003-veux-board-drivers.patch" \
  "$VEUX_DIR/shim/loader-veux.patch" \
  "$VEUX_DIR/userland/0001-metal-a619.patch" \
  "$VEUX_DIR/userland/0002-unpack-darwin27.patch"; do
  git -C "$HAKIOS_DIR" apply "$p"
done

cp -p "$VEUX_DIR"/xnu/drivers/* "$HAKIOS_DIR/drivers/board/"
mkdir -p "$HAKIOS_DIR/arch/arm64/boot/dts/veux"
cp -pR "$VEUX_DIR/shim/dts/veux/." "$HAKIOS_DIR/arch/arm64/boot/dts/veux/"
cp -p "$VEUX_DIR/tools/boot_veux_darwin27.py" "$HAKIOS_DIR/darwin/tools/"

echo "Done. Next: kernel/assemble.sh then kernel/build.sh."
