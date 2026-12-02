#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

WORK_DIR=""
PRESEED_PREFIX=""
DXVK_TARBALL=""
PE_PATH=""
PE_NAME="d3d9-triangle.exe"

while [ "$#" -gt 0 ]; do
  case "$1" in
    --work-dir) WORK_DIR="$2"; shift 2 ;;
    --preseed-prefix) PRESEED_PREFIX="$2"; shift 2 ;;
    --dxvk-tarball) DXVK_TARBALL="$2"; shift 2 ;;
    --pe) PE_PATH="$2"; shift 2 ;;
    --pe-name) PE_NAME="$2"; shift 2 ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

if [ -z "$WORK_DIR" ] || [ -z "$PRESEED_PREFIX" ] || [ -z "$DXVK_TARBALL" ] || [ -z "$PE_PATH" ]; then
  echo "Usage: $0 --work-dir DIR --preseed-prefix DIR --dxvk-tarball TAR --pe EXE [--pe-name NAME]" >&2
  exit 2
fi

if [ ! -d "$PRESEED_PREFIX" ] || [ ! -f "$DXVK_TARBALL" ] || [ ! -f "$PE_PATH" ]; then
  echo "Missing input path: preseed=$PRESEED_PREFIX tarball=$DXVK_TARBALL pe=$PE_PATH" >&2
  exit 2
fi

mkdir -p "$WORK_DIR/prefix" "$WORK_DIR/dxvk"
cp -a "$PRESEED_PREFIX/." "$WORK_DIR/prefix/"
chmod -R u+rwX "$WORK_DIR/prefix"

SYS32="$WORK_DIR/prefix/drive_c/windows/system32"
mkdir -p "$SYS32"

tar -xzf "$DXVK_TARBALL" -C "$WORK_DIR/dxvk"
DXVK_X64=$(find "$WORK_DIR/dxvk" -type d -name x64 | head -n 1)
if [ -z "$DXVK_X64" ]; then
  echo "DXVK tarball missing x64 directory" >&2
  exit 2
fi

cp -f "$DXVK_X64"/*.dll "$SYS32/"
cp -f "$PE_PATH" "$SYS32/$PE_NAME"

ZLIB_DLL=$(find "$WORK_DIR/prefix" /nix/store -maxdepth 4 -name "zlib1.dll" 2>/dev/null | head -n 1 || true)
if [ -n "$ZLIB_DLL" ] && [ -f "$ZLIB_DLL" ]; then
  cp -f "$ZLIB_DLL" "$SYS32/zlib1.dll"
fi

echo "=== Loaded PE/DLL/DXVK sha256sum ==="
sha256sum "$SYS32/$PE_NAME" "$SYS32"/d3d*.dll "$SYS32"/dxgi.dll 2>/dev/null || true
if [ -f "$SYS32/zlib1.dll" ]; then
  sha256sum "$SYS32/zlib1.dll"
fi

WINE64_BIN=$(command -v wine64 || command -v wine)
if [ -z "$WINE64_BIN" ]; then
  echo "wine64/wine not found in PATH" >&2
  exit 127
fi

set +e
xvfb-run -a bwrap \
  --ro-bind /nix /nix \
  --ro-bind /usr /usr \
  --ro-bind /bin /bin \
  --ro-bind /lib /lib \
  --ro-bind /lib64 /lib64 \
  --dev /dev \
  --proc /proc \
  --tmpfs /tmp \
  --bind "$WORK_DIR/prefix" "$WORK_DIR/prefix" \
  --setenv WINEPREFIX "$WORK_DIR/prefix" \
  --setenv WINEDLLOVERRIDES "d3d9,d3d10core,d3d11,dxgi=n,b" \
  --setenv DXVK_LOG_LEVEL "info" \
  "$WINE64_BIN" "C:\\windows\\system32\\$PE_NAME"
WINE_RC=$?
set -e

exit "$WINE_RC"
