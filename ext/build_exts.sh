#!/usr/bin/env sh
# Build all pure-Blood native extensions (`bext` v1 ABI) under ext/.
# Produces `.bext.dylib` on macOS and `.bext.so` on Linux.
set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
OS_NAME="$(uname -s)"
if [ "$OS_NAME" = "Darwin" ]; then
    SUFFIX=".bext.dylib"
else
    SUFFIX=".bext.so"
fi

build_ext() {
    name="$1"
    dir="$SCRIPT_DIR/$name"
    out="$SCRIPT_DIR/${name}${SUFFIX}"
    echo "Building $name -> $out (rt-prefix: $name)..."
    (
        cd "$dir"
        blood check
        blood lint
        blood build "$name" --release --emit cdylib --rt-prefix "$name" -o "$out"
    )
}

build_ext bext_fastjson
build_ext bext_crypto

echo "Built extensions in $SCRIPT_DIR:"
ls -lh "$SCRIPT_DIR"/bext_*"$SUFFIX"
