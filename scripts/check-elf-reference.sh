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
cases=(call multiply multiply-flags division division64 atomic atomicpair bitops strings shiftflags vector sign pack float-arithmetic scalar-sqrt packed-sqrt scalar-convert scalarfp simd-compare shuffle pie cpuid stack counter ir-passes df1-rep-mem scalarfp-edge)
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
