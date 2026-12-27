# Linux glibc memory probes

This directory contains three independent x86-64 Linux executables:

- `memcpy_shapes.elf` checks and times memcpy sizes and alignments.
- `memchr_shapes.elf` checks offsets 0 through 63, boundary lengths, match positions, and input ends guarded by `PROT_NONE`, then times four search shapes.
- `guard_grouped.elf` links `guard.c` with `grouped.S` to verify grouped load/store fault behavior at guard pages.

Run from the repository root on Linux x86-64 with GCC and Python 3:

```sh
python3 test/libc-memory/run.py --output-dir "$RUNNER_TEMP/libc-memory"
```

The runner builds distinct PIE ELF binaries in the requested output directory. It launches every binary as a child process, so none can run as PID 1. Each child receives the same tunables used by the SSE probe:

```text
GLIBC_TUNABLES=glibc.cpu.hwcaps=-AVX2,-AVX512F,-AVX512VL,-AVX512BW,-AVX_Fast_Unaligned_Load,-Fast_Unaligned_Copy
```

The memcpy and memchr workloads each run twice. The runner checks their strict final PASS lines and verifies that `dlsym` returned the same libc body reported by `dladdr`. It compares the selected IFUNC offset and first 24 code bytes across the two runs, without assuming a fixed offset for any runner's glibc. The grouped guard-page executable must also exit successfully with its final PASS line.

The output directory receives the PIE binaries, each workload's captured stdout, `RESULTS.txt`, and `SHA256SUMS`. Any nonzero exit, stderr output, missing PASS marker, malformed IFUNC report, or IFUNC change between runs fails the command.

All files in this directory are MIT licensed.
