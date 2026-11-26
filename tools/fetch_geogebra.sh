#!/bin/sh
set -eu

DATA_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/LocalFirstKB/geogebra"
MARKER="$DATA_DIR/.bundle-ready"
URL="https://download.geogebra.org/package/geogebra-math-apps-bundle"

if [ -f "$MARKER" ] && [ -f "$DATA_DIR/GeoGebra/deployggb.js" -o -f "$DATA_DIR/deployggb.js" ]; then
    echo "GeoGebra offline bundle already installed at $DATA_DIR"
    exit 0
fi

TMP_ZIP="$(mktemp /tmp/geogebra-bundle-XXXXXX.zip)"
trap 'rm -f "$TMP_ZIP"' EXIT

echo "Downloading GeoGebra offline bundle from $URL ..."
if ! curl -fsSL --retry 2 --connect-timeout 15 -o "$TMP_ZIP" "$URL"; then
    echo "Warning: Failed to download GeoGebra offline bundle. Offline rendering will be unavailable until downloaded." >&2
    exit 1
fi

mkdir -p "$DATA_DIR"
python3 - "$TMP_ZIP" "$DATA_DIR" <<'PY'
import os
import sys
import zipfile

zip_path, dest_dir = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(zip_path, "r") as zf:
    zf.extractall(dest_dir)
PY

touch "$MARKER"
echo "GeoGebra offline bundle installed at $DATA_DIR"
