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

# The expected vector results are embedded in the fixture; the host need not implement AVX2.
"$compiler" --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none \
  "$prototype_dir/test/fixtures/elf-avx2-variable-shift.S" -o "$temporary/avx2-variable-shift"
"$node_binary" "$prototype_dir/test/run-elf.mjs" "$probe" "$temporary/avx2-variable-shift" \
  | grep -Fx 'X86_AVX2_VARIABLE_SHIFT_OK'

# Native signal handling also covers the exact #DE threshold and saved RIP.
"$compiler" --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none \
  "$prototype_dir/test/division-narrow-regression.S" -o "$temporary/narrow-div"
timeout 5 "$temporary/narrow-div"

for variant in DIVIDE_ZERO DIVIDE_OVERFLOW DIVIDE_SIGNED_MIN; do
  "$compiler" --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none -D"$variant" \
    "$prototype_dir/test/fixtures/elf-divide-fault.S" -o "$temporary/fault-div"
  rip=$(nm "$temporary/fault-div" | awk '$3 == "fault_instruction" {print "0x" $1}')
  rax=0x123456789abcdef0
  if [[ $variant == DIVIDE_SIGNED_MIN ]]; then rax=0x8000000000000000; fi
  "$node_binary" "$prototype_dir/test/run-elf.mjs" "$probe" "$temporary/fault-div" \
    "--expect-fault=8,0,1,$rip" "--expect-fault-rax=$rax"
  echo "ELF $variant checked #DE, fault RIP and original RAX"
done

# New independent SSE2 / native x86 fixtures can opt in by filename.
# ISA-specific self-checks requiring additional host features stay separate.
cases=(call multiply division division64 atomic atomicpair bitops strings shiftflags vector sign pack float-arithmetic scalar-sqrt packed-sqrt scalar-convert scalarfp simd-compare shuffle pie cpuid stack counter ir-passes df1-rep-mem scalarfp-edge)
for path in "$prototype_dir"/test/fixtures/elf-native-*.S; do
  [[ -f $path ]] || continue
  name=${path##*/elf-}
  cases+=("${name%.S}")
done
for name in "${cases[@]}"; do
  if [[ $name == multiply ]]; then
    # This fixture tests instruction lowering directly, independently of
    # whether the probe advertises AVX2 in its conservative CPUID profile.
    "$compiler" --target=x86_64-unknown-linux-gnu -DWAFEX_DIRECT_LOWERING_PROBE=1 -nostdlib -static -Wl,--build-id=none \
      "$prototype_dir/test/fixtures/elf-avx2-mulhi.S" -o "$temporary/avx2-mulhi"
    "$node_binary" "$prototype_dir/test/run-elf.mjs" "$probe" "$temporary/avx2-mulhi"
    echo 'AVX2 PMULHW/PMULHUW split-lane checks passed'
  fi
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
  if [[ $name == shiftflags ]]; then
    "$compiler" --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none \
      "$prototype_dir/test/fixtures/elf-avx2-scalar-shift.S" -o "$temporary/avx2-scalar-shift"
    "$node_binary" "$prototype_dir/test/run-elf.mjs" "$probe" "$temporary/avx2-scalar-shift"
    echo 'AVX2 shared scalar count checks passed'
  fi
  printf 'ELF %s native and Wasm-block execution agree\n' "$name"
done

"$compiler" --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none \
  "$prototype_dir/test/fixtures/elf-bmi2-bitops.S" -o "$temporary/bmi2"
if grep -qw bmi2 /proc/cpuinfo; then
  "$temporary/bmi2"
fi
"$node_binary" "$prototype_dir/test/run-elf.mjs" "$probe" "$temporary/bmi2"
echo 'ELF BMI2 mask and alias checks passed through Wasm blocks'

"$compiler" --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none \
  "$prototype_dir/test/fixtures/elf-bmi2-parallel.S" -o "$temporary/bmi2-parallel"
if grep -qw bmi2 /proc/cpuinfo; then
  "$temporary/bmi2-parallel"
fi
"$node_binary" "$prototype_dir/test/run-elf.mjs" "$probe" "$temporary/bmi2-parallel"
echo 'ELF BMI2 contiguous and sparse checks passed through Wasm blocks'

# VEX dot products are not available on every x86 host. Check the embedded
# expected results in Wasm, without executing these opcodes on the runner.
for name in vector-dot vector-dot-word; do
  "$compiler" --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none \
    "$prototype_dir/test/fixtures/elf-$name.S" -o "$temporary/$name"
  "$node_binary" "$prototype_dir/test/run-elf.mjs" "$probe" "$temporary/$name"
  printf 'ELF %s expected values agree in Wasm blocks\n' "$name"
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
  if ! WAFEX_TRACE_GUEST_FAULT_IR=1 "$node_binary" "$prototype_dir/test/run-elf.mjs" \
    "--expect-fault=11,14,1,$fault_rip" --expect-fault-error=6 --expect-fault-cf=1 \
    "--initial-gprs=$initial_gprs" "--expect-fault-gprs=$expected_gprs" \
    "$probe" "$executable" >"$temporary/$name.wasm.stdout" 2>"$temporary/$name.wasm.stderr"; then
    cat "$temporary/$name.wasm.stderr" >&2
    exit 1
  fi
  cat "$temporary/$name.wasm.stderr"
  printf 'ELF %s preserved fault state\n' "$atomic_case"
done
