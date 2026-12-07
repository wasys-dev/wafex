#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC="$REPO_ROOT/test/fixtures/mmap-sequence-replay.c"
FEX_RUNNER="${FEX_RUNNER:-}"
ELF_BIN="${ELF_BIN:-}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --fex-runner)
      [[ $# -ge 2 ]] || { echo "usage: $0 [--fex-runner CMD] [--elf PATH]" >&2; exit 2; }
      FEX_RUNNER="$2"
      shift 2
      ;;
    --elf)
      [[ $# -ge 2 ]] || { echo "usage: $0 [--fex-runner CMD] [--elf PATH]" >&2; exit 2; }
      ELF_BIN="$2"
      shift 2
      ;;
    *)
      echo "usage: $0 [--fex-runner CMD] [--elf PATH]" >&2
      exit 2
      ;;
  esac
done

TMP_DIR="$(mktemp -d /tmp/fex-mmap-diff-XXXXXX)"
trap 'rm -rf -- "$TMP_DIR"' EXIT

if [[ -z "$ELF_BIN" ]]; then
  ELF_BIN="$TMP_DIR/mmap-sequence-replay"
  timeout -k 5 60 clang -O2 -Wall -Wextra "$SRC" -o "$ELF_BIN"
fi

NATIVE_OUT="$TMP_DIR/native.out"
timeout -k 5 30 "$ELF_BIN" >"$NATIVE_OUT"
echo "=== Native Linux x86-64 ==="
cat "$NATIVE_OUT"

if [[ -z "$FEX_RUNNER" ]]; then
  echo "FEX_RUNNER not set; skipping FEX-Wasm64 comparison."
  exit 0
fi

FEX_OUT="$TMP_DIR/fex.out"
timeout -k 5 60 $FEX_RUNNER "$ELF_BIN" >"$FEX_OUT"
echo "=== FEX-Wasm64 ==="
cat "$FEX_OUT"

python3 - "$NATIVE_OUT" "$FEX_OUT" <<'PY'
import re, sys

def parse(path):
    rows = {}
    for line in open(path, encoding="utf-8", errors="replace"):
        if not line.startswith("SEQ="):
            continue
        m = re.match(r"SEQ=(\d+)\s+op=(\S+)\s+.*err=(\S+)\s+above47=(\S+)\s+overlap=(\S+)", line)
        if m:
            rows[int(m.group(1))] = {
                "op": m.group(2),
                "err": m.group(3),
                "above47": m.group(4),
                "overlap": m.group(5),
                "line": line.strip(),
            }
    return rows

nat = parse(sys.argv[1])
fex = parse(sys.argv[2])
for seq in sorted(set(nat) | set(fex)):
    n = nat.get(seq)
    f = fex.get(seq)
    if n is None or f is None or (n["err"], n["above47"], n["overlap"]) != (f["err"], f["above47"], f["overlap"]):
        print(f"FIRST_DIFF seq={seq}")
        print(f"  native: {n['line'] if n else '<missing>'}")
        print(f"  fex   : {f['line'] if f else '<missing>'}")
        sys.exit(1)
print("MMAP_REPLAY_NO_DIFF")
PY
