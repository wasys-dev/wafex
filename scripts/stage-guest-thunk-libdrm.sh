#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

package_version='2.4.125-1ubuntu0.1~24.04.2'
package_name="libdrm-dev_${package_version}_amd64.deb"
package_url="https://archive.ubuntu.com/ubuntu/pool/main/libd/libdrm/${package_name}"
package_sha256='ffc5f987e5361a1acd7337b9b4e32e3993901453e179f275ce9a338c8004f1a8'
output_dir=''
deb_file=''

usage() {
  cat <<'EOF'
Usage: stage-guest-thunk-libdrm.sh --output-dir PATH [--deb-file PATH]

Stage the pinned Ubuntu amd64 libdrm development package for x86 guest thunk
parsing. The package is extracted without installing it on the host. The
result includes the package's copyright file, a package/hash manifest, and a
pkg-config overlay whose include paths point into the staged root.
EOF
}

while (($#)); do
  case "$1" in
  --output-dir | --deb-file)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    case "$1" in
    --output-dir) output_dir="$2" ;;
    --deb-file) deb_file="$2" ;;
    esac
    shift 2
    ;;
  -h | --help)
    usage
    exit 0
    ;;
  *)
    printf 'unknown argument: %s\n' "$1" >&2
    usage >&2
    exit 2
    ;;
  esac
done

if [[ -z $output_dir ]]; then
  printf '%s\n' '--output-dir is required' >&2
  usage >&2
  exit 2
fi

for command_name in realpath dpkg-deb sha256sum cut grep pkg-config; do
  command -v "$command_name" >/dev/null || {
    printf 'required command is missing: %s\n' "$command_name" >&2
    exit 2
  }
done

output_dir="$(realpath -m -- "$output_dir")"
case "$output_dir/" in
/tmp/*) ;;
*)
  printf 'staging directory must be under /tmp: %s\n' "$output_dir" >&2
  exit 2
  ;;
esac
if [[ $output_dir == /tmp || $output_dir == *[[:space:]]* ]]; then
  printf 'staging directory must be below /tmp and contain no whitespace: %s\n' "$output_dir" >&2
  exit 2
fi

mkdir -p -- "$output_dir"
stage_root="$output_dir/root"
if [[ -n $deb_file ]]; then
  deb_file="$(realpath -e -- "$deb_file")"
  if [[ ! -f $deb_file || -d $deb_file ]]; then
    printf 'package input is not a regular file: %s\n' "$deb_file" >&2
    exit 2
  fi
else
  for command_name in curl; do
    command -v "$command_name" >/dev/null || {
      printf 'required command is missing: %s\n' "$command_name" >&2
      exit 2
    }
  done
  deb_file="$output_dir/$package_name"
  if [[ ! -f $deb_file ]]; then
    tmp_deb="$deb_file.tmp"
    trap 'rm -f -- "$tmp_deb"' EXIT
    curl --fail --location --retry 3 --connect-timeout 15 --max-time 180 --silent --show-error \
      --output "$tmp_deb" "$package_url"
    mv -- "$tmp_deb" "$deb_file"
  fi
fi

actual_sha256="$(sha256sum -- "$deb_file" | cut -d ' ' -f 1)"
if [[ $actual_sha256 != "$package_sha256" ]]; then
  printf 'libdrm package SHA256 mismatch: expected %s, got %s\n' \
    "$package_sha256" "$actual_sha256" >&2
  exit 1
fi

package_fields="$(dpkg-deb -f "$deb_file" Package Version Architecture)"
if [[ $package_fields != $'Package: libdrm-dev\nVersion: 2.4.125-1ubuntu0.1~24.04.2\nArchitecture: amd64' ]]; then
  printf 'unexpected libdrm package identity:\n%s\n' "$package_fields" >&2
  exit 1
fi

mkdir -p -- "$stage_root"
dpkg-deb -x "$deb_file" "$stage_root"
pc_file="$stage_root/usr/lib/x86_64-linux-gnu/pkgconfig/libdrm.pc"
header_file="$stage_root/usr/include/xf86drm.h"
copyright_file="$stage_root/usr/share/doc/libdrm-dev/copyright"
if [[ ! -f $pc_file || ! -f $header_file || ! -f $copyright_file ]]; then
  printf '%s\n' 'staged libdrm package is missing required pkg-config, header, or copyright files' >&2
  exit 1
fi

staged_pc="$output_dir/pkgconfig"
mkdir -p -- "$staged_pc"
sed "s|^prefix=/usr$|prefix=$stage_root/usr|" "$pc_file" >"$staged_pc/libdrm.pc"
if ! grep -Fxq "prefix=$stage_root/usr" "$staged_pc/libdrm.pc"; then
  printf '%s\n' 'failed to rewrite libdrm.pc prefix to the staged package root' >&2
  exit 1
fi

cat >"$output_dir/manifest.txt" <<EOF
Package: libdrm-dev
Version: $package_version
Architecture: amd64
URL: $package_url
Package SHA256: $actual_sha256
Copyright/license metadata: root/usr/share/doc/libdrm-dev/copyright
Headers: root/usr/include
Pkg-config overlay: pkgconfig/libdrm.pc
Pkg-config version: $(sed -n 's/^Version: //p' "$staged_pc/libdrm.pc")
EOF

printf 'Staged package: %s\n' "$package_fields"
printf 'Package SHA256: %s\n' "$actual_sha256"
printf 'Staged header: %s\n' "$header_file"
printf 'Pkg-config directory: %s\n' "$staged_pc"
printf 'pkg-config --cflags libdrm: '
PKG_CONFIG_PATH="$staged_pc${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" pkg-config --cflags libdrm
printf 'Manifest: %s\n' "$output_dir/manifest.txt"
