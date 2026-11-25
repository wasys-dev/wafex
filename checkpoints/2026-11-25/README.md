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

## Native IR probe and runtime semantics

FEX `0c6a75f3e` registers the result class for both Wasm load IR instructions
when the native probe runs shared register allocation. The private JIT links
the Wasm host feature policy into that probe and its memory adapter selection
covers normalized guest load instructions. The canonical native probe linked
with Clang 22.1.8 and the 23 ELF comparisons passed in Node v25.9.0, including
integer, atomic, SIMD, string and floating-point instructions. The probe's
syscall and guest-memory references remain development fixtures. The run log
is retained as `2026-11-25-current-native-ir-probe-memory-adapters.log` in
the recovery root.

Two independent Chrome 153.0.8010.36 runs on an isolated local page each
executed 5,000,000 cross-generation tail calls in the emitted Wasm modules,
checked the returned value and shared memory, and closed the browser session.
The page, module digests and evidence are in `2026-11-25-chrome-jit-tail-chain`.

The private software address space now publishes the successful prefix of
`mprotect` when a later page is unmapped or outside its maximum permissions.
`REP STOS` stores the remaining count and offset at a fault so completed
elements are not replayed. Native reference cases passed for both changes.
The generated STOS code additionally passed forward and backward fault
injection under the production lowering in Node; real Linux/Wasm signal
delivery remains to be exercised. The SDK build uses one shared memory limit
for the linker and vmsplice fault sentinel, and supports `--software-mappings ON`.
The x86 zlib guest DSO and consumers built with the real thunkgen for
`gzfread` and `gzfwrite`; Wasm-side validation remains pending.

The private mapping path also accepts an ordinary in-place `mremap` shrink
when the removed suffix spans VMA boundaries and holes. The native syscall
reference and production mapping tests exercised suffix removal and rollback
on allocation failure. The Linux launcher accepts an explicit CPU count and
keeps one CPU by default. Guest zlib now opens `gzopen` and `gzopen64` paths
through the x86 process's filesystem and passes the resulting descriptor to
the existing host stream path. The native thunk build verified both symbol
versions, open flags, errno and descriptor ownership. These paths still need
target acceptance with the Wasm SDK.

`REP MOVSB` materializes the remaining count and both offsets after a load
or store fault. The native reference validates the signal frame and restart.
The native FEX probe emitted the corresponding Wasm block. Node v25.9.0
injected memory faults after two completed bytes and checked RIP, RCX, RSI,
RDI and restart without replay for both directions and both fault sites.
The input, generated module, manifest and runner are in
`2026-11-25-rep-movs` in the recovery root. Signal delivery and compatibility
mode still require target-side validation.

## Archived ELF browser replay and device routing

Chrome 153.0.8010.36 replayed the same archived `proc-openat2` initramfs
used for the Node check, with Linux `10e7181` and runtime `8bd2298`.
The browser module copies resolve the bundled bytes library by relative
URL. A first attempt had a renderer crash. The retry on the same page
verified exact x86 program output, exit status 7, one pass marker per boot,
and `machine.closed` for two successive boots. The browser session was
closed. The replay page, digests and logs are in
`2026-11-25-fex-proc-browser` in the recovery root.

FEX `f8ab1b8b3` routes six loop block-device commands and three TUN
commands to the existing private adapters at the normal ioctl entry points.
The routing is gated for Wasm64 and covers x86-64 and i386 argument layouts.
The UAPI encodings and native and Wasm-gated C++ syntax were checked.
Actual execution with the current SDK remains pending.

The private zlib Thunk at `636c00b` supports `inflateSync` and
`inflateSyncPoint`. Native thunkgen built the x86-64 DSO and consumer and
both APIs had the pinned zlib Base symbol version. The pinned zlib reference
and the production bridge with nonidentity test addresses verified recovery
after a corrupt block, preservation of the completed output, and correct
input progress through a split full-flush marker. Wasm host and target
execution remain pending.
