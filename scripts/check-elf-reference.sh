#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
prototype_dir="$(cd -- "$script_dir/.." && pwd)"
probe="${1:?pass the native WasmIRProbe executable}"
compiler="${FEX_NATIVE_CLANG:-clang}"
node_binary="${FEX_NODE:-node}"
temporary="$(mktemp -d /tmp/fex-elf-reference.XXXXXX)"
trap 'rm -rf -- "$temporary"' EXIT

for name in call multiply division division64 atomic atomicpair bitops strings shiftflags vector sign pack float-arithmetic scalar-sqrt packed-sqrt scalar-convert scalarfp simd-compare shuffle pie cpuid stack counter; do
  link_mode=-static
  if [[ $name == pie ]]; then
    link_mode=-static-pie
  fi
  "$compiler" --target=x86_64-unknown-linux-gnu -nostdlib "$link_mode" -Wl,--build-id=none \
    "$prototype_dir/test/fixtures/elf-$name.S" -o "$temporary/$name"
  "$temporary/$name" >"$temporary/$name.native.stdout"
  if ! "$node_binary" "$prototype_dir/test/run-elf.mjs" "$probe" "$temporary/$name" \
    >"$temporary/$name.wasm.stdout" 2>"$temporary/$name.wasm.stderr"; then
    cat "$temporary/$name.wasm.stderr" >&2
    exit 1
  fi
  cmp "$temporary/$name.native.stdout" "$temporary/$name.wasm.stdout"
  cat "$temporary/$name.wasm.stderr"
  printf 'ELF %s native and Wasm-block execution agree\n' "$name"
done

# Guest-page faults must retain every pre-instruction register and flag. Each
# mode uses the same tiny source fixture so scalar CMPXCHG widths, CMPXCHG8B/
# CMPXCHG16B, XCHG, and XADD all exercise the helper's early fault exit.
nm_binary="${FEX_NATIVE_NM:-nm}"
initial_gprs='rbp:0x1122334455667788,rbx:0xaabbccddeeff1020,rcx:0x3132333435363738,rdx:0x4142434445464748,rsi:0x5152535455565758,r13:0x10000000'
for atomic_case in CMPXCHG8 CMPXCHG16 CMPXCHG32 CMPXCHG64 CMPXCHG8B CMPXCHG16B XCHG XADD; do
  name="atomic-fault-${atomic_case,,}"
  executable="$temporary/$name"
  "$compiler" --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none \
    -Wl,-e,_start -Wl,-Ttext=0x400000 -D"TEST_${atomic_case}" \
    "$prototype_dir/test/fixtures/elf-atomic-fault-state.S" -o "$executable"
  fault_rip="$("$nm_binary" -n "$executable" | awk '$3 == "fault_site" { print "0x" $1; exit }')"
  if [[ -z "$fault_rip" ]]; then
    printf 'missing fault_site symbol in %s\n' "$executable" >&2
    exit 1
  fi
  case "$atomic_case" in
    CMPXCHG8|CMPXCHG16|CMPXCHG32|CMPXCHG64)
      expected_gprs='rax:0x1122334455667788,rbp:0x1122334455667788,rbx:0xaabbccddeeff1020,rcx:0x3132333435363701,r13:0x10000000'
      ;;
    CMPXCHG8B|CMPXCHG16B)
      expected_gprs='rax:0x1122334455667788,rdx:0x5152535455565758,rbp:0x1122334455667788,rsi:0x5152535455565758,rbx:0xaabbccddeeff1020,rcx:0x3132333435363701,r13:0x10000000'
      ;;
    XCHG|XADD)
      expected_gprs='rbx:0x1122334455667788,rbp:0x1122334455667788,rcx:0x3132333435363701,r13:0x10000000'
      ;;
  esac
  if ! "$node_binary" "$prototype_dir/test/run-elf.mjs" \
    "--expect-fault=11,14,1,$fault_rip" --expect-fault-error=6 --expect-fault-cf=1 \
    "--initial-gprs=$initial_gprs" "--expect-fault-gprs=$expected_gprs" \
    "$probe" "$executable" >"$temporary/$name.wasm.stdout" 2>"$temporary/$name.wasm.stderr"; then
    cat "$temporary/$name.wasm.stderr" >&2
    exit 1
  fi
  cat "$temporary/$name.wasm.stderr"
  printf 'ELF %s preserved fault state\n' "$atomic_case"
done
