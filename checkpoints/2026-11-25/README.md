# Private resumption checkpoint

Canonical FEX remains at `7761056c1`. The JIT implementation stays in this
repository. Core-only SDK configuration now accepts `--build-thunks OFF`
without requiring a host generator. Thunk-enabled builds still require the
native tool. The zlib bridge adds the compressed offsets
`gzoffset` and `gzoffset64` with the upstream symbol versions. The TUN and
loop ioctl conversion candidates live in the private HLE sources. They
passed leaf checks and still require Wasm-specific routing by the consuming
FEX syscall entry points and execution with the target SDK.

The host CMake build used the regular standalone entry and passed CTest.
Its emitted pair of modules completed 5,000,000 cross-generation tail calls
in Node v25.9.0 using shared memory64 and table64. Separately, the archived
proc-openat2 x86 static PIE initramfs was digest-checked and rerun under the
fixed Linux `10e7181` and runtime `8bd2298`. It matched guest output and exit
status 7, and the runner exited successfully after shutdown. That run uses
the archived binary. Rebuilding the current canonical source with the
Linux64-ABI SDK and running it in both environments remains necessary.

Native thunkgen was rebuilt from the canonical FEX source with both LLVM 18
and LLVM 22. The latter executable and its isolated tool prefix are currently
under `/tmp/fex-native-thunkgen-canonical-llvm22-overlay` and
`/tmp/fex-llvm22-packages.4UVlt3`. The build used `--jobs 2`. The three
LLVM 22.1.8 development packages used to supplement the installed toolchain
are preserved with verified SHA-256 digests under
`/mnt/p/codex-recovery/linux-wasm-20261114/2026-11-25-native-thunkgen-debs`.
The exact Node replay log is retained in the same recovery root.

Public SDK export run `45527376414` was started from distro `dabbc19` for
profile `linux64-abi-dynamic-wasm64` with runtime assets. It was still building
at checkpoint time. Keep private source and logs out of public build inputs.
