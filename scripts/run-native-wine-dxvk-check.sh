#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

WORK_DIR=""
PRESEED_PREFIX=""
DXVK_TARBALL=""
PE_PATH=""
PE_NAME="d3d9-triangle.exe"
ROOTFS_DIR=""
ICD_MODE="llvmpipe"
CAPTURE_PNG=""
TIMEOUT_S="45"

while [ "$#" -gt 0 ]; do
  case "$1" in
    --work-dir|--preseed-prefix|--dxvk-tarball|--pe|--pe-name|--rootfs|--icd|--capture-png|--timeout-s)
      if [ "$#" -lt 2 ]; then
        echo "Missing value for $1" >&2
        exit 2
      fi
      case "$1" in
        --work-dir) WORK_DIR="$2" ;;
        --preseed-prefix) PRESEED_PREFIX="$2" ;;
        --dxvk-tarball) DXVK_TARBALL="$2" ;;
        --pe) PE_PATH="$2" ;;
        --pe-name) PE_NAME="$2" ;;
        --rootfs) ROOTFS_DIR="$2" ;;
        --icd) ICD_MODE="$2" ;;
        --capture-png) CAPTURE_PNG="$2" ;;
        --timeout-s) TIMEOUT_S="$2" ;;
      esac
      shift 2
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

case "$TIMEOUT_S" in
  ''|*[!0-9]*|0)
    echo "Invalid --timeout-s: $TIMEOUT_S (expected positive integer)" >&2
    exit 2
    ;;
esac

case "$ICD_MODE" in
  llvmpipe|nvidia|auto) ;;
  *)
    echo "Invalid --icd mode: $ICD_MODE (expected llvmpipe, nvidia, or auto)" >&2
    exit 2
    ;;
esac

if [ -z "$WORK_DIR" ] || [ -z "$PRESEED_PREFIX" ] || [ -z "$DXVK_TARBALL" ] || [ -z "$PE_PATH" ]; then
  echo "Usage: $0 --work-dir DIR --preseed-prefix DIR --dxvk-tarball TAR --pe EXE [--pe-name NAME] [--rootfs DIR]" >&2
  exit 2
fi

if [ ! -d "$PRESEED_PREFIX" ] || [ ! -f "$DXVK_TARBALL" ] || [ ! -f "$PE_PATH" ]; then
  echo "Missing input path: preseed=$PRESEED_PREFIX tarball=$DXVK_TARBALL pe=$PE_PATH" >&2
  exit 2
fi

if [ -n "$ROOTFS_DIR" ] && [ ! -d "$ROOTFS_DIR" ]; then
  echo "Missing rootfs directory: $ROOTFS_DIR" >&2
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

ZLIB_SEARCH=("$WORK_DIR/prefix")
if [ -n "$ROOTFS_DIR" ]; then
  ZLIB_SEARCH+=("$ROOTFS_DIR/usr/x86_64-w64-mingw32" "$ROOTFS_DIR/usr/lib")
fi
if [ -d /nix/store ]; then
  ZLIB_SEARCH+=("/nix/store")
fi
ZLIB_DLL=$(find "${ZLIB_SEARCH[@]}" -maxdepth 4 -name "zlib1.dll" 2>/dev/null | head -n 1 || true)
if [ -n "$ZLIB_DLL" ] && [ -f "$ZLIB_DLL" ]; then
  cp -f "$ZLIB_DLL" "$SYS32/zlib1.dll"
fi

echo "=== Loaded PE/DLL/DXVK sha256sum ==="
sha256sum "$SYS32/$PE_NAME" "$SYS32"/d3d*.dll "$SYS32"/dxgi.dll 2>/dev/null || true
if [ -f "$SYS32/zlib1.dll" ]; then
  sha256sum "$SYS32/zlib1.dll"
fi
if [ -n "$ROOTFS_DIR" ]; then
  for dll_path in \
    "$ROOTFS_DIR/usr/lib/x86_64-linux-gnu/wine/x86_64-windows/user32.dll" \
    "$SYS32/user32.dll"; do
    if [ -f "$dll_path" ]; then
      sha256sum "$dll_path"
    fi
  done
fi

if [ -n "$ROOTFS_DIR" ]; then
  set +e
  xvfb-run -a -s "-screen 0 1280x1024x24" bash -c '
    set +e
    ROOTFS_DIR="$1"
    PREFIX_DIR="$2"
    PE_NAME="$3"
    X11_ARGS=()
    if [ -d /tmp/.X11-unix ]; then
      X11_ARGS=(--ro-bind /tmp/.X11-unix /tmp/.X11-unix)
    fi
    if [ -n "${XAUTHORITY:-}" ] && [ -f "$XAUTHORITY" ]; then
      X11_ARGS+=(--ro-bind "$XAUTHORITY" /tmp/.Xauthority --setenv XAUTHORITY /tmp/.Xauthority)
    fi
    VK_ARGS=()
    if [ -d /usr/share/vulkan/icd.d ]; then
      VK_ARGS+=(--ro-bind /usr/share/vulkan/icd.d /tmp/host-vulkan/icd.d)
    fi
    if [ -e /usr/lib/x86_64-linux-gnu/libvulkan.so.1 ]; then
      VK_ARGS+=(--ro-bind "$(realpath /usr/lib/x86_64-linux-gnu/libvulkan.so.1)" /tmp/host-vulkan/lib/libvulkan.so.1)
    fi
    if [ -e /usr/lib/x86_64-linux-gnu/libGLX_nvidia.so.0 ]; then
      VK_ARGS+=(--ro-bind "$(realpath /usr/lib/x86_64-linux-gnu/libGLX_nvidia.so.0)" /tmp/host-vulkan/lib/libGLX_nvidia.so.0)
    fi
    for nv_lib in /usr/lib/x86_64-linux-gnu/libnvidia-glsi.so.* \
                  /usr/lib/x86_64-linux-gnu/libnvidia-tls.so.* \
                  /usr/lib/x86_64-linux-gnu/libnvidia-glcore.so.* \
                  /usr/lib/x86_64-linux-gnu/libnvidia-gpucomp.so.* \
                  /usr/lib/x86_64-linux-gnu/libnvidia-glvkspirv.so.*; do
      if [ -e "$nv_lib" ]; then
        VK_ARGS+=(--ro-bind "$(realpath "$nv_lib")" "/tmp/host-vulkan/lib/$(basename "$nv_lib")")
      fi
    done
    if [ -e /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so ]; then
      VK_ARGS+=(--ro-bind "$(realpath /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so)" /tmp/host-vulkan/lib/libvulkan_lvp.so)
    fi
    ICD_CANDIDATES=()
    case "$4" in
      llvmpipe) ICD_CANDIDATES=(lvp_icd.json) ;;
      nvidia) ICD_CANDIDATES=(nvidia_icd.json) ;;
      auto) ICD_CANDIDATES=(nvidia_icd.json lvp_icd.json) ;;
    esac
    VK_ICD_LIST=""
    for icd_name in "${ICD_CANDIDATES[@]}"; do
      if [ -f "/usr/share/vulkan/icd.d/$icd_name" ]; then
        VK_ICD_LIST="${VK_ICD_LIST:+$VK_ICD_LIST:}/tmp/host-vulkan/icd.d/$icd_name"
      fi
    done
    if [ -n "$VK_ICD_LIST" ]; then
      VK_ARGS+=(--setenv LD_LIBRARY_PATH /tmp/host-vulkan/lib --setenv VK_ICD_FILENAMES "$VK_ICD_LIST")
    fi
    CAPTURE_OUT="$5"
    TIMEOUT_S="$6"
    if [ -n "$CAPTURE_OUT" ]; then
      mkdir -p "$(dirname "$CAPTURE_OUT")"
      WINE_OUT_LOG="$PREFIX_DIR/../wine-capture.log"
      timeout -k 5 "$TIMEOUT_S" bwrap \
        --ro-bind "$ROOTFS_DIR" / \
        --dev-bind /dev /dev \
        --proc /proc \
        --tmpfs /tmp \
        "${X11_ARGS[@]}" \
        "${VK_ARGS[@]}" \
        --bind "$PREFIX_DIR" /tmp/wineprefix \
        --setenv HOME /root \
        --setenv DISPLAY "${DISPLAY:-:99}" \
        --setenv WINEPREFIX /tmp/wineprefix \
        --setenv WINEARCH win64 \
        --setenv WINESERVER /usr/lib/wine/wineserver64 \
        --setenv WINELOADER /usr/lib/wine/wine64 \
        --setenv WINEDLLOVERRIDES "d3d9,d3d10core,d3d11,dxgi=n,b;winedbg.exe=" \
        --setenv DXVK_LOG_LEVEL "info" \
        /bin/sh -c "/usr/lib/wine/wine64 \"C:\\\\windows\\\\system32\\\\$PE_NAME\"" >"$WINE_OUT_LOG" 2>&1 &
      WINE_PID=$!
      captured=0
      for _i in $(seq 1 80); do
        if grep -qE "DX9_FRAME0_OK|DX9_CUBE_FRAME0_OK|DX11_FRAME0_OK|DX11_CUBE_FRAME0_OK|DX11_SCENE_FRAME0_OK|DXVK_PRESENT_FRAME0_OK|DX9_FRAMES_OK|DX9_CUBE_FRAMES_OK|DX11_FRAMES_OK|DX11_CUBE_FRAMES_OK|DX11_SCENE_FRAMES_OK" "$WINE_OUT_LOG" 2>/dev/null; then
          sleep 0.4
          WIN_CAP_OK=0
          for wtitle in "FEX D3D9 Triangle" "FEX D3D9 Cube" "FEX D3D11 Triangle" "FEX D3D11 Cube" "FEX D3D11 Scene"; do
            if xwd -name "$wtitle" -silent 2>/dev/null | convert xwd:- -depth 8 -type TrueColor "PNG24:$CAPTURE_OUT" >/dev/null 2>&1; then
              WIN_CAP_OK=1
              break
            fi
          done
          if [ "$WIN_CAP_OK" -eq 0 ]; then
            xwd -root -silent | convert xwd:- -crop 256x256+0+0 +repage -depth 8 -type TrueColor "PNG24:$CAPTURE_OUT" >/dev/null 2>&1 || true
          fi
          captured=1
          break
        fi
        if ! kill -0 "$WINE_PID" 2>/dev/null; then
          break
        fi
        sleep 0.1
      done
      if [ "$captured" -eq 0 ]; then
        xwd -root -silent | convert xwd:- -crop 256x256+0+0 +repage -depth 8 -type TrueColor "PNG24:$CAPTURE_OUT" >/dev/null 2>&1 || true
      fi
      wait "$WINE_PID"
      rc=$?
      cat "$WINE_OUT_LOG"
    else
      timeout -k 5 "$TIMEOUT_S" bwrap \
        --ro-bind "$ROOTFS_DIR" / \
        --dev-bind /dev /dev \
        --proc /proc \
        --tmpfs /tmp \
        "${X11_ARGS[@]}" \
        "${VK_ARGS[@]}" \
        --bind "$PREFIX_DIR" /tmp/wineprefix \
        --setenv HOME /root \
        --setenv DISPLAY "${DISPLAY:-:99}" \
        --setenv WINEPREFIX /tmp/wineprefix \
        --setenv WINEARCH win64 \
        --setenv WINESERVER /usr/lib/wine/wineserver64 \
        --setenv WINELOADER /usr/lib/wine/wine64 \
        --setenv WINEDLLOVERRIDES "d3d9,d3d10core,d3d11,dxgi=n,b;winedbg.exe=" \
        --setenv DXVK_LOG_LEVEL "info" \
        /bin/sh -c "/usr/lib/wine/wine64 \"C:\\\\windows\\\\system32\\\\$PE_NAME\"; rc=\$?; exit \$rc"
      rc=$?
    fi
    bwrap --ro-bind "$ROOTFS_DIR" / --dev-bind /dev /dev --proc /proc --tmpfs /tmp --bind "$PREFIX_DIR" /tmp/wineprefix --setenv HOME /root --setenv WINEPREFIX /tmp/wineprefix --setenv WINEARCH win64 /usr/lib/wine/wineserver64 -k >/dev/null 2>&1 || true
    exit $rc
  ' _ "$ROOTFS_DIR" "$WORK_DIR/prefix" "$PE_NAME" "$ICD_MODE" "$CAPTURE_PNG" "$TIMEOUT_S"
  WINE_RC=$?
  set -e
else
  WINE64_BIN=$(command -v wine64 || command -v wine || true)
  if [ -z "$WINE64_BIN" ]; then
    echo "wine64/wine not found in PATH (pass --rootfs DIR)" >&2
    exit 127
  fi

  set +e
  xvfb-run -a timeout -k 5 "$TIMEOUT_S" bwrap \
    --ro-bind /nix /nix \
    --ro-bind /usr /usr \
    --ro-bind /bin /bin \
    --ro-bind /lib /lib \
    --ro-bind /lib64 /lib64 \
    --dev /dev \
    --proc /proc \
    --tmpfs /tmp \
    --ro-bind /tmp/.X11-unix /tmp/.X11-unix \
    --bind "$WORK_DIR/prefix" "$WORK_DIR/prefix" \
    --setenv WINEPREFIX "$WORK_DIR/prefix" \
    --setenv WINEDLLOVERRIDES "d3d9,d3d10core,d3d11,dxgi=n,b;winedbg.exe=" \
    --setenv DXVK_LOG_LEVEL "info" \
    "$WINE64_BIN" "C:\\windows\\system32\\$PE_NAME"
  WINE_RC=$?
  set -e
fi

exit "$WINE_RC"
