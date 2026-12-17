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

## Rootless SDK import and additional application paths

Private build entry `dad67bf` imports the public SDK export into a caller-owned
temporary Nix store using rootless bubblewrap. Pass the extracted official
Nix distribution, a private state directory, the export manifest and its
full distro revision to `scripts/run-with-sdk-closure.py`. The explicit command
after `--` sees the fixed SDK and runtime paths through
`FEX_WASM64_SDK_ROOT` and `FEX_WASM64_RUNTIME_ASSETS`. The normal
`build-fex-sdk-wasm64.sh` already reads the SDK variable. Pass the runtime
path explicitly to `run-linux-fex.sh`. The isolated store also holds the
writable compiler cache.

Nix 2.34.9 was unpacked from the official
`nix-2.34.9-x86_64-linux.tar.xz`. The archive SHA256 is
`e8912e087582b3799e0e5a6b06f9d63386c54821f77ad4de3b9b748736ad364e`.
A real two-output test closure was imported twice with the final bootstrap
entry. It executed the fixture compiler, read the runtime output, and
retained access to CMake and the native thunkgen. The host `/nix` remained
absent. The production SDK export `45527376414` was still building.

Private JIT `456e54d` and FEX `86be6d8e9` carry the loop resize and
sector-size commands through the normal Wasm64 ioctl path. GCC and Clang
validated the complete scalar width and native invalid-fd result. The local
user lacks access to `/dev/loop-control` for a native positive test.

Private zlib now supports `inflatePrime` and `inflateMark` at
`b870068`, with versioned link coverage at `83d1bfb`. The production
bridge and pinned zlib references validated bit-level restart and signed
marks, including negative sentinels. Target Wasm execution remains pending.

## Shared runtime bundles and long string operations

Launcher `859e1ac` can assemble a bundle with `--prepare-only`. Its output
lists the absolute initramfs path and the optional effective disk path.
The same initramfs can be supplied directly to the Node runner and the
private browser fixture at `7a32058`. The browser fixture serves only the
specified artifacts on loopback. Its two-boot gate verifies the exact
program marker, one pass each, `machine.closed` and device shutdown.
Chrome 153.0.8010.36 passed both rounds with the archived `proc-openat2`
bundle, Linux `10e7181` and runtime `8bd2298`. The kernel JS input was
digest-matched to the original archived files, including the bare package
imports rewritten by the server. Evidence is in
`2026-11-25-private-browser-fixture` in the recovery root.

JIT `58b3ddb` yields to the dispatcher between chunks of at most 1024
completed elements in REP MOVS and STOS with single-stepping inactive.
It restores the pending RIP, count and pointers before the dispatcher's
poll. Recompiled native FEX IR produced the tested Wasm functions.
In Node v25.9.0, both byte operations and directions yielded twice and
performed exactly 2051 stores without replay. The fault/restart fixtures
also passed with the updated emitter. The qword probe verified a fault
after a yield and tested that nonzero packed TF retains the existing step
path. These probes use reference memory imports. Current-source FEX
cross-building and Linux signal delivery at the new boundary remain pending.
Generated Wasm, the input ELFs and evidence are in `2026-11-25-rep-cooperative`.

## Browser disks and host syscall words

Browser fixture `bd2ae61` accepts the prepared bundle's optional disk.
Pass `--disk-image` for the kernel's read-only snapshot device or
`--data-ext4` for an independent writable copy on each boot. The fixture
accepts sector-aligned images up to 64 MiB. With Linux `10e7181` and
runtime `8bd2298`, a small Wasm64 Linux program mounted ext4 and verified
the seed bytes in both Node modes. Chrome 153.0.8010.36 passed two rounds
per mode. It verified write refusal on the snapshot, and on the writable
disk it created a file exclusively, wrote, called fsync, read it back,
and unmounted. Each round awaited the machine and all three devices. The
second writable round successfully recreated the same file and the source
image digest stayed unchanged. The test exercises the real Linux disk
path, with full FEX application execution against it still pending.
Inputs and logs are in `2026-11-25-browser-ext4`.

Private change `4f2b629` routes 113 short raw syscall invocations through a
typed six-word helper across 54 adapters. The pinned musl variadic reader
consumes six `long` values regardless of the syscall number. GCC and Clang
host tests observed all six values through interposition and verified a real
`getpid` result. A small Wasm64 probe linked the pinned musl `syscall.c`
with a recording backend and passed in Node, preserving negative and high
64-bit values and zero padding. Native representative scheduling and IPC
tests also passed. The Wasm probe uses the stock compiler and an isolated
recording backend. Target execution with the production Linux64 SDK
remains pending. The probe is in `2026-11-25-host-syscall-words`.

## Dual-CPU browser boots and file-copy coherence

Browser launcher `d58e28f` forwards `--cpus` on every boot. With archived
Linux `10e7181` and runtime `8bd2298`, a Wasm64 program checked that
`/proc/stat` had exactly CPU 0 and CPU 1. Node completed the run and both
Chrome 153.0.8010.36 rounds independently verified the CPU lines, one pass
marker and machine/device shutdown. The initial archive and evidence are
in `2026-11-25-browser-smp`. This verifies the Linux boot environment for
future hosted thread tests.

Private `595ad85` adds destination mapping refresh for `copy_file_range`
when the output offset is implicit. A single Linux syscall consumes the
shared descriptor position. The mapping transaction flushes dirty source
bytes before the copy and refreshes populated destination aliases and
invalidates their executable ranges. GCC and Clang static x86 references
confirmed the shared position, shared and clean private views, preservation
of a private COW page, and re-execution of the updated code. The Wasm-gated
source passed Clang syntax with generated FEX headers. The existing
unpositioned path still leaves some EOF growth cases to the host operation.
An instrumented native run linked the production mapping and copy
adapters and used the real Linux syscall. It verified one six-word call
with a null output offset, destination alias refresh and executable range
invalidation after unlocking. The probe and output are in
`2026-11-25-copy-range-production`. Full target validation awaits the SDK.

Private zlib `1a3ac53` adds CRC32 and Adler-32 checksum combination and
their 64-bit forms. The x86-64 thunk and consumer built with native
thunkgen and have the pinned ELF symbol versions. Native comparisons
matched checksums of concatenated segments, including a virtual 4 GiB
suffix. Target Wasm host linkage and execution remain pending.

## Prepared browser bundles and ioctl adapters

JIT `93618a8` lets `run-linux-fex.sh --prepare-only --bundle-manifest`
record the prepared initramfs, the selected kernel package and optional
disk. The browser launcher consumes that manifest through local files.
Packaging and HTTP round-trip checks covered no disk, snapshot and
writable ext4. A manifest using the digest-checked archived proc-openat2
bundle booted twice in Chrome 153.0.8010.36 with Linux `10e7181` and
runtime `8bd2298`. Both rounds matched the x86 program output and exit
status 7 and completed machine and device shutdown. The browser session
and server closed. Evidence and input digests are in
`2026-11-25-browser-manifest`. The archive predates this source checkpoint.

JIT `6272dbd` adds reusable CRC composition operators. Native LLVM22
thunkgen built the x86-64 DSO and consumer with `ZLIB_1.2.12` bindings
for all three functions. GCC and Clang checks against pinned zlib 1.3.1
covered operator reuse, an empty suffix and a virtual 4 GiB suffix.

JIT `ebb6b93`, `f946080` and `4d5ba6f` implement loop control add/remove,
TUN persistence and owner/group configuration, and PTY packet-mode
queries. FEX `b956dd2a5` routes the x86-64 and i386 calls through these
adapters only in the Wasm build. GCC and Clang probes exercised real TUN
configuration in isolated native namespaces and PTY packet-mode status
changes. The loop probe exercised signed indexes and all six syscall
words with interposition and checked actual bad-file-descriptor errors.
The host denied opening loop-control, so device creation and removal
still require execution in the target. The updated JIT and FEX sources
still await a full Linux64 SDK build and target tests.

## x87 control state and mapped sendfile

Before JIT `9e1c5e0`, the BCD ELF reached a real FEX IR block where
`FBSTP` read FCW `0x0040` after `FLDCW` had loaded `0x0b7f`.
The normalization pass shared a pooled constant across blocks whose
physical locals had independent lifetimes. Per-use inline operands fixed
the directed rounding mismatch. The rebuilt native IR probe executed 23
core ELF checks in Node. The BCD, control-word readback, stack load,
arithmetic and integer-load fixtures matched native stdout and exit
codes. The probe still uses a syscall reference boundary. Inputs and
logs are in `2026-11-25-x87-control-mask`.

JIT `137a982` synchronizes dirty input mappings and refreshes existing
destination file aliases around regular-file `sendfile`. The kernel
advances the shared file position. A native production probe exercised
the host syscall, shared and clean-private aliases, COW preservation,
executable code invalidation and writeback failure propagation. Pipe
transfers retain source synchronization with the data call outside the
VMA lock. EOF cases follow the existing unpositioned fallback. The probe
and hash-checked logs are in `2026-11-25-sendfile-production`.

JIT `a2f1236` bridges `deflateTune` through the live deflate session.
Native-generation ELF bindings matched `ZLIB_1.2.2.3`, and native
reference and nonidentity-address probes verified changed compressed
bytes with successful decompression. JIT `301d152`, `e30e4c3` and
`36f329c` support TAP virtio header sizing, terminal flush/flow/break
and loop direct I/O, with Wasm-gated FEX routing in `09ca16c7f`. Native
PTY and TAP operations passed, and the loop argument was checked
through syscall interposition. The latest target builds remain separate.

JIT `589f1a5` resolves the browser manifest's Nix paths against the
caller-selected private store. The archived x86 static PIE replay from a
staged store layout on Chrome completed twice with exact output and exit
7, with machine/device shutdown in both runs. Evidence is in
`2026-11-25-browser-private-store`. Public SDK run `45527376414` published
both the closure and the matching kernel bundle for distro `dabbc19`.

## Scalar SSE and half-precision execution

The native IR frontend initially omitted virtual MXCSR metadata for some
scalar predicates, and used the ARM rounding-state path for packed
F32-to-F16. FEX `5b7251907` uses the selected backend's virtual MXCSR
feature for those existing paths. JIT `61146f0` connects the probe's
typed half conversion import to the real production C++ helper. With
both changes, the narrow scalar compare, unordered scalar compare,
half widening and half narrowing ELF fixtures matched native stdout
and exit status in Node. All 23 core ELF differential checks also
passed. Isolated compare probes checked the unmasked exception RIP,
trap number, MXCSR and preserved destination. The Linux signal-handler
fixture requires actual syscall delivery for `rt_sigaction` and remains
pending. Logs are in `2026-11-25-scalar-sse-f16c`.

JIT `70a64d9` adds `deflatePrime` through the managed zlib stream session.
Native LLVM22 thunkgen verified `ZLIB_1.2.0.8`. The native reference and
nonidentity-address production leaf composed a raw stream at a non-byte
boundary and decompressed it successfully. JIT `47758f4` and `261e85a`
add TUN send-buffer size and loop backing-FD requests, routed on Wasm in
FEX `a6d3e13ca`. Native dual-queue TAP and loop machine-word tests passed.
Current-source Wasm device and library execution remain pending.

A native shared-pipe exercise showed that pipe-to-file splice can wait on
the pipe mutex even with `SPLICE_F_NONBLOCK`. A concurrent splice to a full
blocking socket holds that mutex. Mapped-destination refresh therefore
requires a design that keeps the host splice outside the VMA lock and
preserves writes and mapping changes during the unlocked interval.

The SDK download and queued build use a frozen source snapshot containing
FEX `09ca16c7f` and JIT `db2402f`. Source revisions and the matching
kernel export manifest are in `2026-11-25-production-sdk-45527376414`.
Subsequent source changes require their own target build record.

## Addr32 REP and exact Node bundle replay

FEX `418a00d5b` and JIT `e9b23e0` select ECX-width REP counters for
long-mode addr32 SCAS, CMPS and LODS in the Wasm backend. Native checks
showed that zero-count SCAS/CMPS clear the upper count bits while
preserving flags and indices. Zero-count LODS preserves the count and
index. A successful iteration uses the address-size-selected count
and zero-extends the updated indices. The original ELF diverged before
the fix and now exits 0 in both native x86 and the FEX IR/Node Wasm
probe. The new six-case fixture and all 23 core comparisons also pass.
These runs use the probe syscall boundary. Logs are in
`2026-11-25-addr32-rep`.

JIT `30e07d9` adds a Node entry that consumes the same manifest as the
browser launcher. It checks that the recorded Wasm and bytes files
belong to the selected kernel package. Writable ext4 gets its own
temporary copy per boot. Actual Node 25.9.0 runs with archived Linux
`10e7181` and runner `8bd2298` completed one read-only and two writable
ext4 rounds. Each emitted the exact stage and one pass marker and
exited after cleanup. The source image digest stayed fixed. An older
direct proc-openat2 run reached `/init` and timed out on the same machine.
The ext4 success is independent of that archived FEX binary's result.
Logs are in `2026-11-25-node-bundle-replay`.

JIT `93bc434` adds pinned zlib `inflateValidate` with the
`ZLIB_1.2.9` binding. Native and nonidentity bridge tests exercised zlib
and gzip validation before and after toggling. JIT `764aa1c` and FEX
`51bfd8908` route `TUNSETQUEUE`, with real dual-queue native TAP
detach and attach checks for both x86 ABIs. Current Wasm runtime
validation remains pending for these library and device additions.

## Addr32 single transfers and table usage

FEX `c95842dcb` enables long-mode non-REP addr32 MOVS/STOS for the
Wasm backend. JIT fixture `ff711cf` matched native x86 and Node Wasm on
forward/backward copies and stores, including a separate FS source
base and 32-bit index wrap. The 23 core ELF comparisons passed. A
native comparison also established that REP MOVS/STOS truncate their
participating indices and count on zero-count completion and before an
initial access fault. Reference sources and logs are in
`2026-11-25-addr32-move`.

JIT `bec2f13` forwards `inflateCodesUsed` to the managed zlib stream.
Native thunkgen verified the `ZLIB_1.2.9` binding. Native and
nonidentity bridge checks covered fixed and dynamic tables, reset and
the unsigned error result. Wasm-side library acceptance remains pending.

The fixed SDK build is followed by a Node static PIE smoke run and two
Chrome boots gated on that Node result. Both engines use the same
initramfs manifest. The native reference for the separate
proc-maps/openat2 fixture emits `PROC_MAPS_OPENAT2_OK` and exits 7.

FEX `77fba0607` and JIT `249904e` complete the addr32 REP MOVS/STOS
path through typed Wasm IR. The loop advances 32-bit offsets after a
completed store and adds segment bases at each access. The native x86
and Node Wasm fixture agrees on zero-count output, both directions,
FS source addressing and 32-bit wrap. The 2051-element copy and
2053-element fill each yielded with 2048 then 1024 elements remaining,
with exact next indices. Three initial-fault fixtures verified the
faulting RIP and pending registers through the probe memory adapters.
All 23 core ELF comparisons also passed. Logs and temporary probe
sources are in `2026-11-25-addr32-rep-move`. The frozen SDK smoke
snapshot predates this pair of commits.

## LODS segment overrides and retained inflate history

FEX `b3c51a41b` passes decoded FS and GS source overrides to the Wasm
long-mode LODS paths. JIT fixture `69282c7` ran as the same static PIE
on native x86 and through actual FEX IR on Node Wasm. Both exited 0.
The five cases cover single and repeated loads, forward and backward
direction, address truncation and full-width indices, and preserved
flags. All 23 core differential checks also passed. The probe handles
the exit syscall outside the target kernel.

JIT `0134fad` exposes `inflateResetKeep@ZLIB_1.2.5.2` on the managed
stream. Native zlib 1.3.1 and a nonidentity production bridge both
decoded a subsequent raw block using the retained dictionary. The
ordinary reset discarded the dictionary. The actual native thunkgen
and guest link verified symbol versioning. The target execution of
this revision remains pending.

The SDK artifact was resumed and verified by SHA-256. The full
`BUILD_THUNKS=ON` configuration stopped at its required desktop
OpenGL dependency. The fixed source build now uses the normal HostLibs
component selector with `libfex_thunk_test`. An independent native
build produced the x86 guest thunk and linked the static PIE scalar
consumer. Reproduction records are in `2026-11-25-lods-inflate-reset-keep`
and `2026-11-25-production-sdk-45527376414`.

## Production Linux64 SDK execution

The FEX provider link on the frozen sources exposed missing references
to both SysV shared memory mapping entry points. JIT `8122342` adds
their existing implementation to the LinuxEmulation source list.
The build used FEX `09ca16c7f`, JIT `db2402f` with that one-line
overlay, the verified SDK from distro `dabbc19`, and software mappings
enabled. Both FEX and FEXServer linked.

The matching Linux/Wasm runtime under Node 24.18.0 executed the static
x86-64 PIE smoke program and a separate native-built static PIE that
reads /proc/self/maps and calls openat2. The expected output sidecar and
x86 ELF digests were checked in the actual initramfs. Both images passed
the exact output and exit-7 checks, emitted one pass marker, and the Node
runner exited after cleanup. Chrome 153.0.8010.36 completed two boots
and device shutdowns per image. The original artifacts, digests, build
overlay, and logs are preserved in
`2026-11-25-production-sdk-45527376414/target-proof`.

The scalar host-thunk generation stopped because native stock libclang
does not support the target's Linux64 ABI. Export `45554914044` is
building the corresponding native LibTooling development package from
the unchanged compiler recipe and source pin. The native guest shim
and linked x86 scalar consumer are available for the later target run.

## Signal syscalls and process capability boundaries

The same Linux64 SDK, FEX provider, and FEXServer ran three further
native-built x86-64 static PIEs. The programs installed and queried
signal actions, waited for a signal with a timeout, and checked queued
signal information. Node 24.18.0 checked exact output and exit 7 and
returned after cleanup. Chrome 153.0.8010.36 completed two boots and
shutdowns for each of the three initramfs images. Inputs and logs are
under `2026-11-25-production-sdk-45527376414/process-proof`.

The x86-64 direct and i386 legacy SysV mapping workloads reached
`shmat` and failed. The fixed Linux kernel exposes SysV metadata
operations but explicitly returns ENOSYS for attachment without shared
linear-memory backing. A linked FEX handler alone cannot provide that
backing.

The x86 pthread workload reached the fixed Linux/Wasm target and hit a
dynamic Worker receiver checkpoint deadline under both one and two
configured CPUs. Its native reference validates thread creation, TLS,
mutex/condition handoff, and join. A separate public Wasm pthread/dlopen
control released and joined its existing worker in the first library's
constructor, then failed opening its second library. These results
identify target paths for diagnosis. They do not establish that the
two failures have the same cause.

## Unmodified BusyBox archive listing

The private launcher in `ed5994e` can preserve an explicitly selected
guest basename. The unmodified Ubuntu `busybox-static` 1.36.1 x86-64
executable now runs as `busybox` and selects `tar` from its argument
vector. The earlier fixed filename caused BusyBox to select a nonexistent
applet. Using the verified Linux64 SDK and provider, Node 24.18.0
matched the native two-entry archive listing, exit status 0 and
cleanup. Chrome 153.0.8010.36 passed two boots and shutdowns with the
same input image. Evidence and the archived image are in
`2026-11-25-production-sdk-45527376414/busybox-proof`.

The updated public Worker runtime lets a fresh thread replay the current
dynamic graph after an earlier publication. The separate Wasm control
now completes both dynamic loads under two CPUs in Node and Chrome.
The x86 pthread synchronization workload still lacks a successful
target run. A diagnostic variant reaches the host's dynamic clone path;
publication and clone progress remain under investigation.

## Unmodified dynamically linked GNU sha256sum

Ubuntu coreutils `9.4-3ubuntu6.3` ran on the same fixed Linux64 SDK
and FEX binaries. The original x86-64 executable uses the GNU ELF
interpreter and depends on glibc and OpenSSL's `libcrypto.so.3`. The
launcher staged those x86-64 libraries into a small root filesystem.
It compared the output for a staged tar archive byte for byte with
native coreutils and checked exit status 0. Node 24.18.0 returned
after cleanup. Chrome 153.0.8010.36 ran the same initramfs twice,
verifying the result and closing the machine and both devices each
time. The archive, package versions, input hashes, and logs are in
`2026-11-25-production-sdk-45527376414/gnu-sha-proof`.

## Thread startup and concurrent publication boundary

Synchronous tracing in a private Node overlay of the updated Worker
runtime records successful replay of 298 previously loaded modules,
a successful host clone, and entry into the new thread callback.
Both x86 execution threads subsequently open new JIT modules. The
trace shows successful publications from both Workers before the
diagnostic run reaches its external time limit. The workload did
not reach its synchronization and join acceptance stages. The
remaining work is to measure progress across those overlapping module
opens and locate any stalled transition. The trace rules out a
failure confined to host thread creation or initial Worker admission.

## Versioned zlib checksums through the real Wasm thunk

JIT `7719e79` adds the x86-64 `ZLIB_1.2.9` exports `crc32_z` and
`adler32_z`. The new entry points retain the guest's 64-bit size and
feed the real zlib implementation through bounded guest-memory reads.
The nonidentity memory check included inputs larger than 4 GiB.

A native thunkgen built using LibTooling from the verified Linux64 SDK
parsed both ABIs and generated the host and guest interfaces. The
guest executable links the generated x86 zlib DSO and the Wasm host
module links the pinned zlib 1.3.1 implementation. Using the same
frozen FEX/FEXServer build, Node 24.18.0 checked checksum output and
exit status 7, then completed cleanup. Chrome 153.0.8010.36 verified
the same image over two boots and shutdowns. The reproduced native
tool, host and guest modules, and runtime evidence are in
`2026-11-25-libz-checksum-sdk-thunkgen`.

## Scalar thunk through the normal FEX CMake targets

`f29a85c` makes the native thunkgen build consume the SDK's imported
`clang-cpp` when it contains LLVM. It verifies the actual loader paths,
and still accepts the separately packaged LLVM layout. Both layouts
generated bindings with their corresponding headers and target flags.

The normal `fex_thunk_test-host-64` and `fex_thunk_test` targets
produced the Wasm thunk and its independent implementation library
from FEX `09ca16c7f`. A matching x86-64 static PIE linked against the
normal GuestLibs object and used the reference NOMMU `--norelro`
configuration. The real guest call returned 42. Node 24.18.0 checked
the exact output and exit 0 and closed normally. Chrome 153.0.8010.36
verified the same initramfs in two boots and closed the machine and
both devices each time. Logs, input modules and the boot image are in
`2026-11-25-production-sdk-45527376414/scalar-thunk-proof`.

## x86 pthread synchronization in Node

The larger analysis cache and sorted placement checks in distro
`495fcf1` let the original x86-64 glibc workload reach thread teardown.
The first full run after those changes trapped in musl's detach path.
The Wasm stack resolved to `pthread_timedjoin_np` and
`ThreadManager::HandleThreadDeletion`. The Wasm thread adaptation in
FEX `c5a4e7660` skips a self-join and gives the thread manager ownership
of the single detach after a long-jump exit.

The fixed Linux64 SDK linked the frozen FEX `09ca16c7f` plus that
one-file overlay. With distro `495fcf1` as the runtime layer, the
original static PIE verified distinct thread TLS and TIDs, mutex and
condition handoff, the thread return value and join. Node 24.18.0
matched `PTHREAD_SYNC_OK` and exit 7 with two configured CPUs and
returned after cleanup. Both Chrome 153.0.8010.36 rounds used the same
initramfs, matched output and status, and closed the machine, both devices, and
the browser session. Exact source overlay, hashes and the accepted
boot image are in `2026-11-25-production-sdk-45527376414/pthread-proof`.

## Unmodified mawk through the Wasm libm thunk

The normal private libm build generated the x86-64 `libm.so.6` shim
and the Wasm host module with the SDK-matched native thunkgen. The
elementary libm consumer matched native output and exit 7 in Node and
two Chrome rounds. The unmodified Ubuntu `mawk` executable then ran a
script calling trigonometric, exponential, logarithm, square-root and
power functions over three input records. Its output matched native
`mawk` byte for byte and exited 0. Node and each Chrome round closed
normally. Images and logs are under `libm-proof` and `mawk-libm-proof`
in the production SDK recovery directory.

## Software mapping and restart checks on the full target

Node verified the original x86-64 programs for private COW after a
same-value store and partial `ftruncate`, mapped aliases across
`copy_file_range` with an implicit destination offset, and
`sendfile` into a file with populated aliases. Two further x86 tests
verified fault and restart of REP MOVS and REP STOS with real Linux
signal delivery. Each REP image also completed two Chrome rounds and
shutdowns. The completed images and logs are in
`2026-11-25-production-sdk-45527376414/guest-file-and-fault-proof`.

## Pathname exec and the current fork boundary

FEX `9e37185f3` restricts the Wasm interpreter's FD handoff to true
FD exec. Pathname re-entry had appended `FEX_EXECVEFD=-100` after
copying the environment, causing the interpreter to attempt an FD
load with `AT_FDCWD`. The Wasm path also reserves its internal markers
for the corresponding transport. Rebuilding the frozen production
FEX with that overlay allowed unmodified x86 `dash` to run
`exec /bin/echo replaced-image`. The x86 memfd `execveat` fixture
also passed and checked the child argument and environment. Both
images matched native stdout and exit status in Node and Chrome,
each with two browser boots and shutdowns.

The initial dash command substitution and pipeline case failed at
process creation. Its Wasm syscall trace selected syscall_flags clone
with SIGCHLD and had no C-stack continuation or callback entry. A
separate real Wasm process using standard callback clone completed
dynamic module replay, nested private copies, TLS and data isolation,
and cleanup on the same SDK and updated runtime. This supplies an
existing host building block for an x86 fork implementation, which
will need to save the guest state and resume it from a fresh callback
stack within the supported host thread boundary. Proof and the
reproduction inputs are under `guest-exec-proof`.

## x86 fork via the existing callback clone

Private JIT `7cfba1e` implements the callback stack and guest resume.
FEX `216e2469b` calls it from the Wasm architecture path. The child
uses a new C stack, restores its mask, repairs FEX's PID/TID and fork
state, and resumes the saved x86 frame after the syscall with zero
in RAX. The parent receives the new PID. The supported initial
profile is ordinary x86-64 SIGCHLD fork and FEX's existing vfork
emulation using private memory and a parent wait. Host support is
still restricted to the kernel's single-user memory-copy boundary.
A separate two-CPU Wasm test without procfs verified refusal while
a second pthread was alive, no residual child, and successful copy
after join.

The fixed Node target ran an x86-64 regression checking repeated and
nested fork, actual PID/TID, wait status, and isolated TLS and data.
The same version ran the original Ubuntu dash command substitution
and pipeline with exact output and exit 0. Four private copies
spanned about 1.69 GB each. With distro `38b88a0`, each copy wrote
about 24 MB of nonzero-containing blocks in the Node trace.

In Chrome, the interactive Playwright launch hit a renderer crash
with both full and sparse copying. A direct headless Chrome diagnostic
using the sparse runtime observed both rounds' correct output and
machine/device shutdown. Its 180-second observation limit fired just
before the second round reported completion. The follow-up direct run
on Chrome 153.0.8010.36 completed both rounds with exact output and
exit 0, observed machine and device shutdown twice, and closed the
browser successfully. Both rounds used two configured CPUs and
runtime `38b88a0`. Images, source overlays and logs are in
`guest-fork-proof` in the SDK recovery directory. The passing run
and its browser inputs are under `dash-fork-final/browser-acceptance`.

## Relative execveat and i386 mapping checks

Private JIT `8f0ec02` and FEX `c9c872fe6` resolve an x86 ELF named
relative to a real directory descriptor. The Wasm helper checks
execute access and uses the held file through the existing FD re-entry.
The native reference and target use a CLOEXEC directory descriptor
and exec a relative `echo` outside the caller's current directory.
Node matched output and exit 0, and both Chrome rounds completed
shutdown. The images and exact overlays are in `relative-exec-proof`.

Three i386 programs passed Node checks for the legacy mmap argument
block, moving growth with mremap, and an mmap2 private-file mapping.
The mremap program also passed two Chrome rounds and shutdowns.
Inputs and logs are in `i386-mapping-proof`.

## i386 callback fork

JIT `e75113a` uses the existing single-thread private-copy callback
for ordinary i386 fork and zero-stack clone. The child receives
zero in EAX, advances EIP with 32-bit wrap, and resets robust-list
accounting to the i386 word size. The existing x86-64 vfork
emulation profile is unchanged.

The same ELF32 fixture passed on native Linux, Node 24.18.0, and
Chrome 153.0.8010.36. It exercised an ordinary fork followed by a
nested clone, wait status, 32-bit TID writes, and isolation of
global data, stack data, and GS TLS. Both Chrome rounds used two
configured CPUs, reached exact output and exit 0, and completed
machine, device, and browser shutdown. Inputs and logs are in
`i386-fork-proof` in the fixed SDK recovery directory.

## Full-precision x87 FSINCOS

JIT `1aca16f` lowers the FEX IR instruction with two allocated
outputs. It captures the original operand for both calls and
writes their results only after the signal-generation checks.
The Wasm sine bridge preserves the sign of exact x87 zero.

The baseline trapped on the full-precision fixture. The first
lowering produced the correct cosine but returned positive zero
for the sine of negative zero. The final build matched native
x86-64 on the signed-zero bytes, produced both results in the
correct x87 stack order, preserved the lower stack entry and the
control word, and verified exact output and exit 0 in Node.
Chrome completed two rounds and closed both virtual devices,
the machine and the browser. Inputs and logs are in
`x87-sincos-proof` in the fixed SDK recovery directory.

## GNU Make process-launch gap

The original GNU Make binary ran a two-job makefile through the
fixed Node target and reached its first shell launch. Native
Make produced the expected result. The Wasm target reported
`make: /bin/sh: Operation not supported` and exited 2. The
fixed image used the zero-stack private-copy profile. Glibc's
spawn fallback uses a stack and a shared child-to-parent error
result. Success requires preserving both parts of that contract.
The makefile and failure logs are in
`gnu-make-spawn-gap` in the fixed SDK recovery directory.

## Shared Wasm translations for call continuations

JIT `e96f55b` publishes the FEX IR's externally callable entries
through one Wasm function and selects the entry using the saved
guest RIP. This retains the original compile-time address base
and the same function signature. A CPython startup trace before
the change recorded 3,737 distinct compilation misses in its
observation window, including runs of static call continuations.

A native-built fixture with 60 call continuations matched native
output and exit 0 in both fixed Node runs. The variant emitting
one translation per dispatch entry wrote 63 Wasm modules. With
the shared entries it wrote three. The final fixture also passed
two Chrome rounds and complete shutdown. A separate Node SMC
fixture changed executable bytes between calls and returned the
new value. Inputs and logs are in `multientry-proof`.

## Original CPython and the zlib thunk

The unchanged Ubuntu CPython 3.12 binary processed and verified
a 16 KiB zlib round trip with its original x86 libz. Node and
two Chrome rounds matched native output and exit 0 and completed
shutdown. The browser proof gives each round a 240-second
runtime observation window.

JIT `4b35053` supplies the base `zlibVersion` ELF symbol through
the existing zlib thunk. It copies the loaded Wasm library's
NUL-terminated version into guest-owned storage, preserves errno,
and releases the buffer when the guest DSO unloads. The fixed
Node target verified pointer reuse and two real unload/reload
cycles. The same original CPython binary read version 1.3.1 and
computed CRC-32 and Adler-32 through the final Wasm thunk in Node
and two Chrome rounds. Both rounds closed the machine and
devices, and the browser closed successfully.

Before allocator callbacks were added, the full compression script
reached `zlib.compress` with the Wasm thunk and failed at stream
initialization. CPython supplies its own allocation and free
callbacks. Inputs and the baseline failure are in
`python-runtime-proof`.

## Custom zlib allocator callbacks

JIT `68881d4` calls the actual x86-64 allocator functions
synchronously. Each host zlib block lives in isolated native
storage and is paired with the guest address returned by its
allocation callback. A matching release calls the guest free
function with the original opaque value and guest address. A
copied stream keeps the allocator context alive until its own
state is released.

The original Ubuntu CPython binary now completed the same
16 KiB compression, decompression, CRC-32 and Adler-32 workload
through the Wasm zlib thunk. The Node result matched native
stdout and exit 0. Chrome completed two rounds and closed the
machine, virtual devices and browser. A separate libz consumer
verified default and custom inflate and deflate copies,
independent lifetimes after ending the source, and cleanup
when a later guest allocation returned null. That consumer
also passed Node and two complete Chrome rounds.
Inputs and logs are in `2026-11-25-libz-custom-allocator`.

## Caller-supplied x86 clone stack

JIT `8d53bfe` resumes ordinary private clones on their requested
x86 stacks. The legacy syscall takes the stack pointer directly.
`clone3` takes the stack base and size and derives the initial
pointer from the checked upper limit. The supported profile
continues to rely on the single-user host memory-copy path.

One x86-64 fixture tested the libc `clone` callback and a raw
`clone3` callback on the supplied stack. It checked child argument
and PID, wait status 73, private state isolation, and parent
execution on its original stack. A mismatched `clone3` stack
base and size returned EINVAL before the successful call.
The same fixture passed native Linux, fixed Node and two Chrome
rounds including shutdown. Evidence is in
`2026-11-25-clone-supplied-stack`. GNU Make still requires the
shared-memory spawn contract above.

## Gzip metadata through the libz thunk

JIT `240d154` supplies the original x86-64 `deflateSetHeader@ZLIB_1.2.2`
symbol. The host snapshots a stable header for zlib and retains it across
`deflateCopy` and `deflateReset`. Name and comment each have a 64 KiB
limit including the terminator. The guest keeps the header and its data
unchanged during use.

The pinned zlib 1.3.1 native reference and the nonidentity memory bridge
tests passed. The same x86-64 ELF linked to the versioned guest library
and ran through the real host zlib DSO. It checked byte-exact gzip metadata
and header CRC, recovery of the original payload, replacement while a
copy retains the old header, reset, and NULL clearing. Node and two Chrome
rounds matched stdout and exit 7 and closed the machine and devices.
Evidence is in `2026-11-25-zlib-gzip-header`.

## Synchronous x86 clone with private memory

JIT `b55be86` uses the host Linux callback clone with `CLONE_VFORK` when
the x86 caller requests a private address space. It retains the supplied
x86 stack and the existing child register and signal-mask restoration.
Linux handles the parent wait. With public runtime `1420eba`, the x86-64
fixture verified memory isolation and wait status 73 even after the child
closed all inherited descriptors before publishing its final file marker.
The previous FEX build returned `EOPNOTSUPP` for the same fixture with
the updated host runtime.
Native Linux, Node 24.18.0 and two Chrome rounds agreed on the output and
exit status. Chrome observed machine, virtual device and browser shutdown.
Evidence is in `2026-11-25-x86-private-vfork`. The target fixture uses
x86-64 libc `clone`.

GNU Make's glibc path requests `CLONE_VM | CLONE_VFORK` and a separate guest
stack. The child must write its result into the parent's address space on
exec failure. This remains a separate implementation gap. The public
shared callback path replays modules that were already loaded and bars
loader mutation during the borrowed execution. A translated child also
needs a way to execute previously untranslated code while keeping its
emulator state and code publication separate from the suspended parent.

## Resetting signal dispositions in private clone3 children

JIT `5ceda4b` accepts x86 `clone3(CLONE_CLEAR_SIGHAND)` in the
existing private process copy profile, including its synchronous
`CLONE_VFORK` form. Before the child restores its signal mask, caught
actions are reset to default and ignored dispositions are retained.
Flags, restorer and action masks are cleared in the child. The parent
keeps its dispositions, and the child inherits the thread signal mask.

The x86-64 ELF checked ordinary clone inheritance, both private reset
forms, parent state and the `CLONE_SIGHAND` conflict. It sent actual
signals to verify ignored delivery and the default termination status.
The reference build without the change rejected the reset flag, and
the earlier Worker runtime rejected synchronous private copy. The
fixed SDK candidate and public runtime supporting synchronous private
copy matched native output and exit 0 in Node and two Chrome boots.
Both boots closed the machine and devices, and the browser closed.
Shared-address-space process creation remains separate.

## Kernel pidfds from private x86 clones

JIT `4679f95` passes `CLONE_PIDFD` through the existing callback
clone syscall for private processes. Linux creates the descriptor
as part of clone. The runtime checks the guest output before creating
the child and copies the descriptor back to the parent on success.
Legacy clone uses the parent TID slot for this output. Clone3 can
return both the descriptor and the parent TID through distinct slots.

The x86-64 fixture checked both calls, `FD_CLOEXEC`, readiness through
`poll`, and reaping through `waitid(P_PIDFD)` with the expected PID
and exit status. It also verified that the output values stay private
to the parent and that a null or conflicting output leaves no child.
The control build returned `EOPNOTSUPP`. The candidate matched native
output and exit 0 in Node and two Chrome boots, with normal shutdown.
The fixture covers private SIGCHLD processes created without
`CLONE_VFORK`. Thread pidfds remain on the existing path.

## Native Wasm i32 branch lowering

JIT `4257890` emits Wasm i32 instructions for direct dword conditions.
Signed and unsigned comparisons use the corresponding width-native
operators. Explicit dword bit tests, subtraction sign and overflow also
use i32. The general NZCV path remains available where FEX IR consumes
materialized flags. The x86-64 fixture covers boundary values and
distinct upper dwords. It matched native output and exit 0 in the fixed
Node runtime and two complete Chrome boots. A direct lowering reference
also exercised the signed, unsigned, overflow and sign variants.

## Relative shebang execution under binfmt_misc

JIT launcher `9f1cf21` installs `/dev/fd` after mounting devtmpfs in
the opt-in binfmt boot. The alias must follow each process's descriptor
directory. An x86-64 caller used `execveat` with a relative executable
script and the original x86 Dash interpreter. The kernel returned ENOENT
with a close-on-exec directory descriptor. After clearing the flag,
Dash opened the script through `/dev/fd` and printed the requested payload.
The previous boot reached Dash and failed to open the synthetic pathname.
Node 24.18.0 and two Chrome 153.0.8010.36 rounds matched native output and
exit 0 and closed the machine and devices.

## Reading gzip metadata through the libz thunk

JIT `4ee10c5` exposes `inflateGetHeader@ZLIB_1.2.2` to x86-64 consumers.
The pinned native zlib parses the stream. The bridge writes scalar fields
and exact bounded payload spans into the guest's registered buffers.
Registration follows the documented init or reset, register, inflate
sequence. Writeback occurs before each inflate call returns. Copies retain
the guest header destination and their own parser progress.

The x86-64 test ELF linked against the versioned guest shim and used the
real host zlib DSO. Native reference and actual Node and Chrome runs
verified metadata, bounded output, optional fields, CRC failure, wrapper
detection, reset and stream copies. Node matched stdout and exit 7.
Chrome matched them in two rounds and closed the machine, devices and
browser.

## Tail calls between translated Wasm modules

JIT `a317ccb` tail-dispatches to already cached blocks in normal execution.
It writes the next RIP and spills guest registers before resolving the
target. Cache invalidation, signal state, guest single-step and the
cooperative dispatch budget continue to govern whether a tail call can
be taken. The ordinary dispatcher handles misses.

An x86-64 test with 250,000 indirect calls matched native output and
exit 0. Two Node 24.18.0 reference runs took 5.36 s and 5.23 s. Two runs
with tail dispatch took 4.59 s and 4.60 s. The indirect-call, guest
single-step and self-modifying-code tests each passed two Chrome
153.0.8010.36 rounds with machine, device and browser shutdown.
The separate 140,000-record GNU sort `--parallel=2` workload stopped
at its 360 s Node watchdog before producing its completion marker.

## Keeping deflate history across a stream reset

JIT `80d79f5` exposes `deflateResetKeep@ZLIB_1.2.5.2` through the existing
allocator and stream bridge. Native zlib retains the dictionary history,
and the thunk preserves the registered allocator and gzip header.

The versioned x86-64 consumer checked decoding with retained history,
ordinary reset as a control, gzip headers and allocator ownership. The
fixed zlib native reference, Node and two Chrome rounds reported
`LIBZ_DEFLATE_RESET_KEEP_OK` and exit 7. Browser rounds closed the
machine, devices and browser.

## Reading libz build flags and error strings

JIT `026eeb3` adds `zlibCompileFlags@ZLIB_1.2.0.2` and unversioned
`zError`. The first returns the pinned host zlib's actual flags, and
the second supplies stable strings owned by the x86-64 shim. The
ordinary x86-64 ELF consumer linked against both exports, checked the
flag widths and error strings, and matched the pinned native stdout
`LIBZ_BUILD_INFO_OK flags=0xa9` and exit 7. Node and two Chrome rounds
passed with machine, device and browser closure.

## Base-10 logarithms through the Wasm libm thunk

JIT `624a0bb` exports x86-64 `log10@GLIBC_2.2.5` and
`log10f@GLIBC_2.2.5`. The Wasm libm supplies the result, and the
thunk implements the x86-64 glibc errno contract for zero and negative
inputs. The versioned consumer verified positive finite values,
subnormals, both signs of zero, infinities, NaN and preserved errno.
It matched native output `LIBM_LOG10_THUNK_OK` and exit 7 in Node and
two Chrome rounds, with machine, device and browser shutdown.

The unmodified Ubuntu x86-64 CPython 3.12 executable also ran
`math.log10` through the revised libm guest and host libraries.
It checked powers of ten, the smallest positive subnormal and
exceptions for invalid inputs. The image based on the previously
verified CPython root matched native output `PYTHON_MATH_LOG10_OK`
and exit 0 in Node and Chrome. The two-boot Chrome run passed and
closed its first machine, then the renderer crashed during the second
boot. A separate fresh Chrome process completed the same image and
closed its machine, devices and browser. The repeated-boot case in
the same renderer remains unverified for this workload.

## x86 floating-point exception status through the libm thunk

JIT `bf9a245` supplies `fetestexcept@GLIBC_2.2.5` and
`feclearexcept@GLIBC_2.2.5`. They read and clear the translated x86 x87
and MXCSR state using x86 instructions in the guest library. Selective
clearing preserves rounding controls, other sticky bits and the x87 stack
and condition state. The versioned x86-64 consumer passed native shim
validation, Node and two Chrome boots, with normal shutdown.

The target fixture covers MXCSR flags and x87 invalid-operation status.
Native x86 also exposes x87 divide-by-zero and underflow independently
of MXCSR. FEX's current status-word representation preserves only the x87
invalid-operation sticky bit, so the latter two paths remain open.

## Executing an x86 ELF opened with O_PATH

JIT `1202832` handles `execveat` with `AT_EMPTY_PATH` on a named,
ordinary x86 ELF opened with `O_PATH`. The runtime pins the inode,
checks execute access, and re-enters through the existing ELF
descriptor handoff. It preserves the original descriptor number in
`AT_EXECFN` and records the proc executable link separately. The link
is captured at exec time and includes an existing ` (deleted)` suffix.
This execution path excludes set-ID and file-capability transitions.

The fixed SDK fixture verified argv, environment, `AT_EXECFN`,
`/proc/self/exe` and closure of the original descriptor at fd 128 in
Node. The deleted-file case also passed two Chrome boots with
machine, device and browser shutdown. At fd 4 the strict test still
fails. The original executable inode is gone, and startup opens
`/proc` into that slot where the x86 application can observe it.
Internal descriptor isolation is a separate remaining requirement.

## Nearby-integer rounding in the x86 floating-point environment

JIT `789c533` supplies `nearbyint@GLIBC_2.2.5` and
`nearbyintf@GLIBC_2.2.5`. The guest library uses SSE4.1 scalar rounding
with the current MXCSR rounding mode and suppresses precision exceptions
from this instruction. Existing sticky bits and errno stay intact.

The versioned x86-64 consumer verified all four rounding modes,
signed zero, ties, infinities, and quiet and signaling NaNs against
native Linux. Node 24.18.0 and two Chrome 153.0.8010.36 boots matched
`LIBM_NEARBYINT_THUNK_OK` and exit 7. Both browser boots closed the
machine and devices, and the browser closed normally.

## Rounding with the x86 precision flag

JIT `6d45665` exports `rint@GLIBC_2.2.5` and
`rintf@GLIBC_2.2.5`. The x86-64 library uses the active MXCSR
rounding mode and reports inexact rounding through the guest precision
flag. The versioned ELF consumer checked the four rounding modes,
ties, signed zero, infinities, NaN handling, existing exception flags
and errno. It also checked that `nearbyint` suppresses the precision
flag on the same fractional inputs.

Native glibc, the direct shim reference, Node and two Chrome rounds
matched `LIBM_RINT_THUNK_OK` and exit 7. Node completed the machine
shutdown and both Chrome rounds closed the machine, devices and browser.

## Full-span reads in the software address space

JIT `3b830b8` uses one map lookup for reads fully contained in a
single region. The existing memory guard covers translation and access.
Reads crossing a region boundary still check the entire guest range
before validating native backing. The focused Wasm comparison covers
the guest fault address and the priority of a later guest protection
fault over an earlier inaccessible backing span.

A native-built x86-64 program called glibc `memcmp` 12,000 times over
384-byte slices. Both fixed Node builds matched native output and exit 0.
One control run took 15.98 s and one run with the change took 15.57 s.
The candidate passed two Chrome boots with normal shutdown.

GNU sort with 140,000 records and `--parallel=2` took 230.66 s to
exit with an error on the same candidate. The losing publisher
reported a channel generation timeout while observing another
transaction in Prepare with two participants. The launcher observed
signal 11 and no expected stdout. The log identifies the outstanding
barrier. It does not identify which operation delayed its receiver.

The diagnostic run added Node-side phase timestamps to the same sort
image and runtime. All 36 observed transactions reached the Prepare
barrier before the 360-second watchdog, including transaction 43.
Receivers entered in 0–3 ms, with Prepare taking 1.15–2.07 s.
The earlier publication error did not recur in this run. The sorted
output and expected exit remain unverified.

A separate experiment replaced byte-pointer assembly with exact-width
scalar and vector reads for contiguous backing spans. The fixed SDK
emitted unaligned Wasm loads. The nonidentity fixture passed in Node,
including unaligned widths, short vector zero fill, cross-span reads
and fault priority. The x86-64 glibc `memcmp` workload matched native
output and exit 0 on both builds. Reference runs took 14.85 s and
14.58 s. The load experiment took 15.16 s and 14.84 s and passed two
Chrome boots with normal shutdown. The measured workload gave no
speedup, so the experiment was left out of the production source.

## Callback-driven raw decompression through libz

JIT `76e1289` exports `inflateBackInit_`, `inflateBack` and
`inflateBackEnd` at `ZLIB_1.2.0`. The Wasm libz calls the original
x86 input and output functions synchronously. Output callbacks receive
the caller's guest window and input positions are mapped back to the
guest callback's buffer. A separate stream token and owned native
buffers keep zlib scratch pointers out of guest state.

The x86-64 consumer verified multiple output windows, custom
allocation and release, input exhaustion, output refusal, and raw
format error reporting. The pinned native reference, Node and two
Chrome boots matched `LIBZ_INFLATE_BACK_OK` and exit 7. Browser
rounds completed machine, device and browser shutdown.

## Integer rounding through the x86 floating-point environment

JIT `60d36a7` adds `lrint`, `lrintf`, `llrint` and `llrintf` at
`GLIBC_2.2.5`. The x86-64 shim executes the guest SSE2 conversion
with the current rounding mode. The ordinary ELF checked all four
modes, signed 64-bit limits, NaN, infinity, the distinction between
invalid and inexact conversion, and preservation of existing flags
and errno. Native glibc, Node and two Chrome rounds agreed on the
output and exit 7. The browser rounds recorded full shutdown.

## Legacy zlib macro character reads

JIT `9cbdeb8` adds `gzgetc_@ZLIB_1.2.5.2` through the existing
`gzgetc` implementation. An ordinary ELF built with the original
zlib 1.2.5.2 headers contains the versioned relocation. It checked
multiple bytes, positions, pushback and EOF. Native zlib 1.3.1,
Node and two Chrome rounds matched output and exit 0. Both browser
rounds recorded machine, device and browser shutdown.

## CPython ZIP workflow observation

The unmodified Ubuntu x86-64 CPython 3.12 image staged the original
stdlib files used by a ZIP create, Deflate, extract and compare
workflow. The same program completed on native Linux. The fixed Node
target reached the Python startup marker and hit the 300-second
watchdog before the `zipfile` import marker.

An import profile using the same image with CPython's `-X importtime`
option completed the `zipfile` import, recorded 189.39 s of cumulative
import time and reached the ZIP write marker. It then imported
`encodings.cp437` before the 300-second watchdog. Archive integrity,
extracted byte comparison, expected exit and clean shutdown remain
unverified in that run.

The same profiled image with a longer watchdog finished in 302.23 s
on Node 24.18.0. The unmodified x86-64 CPython created a Deflate ZIP,
checked the member names and CRCs, extracted each member and compared
the resulting bytes. The launcher matched the native line
`PYTHON_ZIPFILE_DEFLATE_OK 3 40984` and exit 0. The host returned
success after awaiting machine shutdown.

The same image passed two independent Chrome 153.0.8010.36 sessions
in 319.21 s and 320.08 s. Each matched the native output and exit 0,
then closed the Linux machine, its devices and the browser. The
artifact and the three successful runtime logs are stored under
`2026-11-25-cpython-zipfile/importtime` in the recovery archive.

## Unmodified SQLite WAL workflow

Ubuntu SQLite 3.45.1 ran from its original x86-64 CLI and libsqlite3.
The input enabled WAL with full synchronization, created an indexed
table, committed 32 rows and rolled back an update. It checkpointed
and truncated the WAL, reopened the database, verified the rows and
ran `PRAGMA integrity_check`. It also exercised SQLite's SQL
`log10` function with the existing libm thunk.

The fixed Node 24.18.0 image matched the native output and exit 0 in
79.09 s. Chrome 153.0.8010.36 matched them in two boots. Each boot
observed the pass marker and closed the machine and devices before
the browser closed. This workload uses one SQLite connection at a
time on the in-memory root filesystem. The image and evidence are
stored under `2026-11-25-ordinary-sqlite` in the recovery archive.

### Two independent SQLite WAL connections on ext4

The original Ubuntu x86-64 libsqlite3 3.45.1 passed a native two-process
WAL test. A reader kept value 11 while the writer committed value 23,
then read 23 in its next transaction. In the Wasm64 Node run the reader
failed before that commit with `SQLITE_PROTOCOL` (15).

A separate static x86-64 probe created independent `MAP_SHARED` mappings
of the same ext4 file after `fork`. In Node the reader observed the writer's
POSIX lock and `pread` observed `0xa5` after the writer's `msync`. The reader's
mapping still returned `0x00` both before and after `msync`. Native Linux
returned `0xa5` from both mapped reads. The software file backing cache is
owned by a guest address space; independent mappings do not acquire the same
resident bytes across processes. Fixing this requires coherent shared backing
for ordinary mapped loads and stores, including synchronization operations.

Both Node runs failed their expected-result gates. Sources, exact input
images, binary hashes, native trace and Node logs are under
`~/.local/state/codex-private-recovery/20261126/fex-sqlite-wal-processes`.

An engine-level experiment imported a private memory64 and a shared
memory64 into each of two instances. Ordinary Wasm loads and stores saw
the same bytes through the shared import across Workers, and atomic
operations on that import saw the same version counter. Each instance
kept a distinct value at offset zero of its private memory. Node 24.18.0
passed and its worker exited normally. Chromium 153.0.8010.36 passed both
rounds and closed. The experiment is archived under
`~/.local/state/codex-private-recovery/20261126/shared-memory64-workers`.
FEX still needs a shared backing lifetime, mapping and writeback policy,
and a way for both generated code and syscall pointer paths to use it.

JIT `8ea2e7a` can now emit a second shared memory64 import and indexed
scalar, SIMD and atomic memory operations. An in-development dynamic
linker binding supplies a named auxiliary memory alongside each process's
ordinary memory. The emitted module ran through the linker in Node 24.18.0
and in two Chromium 153.0.8010.36 runs. The workers shared scalar bytes and
an atomic version counter, and SIMD wrote only to the expected memory.
The Node check also rejected unsuitable descriptors and verified that a
caller changing its resource map during linking could not replace a
validated resource. See `2026-11-26/shared-mapping-linker` in the recovery
archive. An actual process and Worker still need an explicit resource grant,
file identity and lifetime management, and shared-page access in both the
memory translator and syscall copy paths. The SQLite workload remains open.

JIT `bc84fb0` validates the backing page size before publishing it in
the cache. An injected host test showed that the preceding implementation
failed a retry after an unsupported page size, while the fix read the
correct byte. The existing regular-file mapping and growth workload
passed on Node and in two Chromium boots with machine and device shutdown.
The geometry fault was injected in the native test only. See
`2026-11-26/fex-file-geometry-retry` in the recovery archive.

The host binding is now wired through Linux process startup, ordinary
`dlopen` and Worker replay in distro `c618112`. A target Wasm64 executable
rejected a modified module, loaded the authorized image, and verified
shared ordinary and atomic access after `posix_spawn`/`exec` and after
`pthread_create`. The separately executed process retained distinct
primary memory. Node 24.18.0 and two Chromium 153.0.8010.36 boots
completed all phases. The host observed the final bytes and atomic counter,
and the runners closed the machine and devices. The initial probe ran
spawn after creating a pthread and hit the existing spawn admission
limit. The accepted fixture runs spawn before creating the thread.
See `2026-11-26/dylink-granted-machine` in the recovery archive.
This proves delivery of a named memory object across Linux execution
contexts. FEX still needs per-file authorization, page ownership and
coherent mapping, syscall and writeback paths for SQLite.

Private bridge `1a43dfc` copies bytes directly between primary memory and
the granted auxiliary memory. Its C++ adapter owns the side-module handle,
checks range arithmetic and natural atomic alignment, and supplies a
64-bit atomic load and compare/exchange. The Wasm64 SDK built a consumer
with both paths. In Node 24.18.0 and two Chromium 153.0.8010.36 boots, the
consumer verified rejected ranges leave its destination unchanged and
that an independent process followed by a pthread can read, copy and
atomically update the same auxiliary resource. The host observed the final
bytes and version, and the machine and devices closed. Source, initramfs,
and logs are in `2026-11-27/fex-shared-memory-access` in the recovery archive.
This bridge can carry shared-page bytes once a file lease establishes slot
identity and lifetime. No guest mapping uses it yet.

Private change `2490f30` adds a broker and client for read-only page
leases. The client passes an open file descriptor over `SCM_RIGHTS`.
The broker holds a readable duplicate and uses its device, inode and
file offset to identify a slot. The last lease releases the file pin.
The broker retires a disconnected owner's leases, and a reused slot
is initialized from the next file with its tail cleared. This grants
offsets within the trusted auxiliary memory to the caller. Guest page
publication, live file mutations and writeback still need integration.

A fixed Wasm64 SDK consumer verified authorization of readable FDs,
reuse of one pinned page by independently opened files after exec,
owner-bound tokens, disconnect cleanup and zero-tail slot reuse.
Node and two Chromium boots passed and closed the machine and devices.
See `2026-11-27/fex-shared-file-leases` in the recovery archive.

Private change `83b9153` adds an explicit immutable-file lease option to
file-mapping preparation. Mappings retain the lease and carry a typed
auxiliary-memory offset. Scalar and vector loads and staged syscall input
copies can read those pages. Pointer-only paths retain their primary-memory
requirement. The option still requires an explicit session. Ordinary x86
`mmap` does not select it yet, and shared writeback is pending.

The full FEX target linked with the fixed Wasm64 SDK. An x86 ELF regression
exercised file allocation and mapping growth on ext4 through this FEX build
in Node, verified exact output and exit status, and completed runner
shutdown. A separate fixture ran
the real mapping preparation and memory callbacks inside Linux on Wasm.
It used independent processes and a lease at auxiliary offset 4096. It
verified scalar, vector and syscall input reads, a read-only store fault,
SIGBUS beyond EOF, a boundary-crossing copy that left its destination
unchanged, and release and reuse of the slot. Node 24.18.0 and two Chromium
153.0.8010.36 boots passed and closed the machine and devices. The fixture
calls the FEX callbacks directly. Its source, image and logs are in
`2026-11-27/fex-auxiliary-read-route` in the recovery archive.

Private change `8b08fb7` serializes each lease request and reply on its
client socket. Two threads in the same independently spawned Linux process
requested distinct file pages and released their own tokens. The complete
mapping fixture passed in Node and twice in Chromium and closed each machine.
See `2026-11-27/concurrent-file-lease-client` in the recovery archive.

Upstream fs-verity gives the mapper a way to identify files whose contents
cannot change. The existing Wasm64 kernel returns `EOPNOTSUPP` on an ext4
volume with the verity feature. Linux candidate `1394685a7` enables fs-verity
for ext4 under the Wasm defconfigs. Its successful enable, digest measurement,
and verified reads still need target execution. Private change `e32d551`
forwards the standard digest query with a staged buffer and one host ioctl.
The full FEX build and a real x86-64 ELF in Node verified the existing kernel's
filesystem and invalid-descriptor errors and completed shutdown. A successful
digest through the adapter and immutable-file selection in ordinary x86 mmap
remain pending. See `2026-11-27/fsverity-standard-ioctls` in the recovery archive.

Linux `1394685a7` passed the Wasm64 ext4 enable, digest and verified-read
probe in Node. FEX-Wasm `310df239f` adds Wasm-only dispatch to the existing
digest adapter for both x86 ABIs. Before registration, the x86-64 ELF passed
its pointer through to the host and got `EFAULT` for a valid small buffer.
After registration it saw `EOVERFLOW` for the small buffer, `EFAULT` for
null, and the correct SHA-256 digest length with the unused response bytes
untouched. The full FEX target built, Node passed, and two Chromium boots
passed with complete machine and device shutdown. The runtime coverage is
x86-64. See `2026-11-27/fsverity-standard-ioctls`.

Private `4e636dc` retains outstanding broker leases on socket loss until
the launcher confirms that the execution owner has exited. With a still
live mapping and a disconnected socket, an independently spawned process
continued reading its original file bytes. The broker acquired a different
file in another slot and reused the original slot only after reaping the
process. Node and both Chromium rounds passed and closed. See
`2026-11-27/fex-live-mapping-disconnect`.

Private `e6c6cfd` drops retired unmap snapshots after leaving both mapping
locks. `766d190` allows the syscall adapter to use an explicit lease
session for read-only shared mappings after a successful verity query
on a stable FD from a no-exec mount. A launcher still needs to connect a
session to the ordinary FEX entry point and restrict its broker to verified
files. The actual x86 mmap path with a live lease still awaits verification.

Private `832a82c` uses one Linux verity digest definition for the ioctl,
mapper, and broker. The broker independently requires successful kernel
verification on its retained descriptor and reads the size after verification.
A real ext4 test rejected an ordinary file opened read-only before publishing
any slot. Another process mapped a verified file and read its bytes after
disconnect. The broker reused its slot only after the process was reaped.
Node and two Chromium rounds passed and confirmed machine and device closure.
See `2026-11-27/fex-broker-verified-pages` in the recovery archive. The fixture
uses the mapping preparation and FEX load callback directly. The ordinary
x86 syscall still needs a launcher-owned session.

Private `d65162c` prevents fork copies from transacting on the original
process's client. A copied process with an inherited auxiliary mapping that
lacks `MADV_DONTFORK` is rejected until it can acquire independent leases.
Private `340c56b` adds a trusted launcher scope and uses it in ordinary mmap.
The scope is thread-local and applies only to its creating process. On the
selected broker capacity and connection errors, mapping can retry with
ordinary backing before publication. Replaced snapshots retire outside the
mapping locks.

A private test launcher installed the scope after FEXServer startup and
before x86 execution. A static x86-64 ELF opened a verity file on ext4,
called `mmap(MAP_SHARED)`, closed its descriptor, checked mapped bytes and
called `munmap`. The broker observed acquisition and release and no longer
found the lease token. The host observed the copied bytes in the auxiliary
memory. Node and two Chromium boots passed with machine and device closure.
The launcher injection, sources and evidence are in
`2026-11-27/fex-ordinary-mmap-lease`. The normal build entry was restored and
rebuilt. Installation from a deployed launcher still needs an endpoint the
x86 process cannot accidentally close or replace.

Private `c82ff7e` materializes inherited verity-backed auxiliary pages
in the child snapshot before a private fork. Child mappings keep their
guest addresses, protections and file identity. The child reads from
its own primary memory and does not service the parent's lease tokens.
The existing `MADV_DONTFORK` exclusions still apply.

An x86-64 test mapped a verified ext4 file and called ordinary `fork`.
The parent unmapped the original file, reused its broker slot for a
second verified file, and then let the child read the original bytes.
The child exited normally and the parent reaped it. An independent
broker process verified release of both parent tokens. The host observed
the second file in the reused slot. Node and two Chromium rounds passed
with machine and device closure. The test launcher patches, source,
and evidence are in `2026-11-27/fex-fork-inherited-lease`. The regular
FEX build was rebuilt after restoring the test launcher changes.

Private `c096869` packs inherited auxiliary pages into disjoint offsets in
one primary backing allocation. Kernel allocation rounds up to the host
page size. For three inherited 4 KiB pages on a 64 KiB Wasm kernel this
uses one 64 KiB backing where the previous per-region allocation used
three. The backing is retained until the last child mapping drops it.

A real x86-64 ELF mapped four verified ext4 pages and marked the second
page `MADV_DONTFORK`. The parent replaced all four broker slots with other
file contents. The child verified the excluded page was unmapped, that the
other three held the original bytes, and that the final zero tail was
preserved. The independent broker and host checked slot reuse and release.
Node and both Chromium rounds passed with machine and device closure.
See `2026-11-27/fex-fork-batched-leases` in the recovery archive.

Private `6745318` adds naturally aligned atomic loads and compare-exchanges
at one, two, four, and eight bytes on the shared-memory bridge. Older bridge
modules retain their existing eight-byte operations.
A Wasm64 Linux process, an independently exec'd process, and a pthread
exchanged subword values. The probe verified failed comparisons and range
errors leave data and outputs unchanged, narrow writes preserve neighboring
bytes, and the host observes the final values. Node and two Chromium rounds
passed and completed shutdown. The normal FEX build linked against the
updated adapter. See `2026-11-27/fex-shared-subword-atomics` in the recovery
archive. Mutable mappings still need coherent page publication and writeback
before the two-process SQLite WAL workload can use this bridge.

Private `02bec6c` adds an arena for one explicitly pinned writable file
whose size and external mutations are controlled by its broker. Independent
clients acquire the same shared page slots. Flush checks ownership and
persists only the in-file portion through the pinned descriptor. Final
release also persists before recycling. A writeback error retains the token
and slot so the broker can retry.

A Wasm64 ext4 fixture passed in Node and in two Chromium rounds. Both
processes saw the shared modification ahead of file writeback. The fixture
checked wrong-file and wrong-owner rejection, explicit flush, EOF bounds,
and successful retry after a test-injected size mismatch. The default verity
broker also passed its Node regression. See the recovery archive
`2026-11-27/fex-managed-file-writeback`. Ordinary x86 writable mappings
still need store, atomic operation, synchronization and syscall integration.

### Writable shared pages in FEX store callbacks

Private `1959a6a` adds an explicit writable lease request for pinned-file
arenas and typed write translation for shared FEX mappings. Scalar and
vector callbacks validate the full destination before writing. Permission
checks alone leave the backing unchanged. A writable auxiliary mapping
cannot be inherited by fork until the child's lease lifecycle is supported.

The normal Wasm64 FEX build linked successfully. A separate Wasm64 callback
fixture ran on Node and on Chromium 153.0.8010.36 in two independent rounds.
The broker saw the independent writer's scalar and vector stores before
flush. The fixture also checked protection, a store across an unmapped gap,
and explicit and final-release writeback without extending EOF. Node
confirmed machine shutdown. Both browser rounds confirmed machine and
device shutdown. The sources, input hashes, images and logs are in the
private recovery archive at `2026-11-27/fex-managed-guest-stores`.

The fixture installs typed mappings directly and invokes the FEX callbacks.
Ordinary x86 mmap selection, syscall output buffers, atomic operations and
msync still require integration with the broker-managed route.

### Aligned atomic operations and staged syscall copies

Private `122a0f7` runs naturally aligned 1-, 2-, 4- and 8-byte atomic
operations within one writable lease using Wasm atomics. Compare-and-swap
returns the actual observed value. Other operations retry against the
observed value after contention. Unaligned and 128-bit operations on
auxiliary leases remain unsupported.

Private `1f03df4` adds typed writes to staged syscall output copies and
wires the bounce-buffer read path to the corresponding range check.
Pointer-only validation retains its existing semantics. `396c856`
prepares shared mappings through explicitly requested managed leases.
`1c49fc0` routes MS_SYNC to the writable lease's durable broker flush
outside the guest-memory guard.

The normal Wasm64 FEX build passed with all four changes. A separate
Wasm64 test used the mapping preparation entry and FEX callbacks. It
checked EOF and protection faults, staged copies, the four atomic widths,
and 12,000 increments apiece from two processes with no lost updates.
Node and two Chromium 153.0.8010.36 rounds passed and verified shutdown.
The test invokes lease flush directly. The ordinary x86 mmap, read and
msync chain still needs a launcher-selected route and runtime acceptance.
Evidence is in the private recovery archive at
`2026-11-27/fex-managed-guest-rmw`.

### Ordinary x86 shared mmap with a pinned lease

Private `0a409a5` allows a trusted launcher to opt one regular file into
the writable broker route by its device and inode. The mmap path checks
the stable descriptor and selects only shared, non-executable mappings.
Once selected, a failed broker acquisition returns its error and cannot
publish a separate process-local backing for that mapping.

A static x86-64 ELF used ordinary mmap, a locked xadd, pipe read into the
mapping, MS_SYNC, pread and munmap. The broker independently confirmed
acquisition, durable flush and lease release. The engine host observed
both final values in the shared memory object. Node verified exact
stdout and exit status zero. Two Chromium 153.0.8010.36 rounds repeated
the same checks and confirmed closure of the machine and all devices.
The regular FEX target was rebuilt after restoring the test launcher
sources. The test launcher, exact inputs and logs are in
`2026-11-27/fex-x86-managed-mmap`.

The test uses one pinned fixed-size inode with controlled file mutations.
Deployment still needs an isolated broker endpoint, coherent ordinary
file I/O, and an independent-process workload such as SQLite WAL.

### Descriptor sync and staged I/O through the pinned mapping

Private `e31c2e3` flushes matching writable leases before descriptor
reads and file synchronization when the caller maps the file.
The captured mapping pins the lease across the flush. The broker
writes back intersecting leases at page granularity and performs
fdatasync. `6b93ae0` gives readv and preadv the same destination
preflight as their staged copy.

A static x86-64 ELF used readv to put pipe bytes into the mapping.
It verified the bytes through pread before any explicit mapping sync.
The broker saw successive page updates flushed by pread, fsync and
msync, then saw the lease released. The preceding build failed at
readv. The updated build verified exact output and exit status zero
in Node and two Chromium runs with complete shutdown. Evidence is in
`2026-11-27/fex-x86-managed-file-io`.

Private `d58cdec` enables checked partial copyout to writable leases.
`1a81d40` applies typed preflight to staged socket payload and message
buffers. Another static x86-64 ELF verified that getrandom copied
exactly the four accessible bytes before an unmapped page, then
exercised sendto, recvfrom and a two-iovec recvmsg. The broker and
engine host verified the payloads. The preceding build rejected the
getrandom buffer. Node and two Chromium rounds verified exact output,
status zero and shutdown. The normal FEX build also passed. See
`2026-11-27/fex-x86-managed-socket-output`.

Coverage remains limited to the trusted fixed-size file. Coherence
with descriptor writers, readers in a separate process without a
local mapping, and the SQLite WAL workload remain open.

### File descriptor access across independent mapping owners

Private `123db14` adds a descriptor-authorized broker request to flush
all resident leases for its pinned file. The broker checks file type,
identity and fixed size. `3bd8714` and `3067c17` use this request for
descriptor reads and whole-file fsync/fdatasync in the matching trusted
session. The reader does not need a local mapping or another owner's
lease token.

A Wasm64 broker started two independent FEX processes running static
x86-64 ELFs. The writer kept its mapping live. Before the reader's
pread, the broker confirmed the file still held the original value
while shared memory held the updated one. The reader opened the file
read-only and saw the update. It then opened the same file write-only
and used fsync to persist a second mapped write. The broker checked
both file contents, rejected unrelated and path-only descriptors, and
reaped both zero-exit processes. Node and two Chromium 153.0.8010.36
rounds confirmed machine and device shutdown. The normal FEX target
also built. See the recovery archive `2026-11-27/fex-x86-writable-lease-peer`.

Ordinary descriptor writes into the pinned file, launcher endpoint
isolation, dynamically sized files, and live SQLite WAL are still open.

### Private ELF mappings on the default kernel

Private `dfcda78` builds a private anonymous image with positioned reads
when the default Wasm kernel rejects a validated regular-file MAP_PRIVATE
mapping with EINVAL. FEX keeps the mapping's guest protections, accessible
file range and private copy-on-write state. The original descriptor
offset remains unchanged. Shared mappings and permission errors keep
their existing paths.

The default kernel and runtime returned EINVAL for a standalone Wasm64
probe across five aligned lengths on a readable regular file. The
opt-in streaming kernel accepted the representative 1,507,328-byte
mapping. With the FEX change, the original Ubuntu x86-64 libsqlite3
loaded on the default kernel and created and verified a WAL database on
ext4. Node and two Chromium 153.0.8010.36 boots passed the setup stage
and confirmed machine and device closure. The normal FEX build passed.

The simultaneous WAL reader still returned SQLITE_PROTOCOL (15) before
the writer commits. The writer's live index had version 3007000 in the
arena with the expected inode and 32 KiB size. Broker tracing confirmed
both independent processes acquired all eight index pages, with matching
file and shared-memory offsets. This localizes the remaining failure
beyond selection and lease acquisition. Inputs, artifacts and logs are in
`2026-11-27/fex-x86-sqlite-wal-peer` in the private recovery archive.

### Concurrent SQLite WAL snapshots with POSIX locks

Private `5c881a1` preserves existing guest POSIX record locks while the
explicitly managed WAL index is prepared. The writable lease path
captures file identity without retaining a local duplicate. The
independent broker receives the file descriptor and owns the reference
for the mapping. Positioned writes and truncation in the same trusted
scope use the original descriptor through the existing mutation path.

The failing trace showed SQLite taking its shared DMS lock on byte 128
before eight positioned writes and the shared map. A third process
observed that the DMS lock had been dropped even though locks taken
after the map remained visible. The corrected target retained the
writer's DMS lock through initialization and mapping.

Two independent FEX processes used the original Ubuntu x86-64
libsqlite3 on ext4. A reader saw 11 before the writer committed 23,
continued to see 11 in its existing transaction after the commit,
and saw 23 after ending that transaction. Both processes exited zero.
Node and two Chromium 153.0.8010.36 boots passed, including machine
and device shutdown. The regular FEX target built with the launcher
fixture removed. Evidence is in `2026-11-27/fex-x86-sqlite-live-wal`.

The fixture uses a trusted launcher, an independent broker, and one
pre-sized 32 KiB WAL index. Automatic provisioning, broker descriptor
isolation, generic lock preservation outside the managed path and
concurrent descriptor replacement remain separate work.

### SQLite creates its WAL index from an empty file

Private `b21940b` lets the broker refresh the observed size of its
pinned writable file when the registry owns no leases or page slots.
Both the incoming file and the pinned descriptor must agree on inode
identity and size. A size change while leases are live still returns
ESTALE, and the existing lease can be retried after restoring the
size. The native registry probe also verified a new size after the
last lease and rejection of an unrelated inode.

The trusted launcher now pins a zero-byte WAL index. The original
x86-64 SQLite library expands it to 32 KiB and maps it. The previous
broker failed at the writer's initial transaction with SQLITE_IOERR.
The updated Node run and two Chromium 153.0.8010.36 rounds passed
the initial expansion, retained writer lock, and dual-process
snapshot checks, and completed machine and device shutdown.
See `2026-11-27/fex-x86-sqlite-empty-wal` in the private recovery archive.

The launcher still creates and pins the empty inode. File size changes
during active leases and automatic endpoint and inode provisioning
remain separate work.

### Plain fallocate preserves the WAL writer's locks

JIT `22e7526` uses the original descriptor for mode-zero `fallocate`
on a trusted broker-managed writable file. Closing a temporary duplicate
had released SQLite's process-associated locks even though allocation
returned success. The operation checks file identity before the host
call and uses the existing file-resize path.

An independently running observer used `F_GETLK` after the writer
allocated its existing index extent. The baseline lost the writer lock
at byte 120 and dead-man switch lock at byte 128. Both remained owned
by the writer with the fix. The unmodified SQLite library then
completed its two-process WAL snapshot sequence in Node and two
Chromium 153.0.8010.36 rounds. Both browser runs closed the machine,
all three devices, the page and the browser. This covers mode zero
within the existing extent. Exact images and logs are in
`2026-11-27/fex-x86-wal-fallocate-lock`.

### SQLite grows a live WAL index to the second region

JIT `9874742` keeps existing writable auxiliary views when append
growth leaves their entire file span valid. The broker checks the
observed size against the pinned descriptor and admits the new pages
without moving the old arena slots. A flush or last release can accept
the same growth before any new page is acquired.

The baseline writer failed at commit. Updating the broker alone still
returned `SQLITE_IOERR_SHMSIZE` with host `EOPNOTSUPP` before the
broker saw a second-region request. The FEX file-resize path had
assumed every live shared mapping used the local page cache.

With the fixed path, the original x86-64 SQLite library expanded the
pinned index from 32 KiB to 64 KiB during a two-process WAL workload.
The coordinator verified the original inode and actual writes in the
second shared arena region. The reader retained value 11 and zero
bulk rows, then saw value 23, all 4,400 new rows and a verified
400-byte blob after advancing its snapshot. Both processes exited
successfully. The native registry check also covered stable slots,
release before the next acquisition, active shrink, partial-page
growth rejection and wrong-inode rejection.

Node and two Chromium 153.0.8010.36 rounds completed the target
stages and shut down. Both browser runs closed the machine and all
three devices before closing the page and browser. This uses an
explicitly provisioned trusted broker. Active shrink, growth changing
a retained partial page and restoration of earlier beyond-EOF
mappings are outside this result. Exact inputs and logs are in
`2026-11-27/fex-x86-sqlite-growing-wal`.

### Positioned vectored writes preserve the WAL writer's locks

JIT `b545d4d` keeps the original descriptor for positioned
`pwritev` and `pwritev2` on a trusted broker-managed writable inode.
The host write rechecks file identity and keeps the existing mapping
and offset synchronization. The baseline completed its write but
lost the writer's byte 120 lock when a duplicate descriptor closed.

The x86-64 SQLite test writes an unchanged, unused index byte. An
independent process verifies the writer and dead-man switch locks
after each syscall, then both connections complete their snapshot
sequence. Node and both Chromium 153.0.8010.36 rounds passed and closed
the machine and all three devices. This check uses known offsets and
zero flags. The unpositioned, implicit-offset and append paths are
outside this result. See `2026-11-27/fex-x86-wal-pwritev-lock`.

### Managed reads preserve the WAL writer's locks

JIT `e0aa8d6` borrows the original descriptor for read synchronization
on a trusted managed inode. The adapter keeps the broker flush and
rechecks identity before the real read. Closing a temporary duplicate
had dropped the writer's process-associated POSIX locks.

The x86-64 SQLite writer read a reserved zero byte using `pread`,
`read`, `preadv` and `readv`. An independent observer verified the
writer and dead-man switch locks after each operation. Both processes
then completed the WAL snapshot sequence. Node and both Chromium
153.0.8010.36 rounds passed the four lock stages and shut down the
machine and all three devices. The initial browser run exposed
interleaved console lines. The final fixture logs readiness before
signaling the observer and checks the same lock stages exactly.
See `2026-11-27/fex-x86-wal-read-lock`.

### Managed file-to-pipe transfers preserve the WAL writer's locks

JIT `e6b3bc1` borrows the trusted source descriptor during input
synchronization and the pipe transfer. The baseline completed a
one-byte `sendfile` but lost the writer lock when an internal source
duplicate closed. The updated x86-64 SQLite writer tested an explicit
`sendfile` offset and implicit `splice` offset. It checked the bytes
and offset updates while its reader held the old snapshot. An
independent observer verified both POSIX locks after each transfer.

Node and two Chromium 153.0.8010.36 rounds passed the transfer stages,
completed the snapshot sequence and closed the machine and all three
devices. This covers file-to-pipe transfer. The regular-destination
sendfile path still needs its own managed-descriptor handling.
See `2026-11-27/fex-x86-wal-transfer-lock`.

JIT `615cec1` also preserves locks when the managed file supplies input
to a regular-file destination. SQLite's writer copied a reserved byte
with an explicit source position while the reader retained its snapshot.
The test checked the destination bytes and offset, the unchanged source
descriptor position and all three locks from an independent observer.
In the baseline, that observer found the writer lock at byte 120 gone.
Node and two Chromium 153.0.8010.36 rounds passed and closed the
machine and devices. See `2026-11-27/fex-x86-wal-regular-transfer`.
Transfers into managed writable auxiliary mappings still need a stable
readback path for the broker-backed mapping after the write.

## Unmodified Git reading packed history

Ubuntu Git 2.43.0 ran from its original x86-64 executable. The
two-commit fixture contained a real pack with a depth-one delta.
Git traversed the packed objects and printed commit IDs, subjects
and per-commit line counts through its ordinary `log --numstat`
path with the zlib thunk installed. The first image used the build
user's ownership and Git rejected it. The accepted image recorded
root ownership for the root user inside Linux, preserving Git's
repository ownership check.

Node matched native output and exit 0 in 51.99 s. Two Chrome boots
matched the same output and exit and closed the machine and devices
before the browser closed. This exercises reading a packed repository.
The image and evidence are in `2026-11-25-ordinary-git-pack`.

## Default compression through the zlib thunk

JIT `d326841` exports the unversioned `compress` symbol and calls
the existing `compress2` bridge with the default level. An ordinary
dynamic ELF exercised byte-exact compression, a one-byte output
buffer and empty input. It checked output lengths, return codes
and errno against native zlib 1.3.1. Node and two Chrome boots
matched the expected output and exit 0 with normal shutdown.

## Floating-point trap masks through the libm thunk

JIT `0072787` exports `feenableexcept`, `fedisableexcept` and
`fegetexcept` at `GLIBC_2.2.5`. The x86 library updates both x87
and MXCSR trap masks and reports the x87 mask, as glibc does. The
consumer checked both registers and executed an unmasked SSE
divide by zero. Its signal handler verified `SIGFPE`,
`FPE_FLTDIV` and the x86 instruction address.

Native glibc, the direct shim reference, Node and two Chrome boots
matched `LIBM_FENV_TRAPS_THUNK_OK` and exit 7. The browser boots
recorded machine, device and browser shutdown. Pending x87 exception
delivery through FWAIT remains outside this acceptance.

## Original XZ executable in single-thread mode

Ubuntu XZ 5.4.5 and its original x86-64 liblzma compressed a
66,000-byte input with `xz -c -0 --threads=1 --check=crc64`.
Node 24.18.0 and two Chrome 153 boots produced the same 1,560-byte
stream and exit status as the native command. Native XZ decoded the
stream back to the original input. The Chrome runs recorded machine,
device and browser shutdown. The input image and evidence are in
`2026-11-25-ordinary-xz` in the recovery archive.

With two threads and 32 KiB blocks, the native command produced a
2,164-byte stream with three blocks. The Wasm run exceeded a 270 s
watchdog before producing matching output. A shorter trace observed
alternating workers complete multiple publication transactions.
Building a publication delta took 3.76–4.04 s across ten captured
transactions. The receiver entered prepare within 1 ms of publication
and took roughly 1.17–1.49 s to prepare. Replacing sorted property
comparisons with own-key membership checks did not materially change
the writer time across the six common transactions.

Follow-up tracing isolated module analysis in snapshot validation.
The initial 727-module graph exceeded the 64 MiB analysis cache.
Sequential scans displaced entries before reusing them. An overlay
with scan-only admission into spare capacity reduced median file
validation from 1,129 ms to 561 ms for graphs of 727–730 modules.
The two comparable writer replays dropped from about 1,191 ms to
524 ms. Publication transaction 71 was the 36th observed transition
from prepare to commit. The host process then exited 137 without
completing the workload. The terminating process and its cause were
not isolated. The exact image, scripts and logs are in
`2026-11-25-threaded-xz`.

## SSE4.2 packed string comparisons

A real static x86-64 ELF exercised the index and mask variants of
`PCMPISTRI`, `PCMPISTRM`, `PCMPESTRI` and `PCMPESTRM`. The 252 native
reference lines covered byte and word operands, signed and unsigned
formats, explicit lengths including negative values, polarity,
result selection and x86 flags. Node and two Chrome boots matched
the output and exit 0. The Chrome boots closed the machine and devices
before the browser closed. See `2026-11-25-pcmp-string`.

## Narrow CMP conditional branches and rollback

JIT `de4356e` converts eligible 8- and 16-bit `CMP` branches to Wasm
`i32` comparisons before register allocation. It masks or sign-extends
the low operand bits, including when the upper register bits contain
unrelated data. Under the default code-validation guard it matches an
exact single-entry successor and retains the flag state for validation
failure and later flag consumers. Unsigned branches continue to use
flags when the guard path materializes an inverted carry.

The original register-operand fixture passed Node and two Chrome
boots. A later floating-point environment consumer failed when the
optimizer moved comparison operands across a validation guard. A
minimal `cmpw` with a memory operand followed by `jne` showed the
same divergence. Wasm local 1 held the memory word until code
validation reused it. The successor branch then compared the
validation result in place of the original word. The cross-block
value needs an explicit allocation and lifetime contract.

JIT `96c194f` reverts `de4356e`. The minimal probe passes with the
original pass, and the rebuilt production JIT passes the original
floating-point consumer in Node and two Chrome boots. The exact
comparison and code-validation evidence is available in
`2026-11-25-narrow-cmp-branches/regression`.

## Floating-point environment through the libm thunk

JIT `222acfb` exports `fegetenv`, `fesetenv` and `feholdexcept` at
`GLIBC_2.2.5` in the x86-64 libm thunk. The dynamic consumer checks
x87 and MXCSR controls, the x87 invalid flag, the SSE exception
flags, both environment sentinels, x87 stack preservation and errno.
Native glibc, the isolated guest implementation, Node and two
Chrome boots agree on output and exit 7. Both Chrome boots closed
the machine and devices before the browser closed. The supported
x87 state follows the CPU emulator's current representation. Full
x87 exception and deferred trap delivery still require emulator work.
Images and logs are in `2026-11-25-libm-fenv-environment`.

JIT `bd2d63e` makes `fegetround` report the x87 control word as
glibc does. The dynamic x86-64 consumer deliberately sets x87 to
downward and SSE to upward. The original guest library returns
`0x800` in Node. The corrected library matches native `0x400` and
exit 7 in Node and two Chrome boots, including shutdown. Inputs and
logs are in `2026-11-25-libm-fegetround`.

## Unmodified GNU tar creating a ustar archive

Ubuntu's original dynamically linked GNU tar encoded a directory,
two regular files and a symbolic link with fixed ustar metadata.
Node and two Chrome boots matched all 71,680 archive bytes and exit 0.
Native tar extracted the 66,000-byte file back to the original bytes.
The two Chrome rounds recorded machine, device and browser shutdown.
The exact image and evidence are in `2026-11-25-ordinary-tar`.

## Unmodified file with the system magic database

Ubuntu `file` 5.45 ran as the original dynamic x86-64 executable
with its original libmagic and compiled magic database. One command
recognized a dynamically linked ELF, a symbolic link and an ASCII
text file. The fixed SDK Node runner matched the native output and
exit 0. Two Chrome rounds matched the same output and exit, then
closed the machine, both devices and the browser. The exact image,
package versions and logs are in `2026-11-25-ordinary-file`.

## Pipe splice into a mapped file

The fixed SDK baseline moved 19 bytes from a pipe into a memfd and
advanced the explicit output offset. Its existing shared and clean
private mappings then both read zero at the first written byte.
The same x86-64 executable saw the transferred bytes on native Linux.

JIT `f82df21` flushes the existing dirty shared range, releases mapping
locks for the real splice, and refreshes initialized aliases from the
same file after rechecking their current mappings. The complete x86-64
fixture checks explicit and implicit offsets, empty-pipe `EAGAIN`, shared
visibility, clean private visibility, and preservation of unrelated dirty
bytes and private COW. Node and two Chrome rounds matched native output
and exit 0. Both Chrome rounds closed the machine and devices before
browser shutdown. The refactored readback also passed the previous
sendfile and copy_file_range mapped-destination checks in Node.
Growth into a formerly SIGBUS-backed range remains unsupported.
Concurrent splice stress remains unverified. See
`2026-11-25-pipe-to-mapped-splice`.

## Complex magnitude and phase through the libm thunk

JIT `98cf3bb` adds `cabs`, `cabsf`, `carg`, and `cargf` as
`GLIBC_2.2.5` exports. The x86-64 guest handles the complex argument
layout and calls existing scalar thunks with its real and imaginary
components. An ordinary dynamic ELF verified four quadrants, signed
zero, infinities, quiet NaNs, signaling NaN quieting with `FE_INVALID`,
and range errors. Node and two Chrome rounds matched native output and
exit 7 with complete browser shutdown. Ordinary scalar calls retain
the existing limit on host floating-point status propagation.
Evidence is in `2026-11-25-libm-complex-polar`.

## Unmodified GNU patch

The original dynamically linked x86-64 GNU patch applied a unified
diff with an edited hunk and an appended line. Node and two Chrome
rounds matched native stdout and exit 0. Both Chrome rounds closed
the machine and devices before browser shutdown. The exact input,
image and output are in `2026-11-25-ordinary-patch`.

## Pipe splice growing an already mapped file

The initialized-mapping baseline completed the splice but raised
`SIGBUS` when the application read a newly exposed file page.
JIT `cf59529` restores mapped backing using the live map and actual
EOF after the host transfer. It populates the sparse gap and the
transferred bytes, preserves unrelated private COW, and leaves
pages beyond the rounded EOF faulting.

The short-splice fixture matched native in Node and two Chrome
rounds, including `SIGBUS` before growth and beyond the final EOF.
Both browser rounds closed the machine, devices and browser. Existing
positioned-write growth and private `ftruncate` remap fixtures also
passed in Node with the rebuilt binary. Outside-FEX inode changes
are still subject to the existing concurrent readback limits. See
`2026-11-25-splice-growth`.

A separate two-Worker case waited until `/proc/self/task/<tid>/syscall`
reported the worker in `splice` on the empty pipe. The controller
replaced an alias at the same guest address with a different inode,
dirtied a separate byte in the remaining alias, and wrote to the
pipe. The rebuilt binary passed in Node and two Chrome rounds with
exact native output, exit 0 and complete browser shutdown. The new
inode kept its marker, and the surviving alias showed both the pipe
payload and unrelated dirty byte. See `2026-11-25-splice-concurrent`.

## Unmodified GNU gzip compressing a file

The original x86-64 gzip executable compressed the same 66,000-byte
file with `gzip -n -9 -c`. Node and two Chrome rounds matched the
5,641-byte native gzip stream and exit 0. Native gzip decompressed
the stream back to the exact input. Both browser rounds completed
shutdown. The image, reference stream and logs are in
`2026-11-25-ordinary-gzip`.

## SQLite loading a native x86-64 extension

The original Ubuntu SQLite 3.45.1 executable loaded a separately
compiled x86-64 shared extension with its standard `.load` command.
The extension used the standard `sqlite3ext.h` API table to register
a scalar function and return UTF-8 and NULL results. The consumer
verified Unicode repetition, ASCII, an empty result, and NULL.
Native, Node and two Chrome rounds agreed on stdout and exit 0,
including browser shutdown. The extension source, shared object,
SQL, exact image and logs are in `2026-11-25-sqlite-extension`.

## Original x86-64 ripgrep

The unmodified static x86-64 ripgrep from the host installation ran
the same capture-and-replacement search on a UTF-8 input. Node and
two Chrome rounds matched the three native output lines and exit 0.
Both Chrome rounds closed the machine and devices. The fixed image,
reference output and logs are in `2026-11-25-original-ripgrep`.

## Mapped pages after implicit file growth

On `cf59529`, a regular `write` advanced the offset and grew a memfd
but the old aliases still raised SIGBUS on the new file page.
`bdbe809` reuses the post-splice backing refresh for implicit-offset
regular-file writes. The host resolves the write offset and returns
its byte count. The refresh uses the observed EOF and keeps unrelated
shared dirty data, private COW and the trailing SIGBUS boundary.

The seek-and-write fixture matched native on Node and two Chrome
rounds with complete browser shutdown. The append `writev` case and
the existing short pipe splice case matched native in Node. Browser
coverage applies to the seek-and-write case. External inode shrink
still has the existing concurrent readback limit. Sources, fixed
images and logs are in `2026-11-25-unpositioned-write-growth`.

The optimized GCC `-O2` fixture was also replayed with the exact same
x86 ELF and runtime on both versions. The baseline branched to its
metadata error diagnostic, while `bdbe809` matched native stdout
and exit 0 in Node and two Chrome runs. Both Chrome runs completed
shutdown. See `2026-11-25-optimized-write-growth`.

## Saving and restoring selected x86 floating-point flags

`389277e` exports `fegetexceptflag` and `fesetexceptflag` at
`GLIBC_2.2.5`. The getter snapshots selected x87 and SSE status
bits. The setter preserves unrelated flags and controls, clears
selected zero bits in both units, and installs new sticky bits in
MXCSR without raising the corresponding exception. The versioned
x86 consumer verified the x87 invalid-operation bit, SSE flags,
unchanged masks and rounding, and no SIGFPE when installing an
enabled divide-by-zero sticky bit. Native, Node and two Chrome runs
matched stdout and exit 7. Both Chrome runs completed shutdown.
Evidence is in `2026-11-25-libm-fenv-sticky`.

## Original jq with Unicode regex captures

Unmodified Ubuntu jq 1.7 with its x86-64 libjq and libonig ran a
JSON transformation using named regex captures over ASCII and
UTF-8 input, grouping, numeric conversion and sorting. Node and
two Chrome runs matched native JSON and exit 0. Both Chrome runs
closed the machine and devices. Evidence is in
`2026-11-25-original-jq`.

## Full-precision x87 F2XM1 near zero

`0f421b5` evaluates the bounded small-operand range with a binary128
series for `2^x - 1`, then rounds to ext80 using the x87 control word.
Both signed zeros are preserved. The default path previously removed
the sign of negative zero and rounded the tested small nonzero inputs
to zero. The same x86 ELF now matches native bytes for signed zero,
signed powers at exponents -120 and -1000, and ±1 in Node and two
Chrome rounds, with browser and virtual-machine shutdown.
The reduced-precision path and delayed x87 exception delivery have
separate behavior. Fixed artifacts are in `2026-11-25-x87-f2xm1-near-zero`.

## Guest CRC table and original pigz

`247c3d5` exports the unversioned `get_crc_table` symbol for x86 zlib
consumers. Its 256 entries live in guest read-only storage and match
pinned native zlib 1.3.1. An x86 caller verified pointer identity,
unchanged errno and the standard CRC-32 of `123456789`. It passed
Node and two Chrome runs with complete shutdown.

The unmodified pigz 2.8 binary initially failed to resolve the
symbol. With the guest fix, `pigz -p 1 -n -1 -c` produced the
native gzip stream in Node and two Chrome runs. The decompression
case additionally required rebuilding the host DSO from matching
source. The earlier DSO did not export the already implemented
`inflateBack` initialization thunk. With the rebuilt DSO,
`pigz -p 1 -d -c` matched native UTF-8 payload bytes and exit 0
in Node and two Chrome runs. Both workloads closed the machine
and devices in each browser round. The fixed images, build inputs
and logs are in `2026-11-25-zlib-crc-table-pigz`.

## Reduced x87 F2XM1 near zero

`886f7ed` shares the bounded binary128 evaluation between the ext80
and opt-in binary64 paths. The reduced path preserves signed zero
and uses nearest-even binary64 rounding within the small-input range.
The reduced profile previously rounded the tested near-zero values
to positive zero. Its ten output words now match native x87 with
binary64-rounded inputs, including underflowed signed input and the
unchanged results at ±1. Node and two Chrome rounds passed, including
both device closures. The ext80 fixture also passed again in Node.
See `2026-11-25-x87-reduced-f2xm1`.

## Original GNU bc

Unmodified x86-64 GNU bc 1.07.1 ran a file exercising a user-defined
factorial, 35-digit square root, large division and remainder. Node
and two Chrome rounds matched native stdout and exit 0. Both Chrome
rounds closed the machine, devices and browser. See
`2026-11-25-original-bc`.

## TCP deferred acceptance

`db399a2` forwards the x86 `TCP_DEFER_ACCEPT` integer option to the
existing Linux TCP stack. The fixed x86 ELF previously failed while
setting the option with `EOPNOTSUPP`. With the new Wasm runtime it
observes the kernel's rounded duration, an unreadable loopback
listener after a bare handshake, and readiness and byte delivery
once the client sends data. Setting zero restores the disabled
option. Native, Node and two Chrome rounds agreed, and both Chrome
rounds completed shutdown. A separate blocking-connect run with a
six-second alarm also passed in Node after an earlier uninstrumented
run hit its outer timeout. See `2026-11-25-tcp-defer-accept`.

## Original GNU M4

Unmodified x86-64 GNU M4 1.4.19 ran a file with nested includes,
output diversions, macro evaluation, a regex substitution and UTF-8
output. Node and two Chrome rounds matched native stdout and exit 0.
Both browser rounds closed the machine and devices. See
`2026-11-25-original-m4`.

## Implicit writes when the partial EOF page is dirty

`978ba09` refreshes the valid file prefix after an implicit-offset
write even when a shared mapping has dirty bytes in the partial page
past EOF. The previous build updated the file and offset but left the
shared and clean private aliases stale. Native, Node and two Chrome
runs agreed on the write, unchanged EOF and remaining dirty bytes.
Both browser rounds closed the machine and devices. A second Node
case confirmed that writing over an already dirty byte within the
file replaces it while preserving unrelated dirty bytes. For growth
through a previously dirty tail, the refresh stops at the old EOF
until the runtime can resolve which bytes the implicit write covered.
See `2026-11-25-dirty-eof-write`.

## Original Info-ZIP UnZip

The unmodified x86-64 Debian UnZip 6.00 read one ZIP that contained
a Deflate member and a Bzip2 member. Node and two Chrome runs
produced the same 28,672 stdout bytes as native and returned exit 0.
Both browser runs closed the machine and devices. See
`2026-11-25-original-unzip`.

## TCP connection tuning

`2204fa8` forwards the standard x86 TCP_SYNCNT, TCP_LINGER2 and
TCP_WINDOW_CLAMP options through setsockopt and getsockopt. The
previous build returned EOPNOTSUPP on the first option. The fixed
fixture matched native Linux on the three round trips, EINVAL for
zero TCP_SYNCNT and signed TCP_LINGER2=-1. Node and both Chrome
rounds returned the expected output and exit 0. The machine and
both devices closed in each round, and Chrome closed at the end.
See `2026-11-25-tcp-tuning`.

## Original GNU diff

The unmodified x86-64 GNU diff executable compared two UTF-8 files
using unified output and explicit labels. Node and both Chrome
rounds matched native stdout byte for byte and returned exit 1,
indicating differences were found. The machine and both devices
closed in each round, and Chrome closed at the end. This used the
earlier GNU M4 runtime image. See `2026-11-25-original-diff`.

## Original GNU sed

Unmodified Debian GNU sed 4.9 processed a script with extended
regular expressions, capture groups, hold-space transfers and
UTF-8 input. It matched native stdout byte for byte and returned
exit 0 in Node and two Chrome rounds. Both browser rounds closed
the machine and devices, and Chrome closed at the end. The same
runtime image also passed an independent plain line-copy workload
in Node and two Chrome rounds. Early runs hit outer timeouts. A
standalone rerun completed the full script in about 54 seconds
in Node. See `2026-11-25-original-sed`.

## Original GNU tar

Unmodified Debian GNU tar 1.35 extracted a ustar archive through
a fork and exec from an x86-64 launcher. The launcher verified
the UTF-8 file bytes, nested file, shared hardlink inode, symlink
target, file mode, and mtime. Node and two Chrome rounds matched
native output and exit 0. The machine and devices closed in each
browser round, and Chrome closed at the end. See
`2026-11-25-original-tar`.

## TCP Fast Open listener backlog

`a5f62e7` forwards the x86 `TCP_FASTOPEN` integer backlog to Linux.
The control build returned EOPNOTSUPP. The fixed build sets the backlog
before listen, reads and changes it after listen, and preserves the
backlog and listening state when Linux rejects a negative value.
Native, Node and two Chrome rounds agreed. Both browser rounds
closed the machine and devices, and Chrome closed at the end.
See `2026-11-25-tcp-fastopen-listener`.

## Original rsync

Unmodified Debian x86-64 rsync 3.2.7 ran `-aH --delete` on a local
directory tree. Node and two Chrome rounds matched native output and exit 0, with
exact bytes, hardlink inode, symlink target, mode, nanosecond mtime,
and deletion of an obsolete file. The fixture sets the source mtime
after loading the CPIO so its nanoseconds are present at runtime.
Both browser rounds closed the machine and devices, and Chrome closed at the end.
See `2026-11-25-original-rsync`.

## Original OpenSSL

Unmodified x86-64 OpenSSL 3.0.13 ran AES-128-CTR over a 4,099-byte
fixture with a fixed test key and IV. Node and two Chrome rounds
matched the native ciphertext byte for byte and returned exit 0.
Both rounds closed the machine and devices, and Chrome closed at
the end. See `2026-11-25-original-openssl`.

## Private anonymous pages wiped on fork

`c8f1829` honors x86 `MADV_WIPEONFORK` and `MADV_KEEPONFORK`.
The child zeros marked private backing before applying child TID
state and invalidates cached translations for those addresses.
The parent retains its data. The data fixture checks nested fork,
`PROT_NONE` splits, an unmapped hole, a moved and grown mapping,
and rejection of wipe on shared or file-backed mappings. A
separate executable fixture verifies the child faults on zeroed
code and the parent's cached function still returns 42.

The fixed Linux64 SDK built the complete FEX target. Native Linux,
Node and two Chrome rounds per fixture passed. Each browser round
closed the machine and devices, and both Chrome runs closed.
See `2026-11-25-wipe-on-fork`.

## Fork wipe policy after remap

`5138edc` adds the regression fixture for the existing `c8f1829`
runtime. The `MREMAP_DONTUNMAP` case checks wipe policy on both
surviving ranges. The fixed, equal-length move checks that a wipe
slice and a neighboring keep slice preserve their individual policy.
Both cases passed Node and two Chrome rounds each, including the
machine, device and browser shutdown checks. The native Linux
6.14.0-37 reference passed the first case and returned EFAULT for
the mixed move. The target kernel supports moving multiple VMAs
in the fixed, equal-length path. See `2026-11-25-wipe-remap`.

## Explicit PCRE2 JIT and original GNU grep

An x86-64 executable called the system PCRE2 JIT on a lookbehind
pattern, checked nonzero JIT code size and exact match offsets, and
then executed unmodified GNU grep 3.11 with `-oP`. Node and two
Chrome rounds matched native stdout and exit 0. Every Chrome round
closed the machine and devices, and Chrome closed after the second
round. See `2026-11-25-pcre2-jit`.

## TCP receive queue size

`309ecc1` forwards `TCP_INQ` for x86 socket callers. The x86-64
fixture reads five of nine queued bytes into two iovecs and
checks the four-byte count in `TCP_CM_INQ`. It also verifies a short
option read, invalid-value rejection, disabling the option and
receiving the remaining bytes without ancillary data.

The control build returned EOPNOTSUPP. The fixed SDK built FEX and
the Node and two Chrome rounds matched native stdout and exit 0.
Each browser round closed the machine and both devices. Chrome
closed after round two. See `2026-11-26-tcp-inq`.

## Threaded XZ with cache admission enabled

The unchanged three-block x86-64 XZ image again reached its external
watchdog, this time at 420 seconds, with no exact output or pass
marker. This run used the bounded cache admission code from
`b7d3975` and the older publication advance that still copies the
full graph for its unused return value. The Node process reached
13,558,212 KiB resident at 6:27. The observation is from the Node
process in procfs because the outer launcher reports its own RSS.
The image, command and evidence are identified in
`2026-11-26-threaded-xz-baseline`. Completion and the memory effect
of removing that copy remain open.

## Socket peek cursor

`d368c47` forwards x86 `SO_PEEK_OFF` to Linux. An x86-64 Unix
stream fixture checks that peeks advance the cursor, ordinary reads
move it back relative to the queue, and setting it to -1 restores
non-advancing peeks. The control build returned EOPNOTSUPP. Node
and two Chrome rounds matched native stdout and exit 0. Each round
closed the machine and both devices, then Chrome closed after round
two. See `2026-11-26-socket-peek-off`.

## File allocation and existing shared mappings

JIT `d688cd6` builds the existing file allocation adapter and FEX
`527c3454e` routes x86-64 `fallocate` through it in the Wasm64 build.
The control build did not update mapped aliases after
`FALLOC_FL_ZERO_RANGE` extended an ext4 file. The fixed build matched
the expected bytes, growth and exit status in Node and two Chrome
rounds. Each round mounted a fresh writable ext4 disk and closed the
machine and all three devices. Chrome closed after round two.
Four native fixtures passed for the allocation adapter. The target
run exercised shared mapping growth and zeroing.
See `2026-11-26-fallocate-wiring`.

## Binding before an address is assigned

`2848d69` forwards x86 `IP_FREEBIND` and `IPV6_FREEBIND`. The
fixture checks option length semantics and uses the enabled options
to bind IPv4 and IPv6 documentation addresses locally. The control
returned EOPNOTSUPP. Node and two Chrome rounds matched native
stdout and exit 0. Each browser round closed the machine and both
devices, then Chrome closed. See `2026-11-26-ip-freebind`.

## Versioned exp10 calls through the libm thunk

`d305b1b` routes `exp10` and `exp10f` to the fixed SDK's musl.
The x86 consumer binds both default and GLIBC_2.2.5 compatibility
versions. It checks finite values, infinities, NaN, and errno near
overflow and at adjacent single-precision underflow inputs. Node
and two Chrome rounds matched the native result and expected exit 7.
Both rounds closed the machine and devices, then Chrome closed.
See `2026-11-26-libm-exp10`.

## Loader dependency after changing the root directory

The isolated positive x86-64 path test reached a subsequent JIT
publication and failed at `dlopen("/proc/self/fd/4")` with ENOENT.
The test root has no proc mount. The path conversion draft remains
uncommitted. Root-changing operations need a generated-module
loading path that uses the owned descriptor independently of the
program's pathname root. See `2026-11-26-path-abi-probe`.

## IPv6 traffic class

`d2c7156` forwards x86 `IPV6_TCLASS` to Linux. The fixture
checks independent UDP and TCP socket values, TCP ECN bit
preservation, short option reads, invalid values and resets.
The old build returned EOPNOTSUPP. Node and two Chrome rounds
matched native stdout and exit 0, with machine, device and
browser shutdown. See `2026-11-26-ipv6-tclass`.

## Gamma functions through the libm thunk

`8aae00a` forwards x86 `tgamma` and `tgammaf` at GLIBC_2.2.5
to the SDK's musl implementation. The consumer checks finite
values, poles, infinities, NaN and signed underflow results,
with the expected x86 errno. Node and two Chrome rounds agreed
with native stdout and exit 7. Both rounds closed the machine
and devices, and Chrome closed. See `2026-11-26-libm-tgamma`.

## Smaller rpmalloc span during threaded XZ

An isolated Wasm SDK build with a 64 MiB allocation span ran the
same threaded x86-64 XZ input. Node exited 137 before the expected
output. Sampling observed a resident high-water mark of at least
12,486,144 KiB. Both images and the single-line build patch were
archived. The paired control was prepared without executing it for
this measurement. The allocator change has not been adopted.
See `2026-11-26-xz-rpmalloc-span`.

## Direct sign branches after TEST

`c5444f9` lowers `TEST` followed by `JS/JNS` to a bit test
when the existing liveness pass proves NZCV dead on both edges.
The original 8-, 16-, 32- or 64-bit width determines the sign bit.
The fold can remove the common frontend's one-use carry inversion
chain. Flag reads before the branch or on a successor retain NZCV.

With SMC checks disabled in the isolated IR probe, real x86 decode
exercised all four bit indices and retained NZCV in the two LAHF
cases. The ordinary fixed SDK, with its default SMC configuration,
matched native output and exit 0 in Node and two Chrome rounds.
Those default runs verify semantics. The isolated probe demonstrates
the fold. Both browser rounds closed the machine and devices, then
Chrome closed. See `2026-11-26-test-sign-fold`.

## i386 fallocate and file sync on ext4

FEX `ebf60f971` routes i386 `fallocate` through managed mappings
and preserves the full signed 64-bit offset and length. The i386
fixture punches a hole above 4 GiB and checks that shared and clean
private mappings see zeros, the low-offset sentinel survives, and EOF
stays fixed. The previous FEX executable failed that fixture in Node.

JIT `39813cf` and FEX `c1e3d48f5` write back dirty shared mappings
before `fsync` or `fdatasync` on the matching file. The fixture
observes the extent via `SEEK_DATA` before reading or unmapping,
including `fdatasync` on a read-only descriptor. The previous FEX
executable returned success without exposing that extent. Writeback
covers mappings in the current process. The managed path needs a
temporary descriptor to pin the open file description.

The ext4 fixtures passed under native Linux and the fixed wasm64
SDK in Node. Chromium completed two rounds each for i386 fallocate,
i386 file sync, and x86-64 file sync. Each round verified exact
output and exit status, then closed the machine and three devices.
Chromium closed at the end. The fixtures, initramfs archives, ext4
seed and logs are in `2026-11-26-mapped-file-sync-and-i386`.

## File advice, range writeback, source bind and complex projection

FEX `4ef16415f` keeps the two i386 file-advice layouts and returns
kernel errors with the raw syscall sign convention. JIT `0c19ae3`
and FEX `60df9841d` implement `sync_file_range` submission for
managed shared mappings. The ext4 fixture verifies that WAIT alone
keeps the file sparse, a byte-range WRITE at an offset above 4 GiB
submits the intersecting page, and length zero writes through EOF.
JIT `fa98545` allows an IPv4 TCP client to bind its source address
with port zero and allocate a source port on connect.

JIT `5675f0b` lets an ordinary dynamically linked x86-64 ELF call
`cproj` and `cprojf` at the glibc symbol versions. The fixture
checks both widths, signed zeros, quiet and signaling NaNs, infinity
and the guest MXCSR side effects with DAZ enabled and disabled.

Node and two Chromium rounds per fixture matched exact expected
output and status. The browser rounds closed the machines and
devices before closing Chromium. The earlier FEX executable failed
the file-advice, bind and x86-64 range fixtures. The native Linux
6.14 file-advice reference accepts a negative offset that the fixed
target rejects. The fixture records these kernel-specific outcomes.

JIT `6dec0ef` drops an unpublished generation once the last caller
discards its handle. A local CodeManager fixture confirms a failed
publication can be abandoned and the next compilation can publish
without including the failed body. The existing retry test still
confirms byte-identical retries while callers hold live handles.
The fixed Wasm SDK build and the program runs above used the same
CodeManager. The injected publication failure was verified natively.
Evidence is in `2026-11-26-independent-runtime-capabilities`.

## Ownership paths, IPv6 flow labels, complex components and rounded word multiply

FEX `c980af38b` translates i386 `chown32` and `lchown32` pathname
arguments through the existing software-address-space adapter.
The i386 ELF covers regular files, symlinks, dangling symlinks,
unchanged ownership sentinels and invalid addresses.
JIT `6af50d6` supports the IPv6 automatic flow-label socket option.
The consumer checks independent socket state, short inputs and
outputs, and failed full-width reads.
The preceding FEX binary failed both ELF fixtures.

JIT `fe52d57` adds x86-64 `creal`, `cimag`, `conj` and their float
versions at `GLIBC_2.2.5`. An ordinary dynamically linked x86 executable
checked signed zeros, NaN payloads, and preserved x86 floating-point
environment state through the six real symbol relocations.

FEX `a90773792` and JIT `8b870f0` give legacy MMX/XMM `PMULHRSW`
a Wasm-specific IR node. It lowers to the Wasm SIMD Q15 operation
with an explicit correction for x86's wrapped minimum-times-minimum
case. The native fixture and the emitted Wasm fragment agree lane
for lane, including a true positive maximum and tied operands.
VEX forms still use the existing IR path.

The fixed wasm64 SDK built the combined target. All four ELF
fixtures passed in Node and each passed twice in Chromium. The
Chromium runs checked exact output and status before joining the
machine and devices, and the browser closed. Inputs and results
are in `2026-11-26-next-ordinary-capabilities`.

## Horizontal saturating words, IPv6 do-not-fragment and tagged NaNs

FEX `05a3cafb2` and JIT `91e2daf` lower legacy MMX/XMM
`PHADDSW` and `PHSUBSW` through one Wasm-specific IR node. The
Wasm fragment shuffles the even and odd source lanes and uses
signed saturating SIMD arithmetic. Six x86 cases cover both widths,
signed saturation, operand order, aliases, and a memory operand.
The isolated emitter test also compares the written lanes.

JIT `3e8f591` implements the IPv6 `IPV6_DONTFRAG` option for the
tested stream and datagram sockets. The previous binary returned
`EOPNOTSUPP`. The fixture checks independent state and the native
partial integer semantics. JIT `7703918` adds `nan` and `nanf` at
`GLIBC_2.2.5`. A dynamically linked x86-64 consumer exercises the
linker relocations, payload bits, overflow errno for the pinned glibc
2.39 reference, and unchanged floating-point environment.

All three ELF programs passed under the same fixed wasm64 SDK in
Node and in two Chromium rounds each. Exact output and exit status
were checked, then the machines and devices closed, followed by
Chromium. Evidence is in `2026-11-26-horizontal-vector-capabilities`.

The i386 legacy `signal` registration draft stays outside this
build. The pinned kernel installs it with `SA_RESETHAND | SA_NODEFER`.
Wasm delivery consumes `SA_NODEFER` but needs a synchronized reset
of the guest action before entering the handler to support
`SA_RESETHAND`. A native i386 registration reference and the draft
are in `2026-11-26-i386-legacy-signal-draft`.

The GNU Make reference uses a separate child stack and
`CLONE_VM | CLONE_VFORK | CLONE_CLEAR_SIGHAND`. Its child needs
shared x86 memory to return an exec error. The existing private-copy
launcher owns a copied FEX thread state, while the shared callback
vfork loader gate prevents module publication in the child. A
shared-memory launch therefore needs a separate child execution
state and a publication path that preserves the suspended parent's
module and slot ownership. The acceptance cases must include both
successful shell exec and failed exec reported to the parent.

## Byte shuffles, raw i386 nice, minimum IPv6 hop count and total order

FEX `1f152ff90` and JIT `a5c2397` lower legacy MMX/XMM
`PSHUFB` through a Wasm-specific IR node. The mask drops the ignored
index bits while retaining bit 7. The Wasm swizzle then performs
selection and produces zero for indices with bit 7 set. The isolated
emitter case checks all 256 input indices at both widths. The two
native x86 fixtures include memory operands and an aliased result.

FEX `d9b30c33c` normalizes i386 raw `nice` success to zero while
preserving the errno result. The priority update still uses the
SDK libc path. JIT `e55ab8b` exposes `IPV6_MINHOPCOUNT` through
the existing IPv6 socket adapter. The previous binary failed
both fixtures. JIT `626b491` supplies the by-value and pointer ABIs
of `totalorder` and `totalorderf` at `GLIBC_2.25` and `GLIBC_2.31`.
The dynamic x86-64 consumer checks signed zeros and NaN encodings
and confirms the floating-point environment stays intact.

The five ELF fixtures matched reference output and exit status in
Node and in two Chromium rounds each. Both rounds completed machine
and device shutdown before the browser closed. Evidence is in
`2026-11-26-byte-shuffle-capabilities`.

## Unmodified GNU readelf with compressed DWARF

The original Ubuntu x86-64 GNU readelf 2.42 binary ran
`--debug-dump=info` on an ELF object whose debug information used
zlib compression. The root filesystem used the matched x86 libz
replacement and Wasm host library. The fixed target from the
preceding checkpoint matched native stdout byte for byte, including
the fixture's function DIE. Node and two Chromium boots exited zero
and completed shutdown. The input, unchanged executable and logs
are in `2026-11-26-original-readelf-dwarf`.

## MMX PALIGNR, IPv6 interface selection, and magnitude ordering

JIT `14d0eba` lowers byte extraction for the MMX form of `PALIGNR`.
The ELF checks every in-range offset, out-of-range zero fill, tied
operands and the existing XMM path. JIT `e179599` forwards
`IPV6_UNICAST_IF` while preserving its network-order interface
index and Linux option length rules. The fixture uses the loopback
interface with TCP and UDP and checks selection, reset and errors.
JIT `87b34ff` supplies the float and double `totalordermag` bindings
for both `GLIBC_2.25` and `GLIBC_2.31`. The linked consumer checks
both calling conventions and the unchanged floating-point state.

With FEX `1f152ff90` and the pinned Wasm64 SDK, all three ELF cases
matched the required output and exit status in Node 24.18.0.
Chromium 153.0.8010.36 ran each image twice, verified the same
results and completed machine, device and browser shutdown. The
images, build identities and logs are archived in
`2026-11-26-portability-capabilities`.

## Original GCC 12 cc1 probe

The original x86-64 `cc1` was run on a small C translation unit
with a native `-O2` assembly reference. The first run hit a thunk
load assertion. Staging the matching Wasm libz moved execution to
the compiler's missing `stdc-predef.h` diagnostic. With that header
staged, the runner reached its 150-second watchdog before a result
marker. Assembly equality and orderly shutdown remain unverified.
The final image, earlier logs and reference are checksummed in
`2026-11-26-gcc-cc1-probe`.

## Packed MMX operations, IPv4 socket selection, and NaN classification

JIT `db62541` handles the 64-bit lane shuffle used by MMX
`PHSUBW`, `PHSUBD` and unpack instructions. JIT `ced4fc9`
allows x86 callers to choose their IPv4 egress interface and bound
ephemeral ports on a socket. Its UDP fixture checks that Linux
actually allocates a loopback port within the requested range.
JIT `1b0cb15` resolves the float and double glibc
`issignaling` macro dependencies at `GLIBC_2.18` and tests
classification without changing the floating-point environment.

All three fixtures matched output and exit status in Node 24.18.0.
Chromium 153.0.8010.36 completed two rounds for each, including
machine, device and browser shutdown. The SDK identity, test images
and logs are in `2026-11-26-ipv4-mmx-issignaling`.

## Original GCC 12 cc1 stage isolation

The original compiler's `-E` output was byte-identical to native
GCC in Node and in two Chromium rounds, with orderly shutdown.
On the same preprocessed translation unit, `-fpreprocessed
-fsyntax-only` exited zero and closed the Node machine. Assembly
generation produced no result marker within the 150-second
watchdog at either `-O2` or `-O0`. A slow or stuck path beyond
syntax checking remains to be identified. The two executable
revisions, stage arguments and exact images are checksummed in
`2026-11-26-gcc-stage-probe`.

## GCC assembly generation and cold-code publication

A private sampling build recorded completed JIT compilations and
guest dispatch progress through the original 150-second watchdog.
With a 420-second budget, unmodified GCC 12 `cc1` compiled the
preprocessed C input at `-O0` in Node. The output matched native
assembly byte for byte and the runner exited after shutdown.
The sampled counter reached 13,056 completed compilations. The
isolated diagnostic patches, logs and images are in
`2026-11-26-gcc-dispatch-trace`. The normal build at `7328e77`
also matched the native `-O0` assembly in Node and shut down.
Chromium 153.0.8010.36 ran the same image twice and matched the
native assembly each time. Both machines and their devices closed,
followed by the browser. The first browser attempt hit its
240-second per-round deadline, and the successful run used
480 seconds per round. The image and logs are in
`2026-11-26-gcc-regular`.

JIT `7328e77` reserves its generation records before host
publication and grows that storage only when full. Existing
CodeManager tests passed. Node and two Chromium rounds exercised
real code publication through the socket fixture and shut down
normally. Compiler throughput was not measured for this change.

JIT `101d6c5` adds the Linux socket incoming CPU and NAPI queries,
including the incoming CPU setter. JIT `bcc8ecb` supplies
`canonicalize` and `canonicalizef` at `GLIBC_2.25`, keeping
signaling-NaN handling and the invalid exception in guest FP state.
Both ELF cases passed Node and two Chromium rounds with verified
shutdown. The corresponding record is in
`2026-11-26-socket-canonicalize-growth`.

## Retirement, disk queries, and signaling equality

JIT `e638797` skips the generation retirement and pruning scans
when no work is pending. Native tests include a release callback
that destroys an already-visited generation, which retires on the
following flush. The executable-byte invalidation fixture returned
the new instruction result in Node and two Chromium boots.

FEX `4f96009dc` routes two block property ioctls to JIT `92d30d1`.
The x86-64 and i386 programs checked the stable 64-bit disk
sequence and the 16-bit rotational value on a real read-only
virtio disk. Each passed Node and two Chromium boots. JIT
`ac844ec` exports glibc `iseqsig` for float and double through
the guest signaling comparisons, preserving guest FP flags
and errno. Its ELF consumer passed the same environments.
All browser runs verified machine, device and browser shutdown.
The source identities and images are in
`2026-11-26-retirement-disk-iseqsig`.

## Full GCC optimization and engine code space

The same accepted `-O0` initramfs matched native assembly again on
Node 24.18.0 with the public runtime at `83cdbae`. The timed run
took 226 seconds and the runner exited after machine shutdown.

GCC 12 `cc1 -O2` on ordinary C source reached the Wasm committed
code space limit on the same runtime. Node aborted at 406 seconds
with peak process RSS 20,900,332 KiB and status 134. The pinned V8
default limit was 4,095 MiB of committed Wasm code. The run produced
no assembly comparison or shutdown success. The current Linux module
transport calls musl `dlclose` and reports deferred retirement because
the loader retains admitted modules. Logical slot retirement therefore
does not establish engine code reclamation. The exact image, native
reference, runtime output, and failure log are in
`2026-11-26-gcc-o2-candidate`. With Wasm tier-up disabled, the same
image failed at the same engine limit. A default-Node run changing only
the shared caller-wrapper implementation from distro `aa5cb25` also
hit that limit. Both exited 134 and the logs are archived. Further
work on this corpus needs a lifecycle that can bound the number of
resident generated modules and reclaim their slots and engine
references after all users quiesce.

## Mapping discard, adjacent floating-point values and split VEX

JIT `ed31ac1` routes `MADV_DONTNEED_LOCKED` through the current
software mappings' discard path. The x86 ELF checks byte-exact
zeroing, neighboring pages, and the mapped prefix/suffix on either
side of a hole. The software mappings currently carry no VM_LOCKED.
JIT `b792959` exports the four float/double directional stepping
functions at GLIBC_2.24. The consumer checks signed zero, denormal
flags, DAZ, NaN payloads, and errno using real versioned bindings.
FEX `1b3d4f781` routes VEX `VPMULHRSW` through the existing Wasm
Q15 operation for each XMM-width half. JIT fixture `aa4142c`
checks XMM upper-half clearing, YMM memory and aliased register
operands, and overflow wrapping. The default feature profile
remains in use.

All three ELF consumers matched their expected output and exit
status in Node and in two Chromium 153.0.8010.36 boots each. The
Node runners completed shutdown, and Chromium recorded each
machine and both devices closing before final browser shutdown.
Images and logs are archived under `2026-11-26-madvise-libm-next-step`.

## Split VEX masks, floating-point extrema and admission lifetime

FEX `c7aae39a5` uses the Wasm sign-bitmask IR for each XMM-width
half of `VMOVMSKPS`, `VMOVMSKPD` and `VPMOVMSKB` and combines
the masks in x86 lane order. The fixture at JIT `bec38b2` checks
all six XMM/YMM forms and full register zero-extension.
JIT `5d9382d` supplies eight GLIBC_2.35 floating-point maximum
and minimum exports. The x86 consumer checks versioned ELF
bindings, signed zero, NaN selection and payloads, DAZ, exception
flags and errno. Both programs matched their expected output and
exit status in Node and two Chromium 153.0.8010.36 boots each.
Machine, devices and browser completed shutdown. A renderer was
killed in the first concurrent run while the compiler was live.
The serial retry and the earlier crash record are archived under
`2026-11-26-vex-masks-libm-extrema`.

The same GCC `-O2` image with the earlier wrapper sharing and
the admission-lifetime changes from distro `a9d6218` still hit
V8's committed Wasm code limit. This exact run ended with status
133 after 428 seconds. The initial admission-only modules no
longer have committed loader references, while the instantiated
dynamic modules still remain resident for the process lifetime.
The layered JavaScript files and exact result are archived under
`2026-11-26-gcc-o2-no-admission-retention`. Further runs of this
image need a change to instantiated-code ownership and reclamation.

## Private generated-code arena

JIT `bc54f70` adds the opt-in `FEX_WASM_PRIVATE_CODE_ARENA` build.
In this build each JIT runtime publishes into a separate table64 on its
own Worker. Generated blocks share the process memory and import the
typed Wasm helpers directly, including v128 parameters and results.
Releasing a generation clears table entries and drops the engine
references owned by the arena. Generations remain monotonic when slots
are reused. Regular dynamic objects stay on the existing table and
loader.

The C++ transport caps live generated source bytes at 128 MiB and live
slots at 16,384. At a cache miss after either half-capacity watermark,
the owning thread clears its RIP mappings and releases the translated
blocks before recompiling. Cleanup waits for the outermost generated call
to unwind. These bounds measure retained input bytes and slots. The
engine determines when to reclaim native code and its pages.

Build FEX with `-DFEX_WASM_PRIVATE_CODE_ARENA=ON`, or pass
`--private-code-arena ON` to `scripts/build-fex-sdk-wasm64.sh`. Build
the matching private runtime with `scripts/build-private-code-arena-runtime.py`
using the pinned distro source, TypeScript and wasm64 kernel assets.
Pass the staged `kernel/dist/index.js` as `--kernel-js`. The default
build continues to use the standard Linux transport.

The native C++ module dumper and Node executed 5,000,000 mutual tail
transitions. After release, an indirect call into the empty slot trapped
and the stale lease stayed invalid after reuse. The fixed SDK then
built the arena-enabled FEX. A real x86 ELF traversed 18,000 distinct
indirect-jump blocks and revisited the first four with exact sums. The
normal Node runner finished in 15.36 seconds and awaited shutdown.
Chrome 153.0.8010.36 completed the same ELF twice, awaiting both machines,
their devices and the browser. The corpus exceeds the transport's total
slot capacity even before replay.

JIT `c0849a4` provides eight GLIBC_2.35 float and double magnitude
extrema functions. The real x86 ELF matched native behavior for ties,
NaN, DAZ and floating-point state. The standard transport and the arena
variant each passed one Node run and two Chrome rounds, including
shutdown. These checks used the private runtime staged from distro
`9d76343` for the arena variant. Inputs and logs are archived under
`2026-11-26-private-code-arena`.

The original GCC `-O2` image was replayed with only the FEX module
replaced. The whole-cache eviction version reached the 950-second
runner deadline with peak RSS of 4,641,788 KiB and status 124. It did
not reach V8's native-code limit during that interval. Assembly and
shutdown were unverified. The exact input and terminal logs are in
`2026-11-26-private-code-arena`.

JIT `6f3df6b` reattaches the arena after an existing private process
copy. The child detaches the copied numeric arena ID without calling
the parent's Worker registry, removes copied lookup and single-step
entries, and retires the copied code handles locally. It then allocates
a new arena on the child Worker before entering x86 code. The parent
keeps its own code. The existing single-thread copy admission remains.
Node and two Chrome rounds passed nested fork, wait, PID, TLS and data
isolation checks, including shutdown. Node also passed the private
`CLONE_VFORK` parent-suspension fixture. Shared-memory thread replay
and additional callback combinations remain outside these results.

JIT `b69a29a` gives recently used generations a second chance and
retires only the selected batch. Both initial and tail dispatch mark
usage. Retirement removes the selected live RIP aliases and their
invalidation records before the transport reuses slots. Bounded
transports index slot ownership directly during publication. The
ordinary transport keeps the existing arbitrary-slot contract.

With the fixed SDK, both Node and two Chrome rounds again completed
the 18,000-block fixture and the nested fork fixture, including machine
and device shutdown. Chrome also reported final browser closure. The
same GCC `-O2` image with the selective policy reached the 950-second
watchdog with status 124 and peak RSS of 4,764,096 KiB. The runner did
not report the expected assembly or normal shutdown. A separate
85-second diagnostic counted 1,447 publications and 774 releases at
the first sample, with 65,868,417 bytes of live input. The byte
watermark is relevant well before the arena runs out of slots.

JIT `be25a03` retires the discarded instance's arena after a successful
exec. A superseded instance stops admitting new calls. Its tables stay
intact until the outermost in-flight generated call returns or throws,
including nested calls across different arenas. An instance whose
construction fails leaves the prior owner untouched.

The x86 memfd exec fixture verified the replacement image's arguments,
environment, exact output and exit status 7 in Node and two Chrome
rounds. All completed shutdown. A separate trace of the same Node
image confirmed one populated old arena was cleared on replacement.
The nested-call engine regression verifies that the retiring owner
still provides an already-active call's Wasm tail target until unwind.

## Worker-local arena ownership and threaded XZ

JIT `2b7777d` batches structural compaction during code retirement.
Per-handle invalidation remains immediate and transport callbacks keep
their previous order. Node ran the 18,000-block eviction workload
through this path with exact output and clean shutdown.

JIT `50a7e1e` creates the arena on the first publication by the
executing Worker. FEX constructs a pthread's compiler on the parent
Worker, so the new thread can reach that point with no host arena
attached. Release and destruction check thread ownership before using
an arena ID. The parent and child can have the same numeric host ID
independently. Private fork still detaches the inherited ID and binds
the child copy afresh.

The old transport reached a dispatcher assertion on the two-CPU
x86-64 pthread fixture. The fixed build verified pthread TLS, mutex,
condition variable, join and return value in Node and two Chrome
rounds. Node also repeated the nested private fork test. The archived
unmodified threaded XZ workload was repacked with only the FEX binary
changed, preserving the 66,000-byte input and reference compressed
output. Two-CPU Node passed the byte comparison in 18.53 seconds.
Chrome passed the same comparison twice and closed both machines,
their devices and the browser. This workload previously hit a
420-second deadline. The images and logs are archived under
`2026-11-26-private-code-arena`.

## Shared cold exits

JIT `4ac6839` emits one register spill and RIP publication epilogue
per translation for budget exhaustion and ordinary guest-memory
faults. A typed Wasm block carries the exit reason while the guest
register values stay in locals. Fault callbacks that need to publish
partial instruction progress keep their existing order.

The first 128 generated modules for the same GCC `-O2` workload
totalled 24,585,537 bytes before the change and 15,792,773 bytes after
it, a 35.8% reduction. Neither sample had started eviction. That
comparison measures generated input size. The full compile and
assembly comparison subsequently passed in Node. It used the same
x86 `cc1`, options, C input and embedded native assembler output.
Only the FEX module was replaced in the image. The run took 543.02
seconds, reached 4,682,380 KiB peak RSS and exited 0 after shutdown.
The embedded expected assembly was verified against the archived
native output. Chromium 153.0.8010.36 completed two rounds with the
same image and byte comparison. Both machines and devices closed
before the browser closed.

Node and two Chrome rounds passed precise memory faults, partial
REP MOVS restart, and the 18,000-block cache test with exact output
and shutdown. The first Chrome attempt for the fault fixture reported
a stage-count error despite showing the expected output in its
transcript. The marker diagnostic and the unmodified harness repeat
each passed two rounds. The initial failure, repeats and size samples
are archived with the exact inputs.

## Indexed block dispatch and contiguous scalar memory

JIT `275d3a2` uses a Wasm `br_table` for translations containing 2–512
IR blocks. Each destination returns to the right IR body, and the
default traps. Single-block and larger translations retain the original
dispatch. Captured production modules with 205, 5 and 10 targets
validated in the engine. The 60-continuation, 18,000-block eviction
and unmodified threaded XZ workloads passed in Node. Chromium verified
continuations and XZ twice, including exact output and shutdown.
The indexed-dispatch and control builds each hit the 300-second limit
on the original CPython zlib workload in paired Node runs. No CPython
performance comparison or acceptance follows from those timeouts.

JIT `d59fbc1` uses fixed-width unaligned loads and stores after the
existing checks prove one contiguous scalar span. Fragmented accesses
still preflight all spans before the first store. Private COW marking
precedes writes and shared writeback marking follows them under the same
guard. The pinned Wasm64 SDK produced direct loads and stores at all
four widths. Node verified precise faults, partial REP MOVS restart,
private file COW after a partial truncate, and pthread synchronization.
Chromium repeated the precise fault and private COW fixtures twice
each and closed both machines, devices and the browser. The exact
images and logs are archived under `2026-11-26-private-code-arena`.

## Packed VEX SIMD, libm payload and exception flags, and original bzip2

FEX `82816c066` routes Wasm64 VEX `VPHADDSW`, `VPHSUBSW` and
`VPSHUFB` through the existing Wasm IR. The established AVX128
dispatcher continues to split YMM halves and zero the upper half
on XMM writes. The x86 fixture verified signed saturation,
per-half shuffle indices and zeroing, and aliased destinations.

JIT `b185668` exports eight x86-64 libm functions at `GLIBC_2.25`.
Six read or write quiet and signaling NaN payloads with exact
integer bounds and invalid-output behavior. The other two query
saved exception flags or set sticky flags without raising a trap.
The guest DSO calls no new host bridge for these functions.
Two dynamically linked consumers verified behavior against native
glibc, including negative zero and preservation of unrelated
x87/MXCSR state. `feupdateenv` still needs complete x87 exception
reconstruction and delivery for overflow, underflow and inexact.

The original Ubuntu bzip2 compressed the same 66,000-byte input
with its original libbz2. The result was byte-identical to native
bzip2 and native decompression recovered the input. All four
programs passed in Node and twice in Chromium with exact output
and status. Chromium closed the machines, both devices and the
browser. The images and logs are in
`2026-11-26-packed-lanes-libm-bzip2`.

## Interpreter startup isolation

The same CPython 3.12 executable was invoked with `-I -S` and a
single print, before the zlib import. Neither the current arena
build nor the earlier legacy FEX executable reached the marker
within 120 seconds with this image and the fixed Linux 7.1.5 runner.
Only the FEX executable differed between the two images. The
legacy run peaked at 11,474,612 KiB. The original Perl executable,
with its native shared libraries, also hit the 150-second deadline
while running the file and regular expression probe. These runs
locate the CPython problem before extension or codec validation
and leave the exact failing startup stage open. Images, transcripts
and native expected output are in `2026-11-26-dynamic-interpreter-startup`.

## Bound Wasm translation size and extend libm

The cold-start trace showed completed publications throughout
both 140-second runs. The last sampled compile counts were
19,456 for CPython and 16,384 for Perl, with sampled bodies as
large as 428,227 and 412,211 bytes. With a 64-instruction limit,
the sampled maxima were 60,673 and 56,086 bytes. Exact output
checks passed after 73.45 seconds for CPython startup and
34.96 seconds for the Perl file and regular expression script.

JIT `6603f38` enforces that limit in its Wasm execution path.
Smaller configured and explicit limits continue to apply,
and single-step still decodes one instruction. The production
build force-recompiled all sampled translation units and was
checked for the absence of the trace marker. Node matched
original Perl output in 42.83 seconds and the original CPython
zlib round trip in 89.70 seconds, with exact status and shutdown.
Chromium verified each program twice, including the exact output,
machine and device shutdown, and browser closure.

The larger original CPython ZIP workflow reached startup and the
import of `importlib._abc` with this production build. The pre-cap
control used the same image and runtime, with only the FEX module
replaced. It reached the initial `io` import. Both runs reached
the 360-second limit before the ZIP output marker.

The capped build ran the original GCC `-O2` assembly comparison
in 191.95 seconds on Node, with a peak of 4,360,816 KiB.
Chromium verified the same assembly in two boots and closed both
machines, devices and the browser. The prior accepted build also
differs in other JIT changes, so the 543.02-second observation
describes that earlier build.

JIT `9898470` adds 12 float and double Bessel symbols at
`GLIBC_2.2.5`. The first target run exposed the sign of zero for
`j1(-infinity)`. The guest handles exact J zero/infinity cases
and Y poles and domain errors, while the bridge handles finite
numerical evaluation. The fixed Node and two Chromium rounds
verified the dynamically linked consumer, expected exit 7,
and shutdown. Finite host floating-point exception and rounding
state still need guest synchronization.

JIT `09ee60a` reserves spare function table entries geometrically.
A fixed Node run of 4,096 small publications reduced table growth
calls from 4,096 to 13. Elapsed ranges overlapped. The original
continuation and 18,000-block eviction images both passed in
Node using only the updated arena source. Chromium verified the
continuation image twice and closed the machines, devices and
browser. The images, logs and diagnostic patches are in
`2026-11-26-interpreter-bessel-capacity`.

## GNU binutils, x86 long double, and SMC branch indexing

The original x86-64 GNU assembler assembled the prior `-O2`
assembly reference. The original GNU linker linked it with a
small entry point, and the resulting x86 ELF executed under FEX
and verified its computation. Node and two Chromium rounds
compared the object and linked executable byte for byte against
native GNU binutils and checked the program's exit and shutdown.
An additional image ran the original GCC 12 `cc1 -O2`, GNU assembler
and GNU linker in one shell session, then executed the resulting x86
ELF. Node and both Chromium rounds verified the assembly, object and
executable byte for byte, along with the computation and exit status.
Both Chromium rounds observed machine and device closure before the
browser closed.

JIT `41cfd49` adds seven versioned x86-64 libm symbols for
80-bit `long double`. The sign functions return through x87 ST(0).
Classification reads the significand, exponent and sign directly
and preserves hosted C exception flags. The consumer exercised
signed zeros, signaling and quiet NaNs, payloads and unusual
x87 encodings. Node and two Chromium rounds verified the
dynamic ELF, its expected status and shutdown. Incidental x87
`FXAM` condition code side effects are outside the C API
coverage of this implementation.

JIT `ad38273` indexes explicit predecessors once for candidate
SMC flag branches. The original branch can compare its predecessor
SSA result only along a unique validated edge. Callable entry
blocks and duplicate edges are excluded. Two flag consumers and
a self-modifying x86 program passed in Node and two Chromium
rounds each, including shutdown. Evidence is archived under
`2026-11-26-binutils-long-double-smc`.

## Versioned roundeven and ZIP cache diagnostics

JIT `74852d3` supplies x86-64 `roundeven` and `roundevenf` at
`GLIBC_2.25`. The dynamic x86 consumer checked both widths across
four rounding modes, signed zero, errno, existing exception flags,
and a signaling NaN with the inexact exception unmasked. Node and
two Chromium rounds verified the expected output, exit status and
shutdown.

At 36,864 cache misses, the original CPython ZIP diagnostic had
seen 14,150 distinct guest instruction addresses. At that same
sample point, the 512 MiB cache saw 20,278 and the executed-twice
retention policy saw 14,073. These counters use guest addresses
and do not identify distinct versions of code at the same address.
The base ran to its 150-second diagnostic limit. The two candidates
ran to their 360-second limits without completing the ZIP workload.
Peak RSS for the larger candidate was 5,530,064 KiB, compared with
4,077,704 KiB for the base and 4,033,396 KiB for the retention
candidate. The default capacity and eviction policy remain in place.
Exact images, patches and logs are archived under
`2026-11-26-zip-misses-roundeven`.

## Masked x87 status and restored state

A static x86 fixture exercised sticky precision, divide-by-zero,
overflow, underflow and invalid flags; explicit denormal-bit
restoration via `FLDENV`; and clearing with `FNCLEX` and `FNINIT`.
It also checked the stack top and a retained x87 value across
`FNCLEX`. Native x86, Node and two Chromium rounds passed the
extended probe. Both Chromium runs verified machine and device
closure, and the browser closed. The original Wasm build failed
the initial status probe.

FEX `3788ed7e2` includes the status changes and defers restoring the
saved status until after internal register conversions in Wasm
reduced-precision `FRSTOR`. A second fixture injects exact f80
register bytes into a saved image, including a value that would
set precision and a value too large for f64. The first candidate
failed with reduced precision. The fix restored the exact saved
sticky flags and TOP in native x86 and Node, with default and reduced
precision on Node. The reduced configuration and the default sticky
probe each passed two Chromium rounds with machine, device and
browser closure. JIT `607fee4` contains both fixtures.
Unmasked exception delivery and generated denormal flags are still
open. Exact images, configuration and logs are archived under
`2026-11-26-x87-frstor-totalorder`.

JIT `851561c` implements `totalorderl` and `totalordermagl` in both
glibc ABIs, by value at `GLIBC_2.25` and by pointer at `GLIBC_2.31`.
A dynamically linked x86 consumer verified 1,296 signed input pairs
per ABI call, including unusual x87 encodings, signed zeros and
NaN payloads. Native glibc, Node and two Chromium rounds matched
the expected results while preserving errno and both x87 and SSE
floating-point state. Both rounds observed machine and device
closure before closing the browser. The same archive contains
the exact target image and logs.

## Unmodified Git reading and updating a repository

The original Ubuntu x86-64 Git 2.43, using its original dynamic
loader, glibc, PCRE2 and zlib, reported the same porcelain status as
native execution. The repository contained a staged rename, a
deleted file, staged and unstaged edits to the same file, and an
untracked nested file.

An unmodified x86 shell then ran separate Git processes to stage all
changes, commit, obtain the new object ID, check for a clean working
tree and read the tracked content back. Node and two Chromium
rounds matched the native output byte for byte, including commit
`59eacf8ef5b1695f14daa95a8b96411f8f83ffc3`. The separate status
workload also passed in Node and both Chromium rounds. All browser
rounds verified machine and device closure before closing Chromium.
The exact images, script, expected output and logs are archived at
`/mnt/s/codex-recovery/linux-wasm-private-20261126/original-git`.

The original Git also repacked the committed repository, verified the
pack, checked object connectivity and read the tracked content back.
With one packing thread selected, Node and two Chromium rounds matched
the native result, including all ten packed objects and a clean working
tree. Both browser rounds waited for machine and device closure.
Images and logs are in
`/mnt/s/codex-recovery/linux-wasm-private-20261126/original-git-repack`.

### Local clone and upload-pack transport

Unmodified Ubuntu x86-64 Git 2.43.0 cloned the packed repository with
`--local --no-hardlinks`. The clone matched native Linux for the commit
ID and checked-out file content, passed `fsck`, and had a clean working
tree. The previous mapping-inheritance build (JIT `4faa533`, FEX
`6c7d57182`) passed this workload in Node and two Chromium 151.0.7922.34
rounds. Both rounds verified machine and device shutdown, and the page
and browser closed.

With `--no-local` and protocol v2, Git launched the normal upload-pack
process. Native Git then started its sideband decoder thread before
forking index-pack. On the same Wasm build, that fork returned
`EOPNOTSUPP` and Git exited 128. The host callback clone rejects snapshots
when another task shares the address space. Protocol-based clone remains
open. The two images, scripts, native syscall trace, and target logs are
under `~/.local/state/codex-private-recovery/20261126/fex-git-clone`.

## Transactional FXTRACT and x86-64 signal return

FEX `c61d6c07e` and JIT `9c557d6` execute full-precision FXTRACT with
one Wasm-specific stack operation. It updates the two result slots,
TOP, tags and x87 status together. Masked stack faults store indefinite
results. An unmasked exception leaves the operands and TOP untouched.
When another FXTRACT encounters an already pending exception, its
dispatcher delivers the matching Linux x86 fault.

The original Wasm build failed the same x86 ELF state probe. The fixed
build passed the state and signal-return probes in Node and two Chromium
rounds each. The signal-return probe verified the divide-by-zero signal,
the second instruction's fault address and saved RIP, the original
negative-zero operand, a clean handler x87 state, and the resumed
status after changing the saved control word and RIP. Both browser
workloads checked machine, device and browser closure. The signal
frame change covers the x86-64 path. Other x87 waiting instructions
still need the common pending-exception path.

An additional Node workload executed the original glibc `libm.so.6`.
All `logbl` values, errno and exception flags matched the native
reference. `ilogbl` matched for normal, subnormal and NaN inputs,
but diverged on signed zeros and infinities. Disassembly and the
observed results identify FXAM classification as the next gap.
The unmodified library uses it to bypass FXTRACT for those inputs.
The exact images and logs are archived at
`/mnt/s/codex-recovery/linux-wasm-private-20261126/x87-extract`.

## Exact FXAM classification and original x86-64 libm

FEX `08d20a6d3` and JIT `368c971` route FXAM through a Wasm x87
operation. It reads the physical stack slot and its occupancy,
classifies raw ext80, and writes only C0 through C3. An empty slot
retains the underlying register sign in C1. The reduced-precision
path classifies the value represented in its binary64 slot.

The direct full- and reduced-precision probes passed in Node and
two Chromium rounds each. A separate consumer loaded the original
x86-64 glibc 2.39 libm. It matched the native output for both `logbl`
and `ilogbl` across all 14 masked cases, including signed zeros,
infinities, subnormals, NaNs and unusual encodings. The comparison
includes the exact result, errno and x87/SSE sticky flags. Node and
both Chromium rounds returned the expected status. Browser runs
waited for machine, device and browser closure.

With exceptions unmasked, this build failed to deliver the first
`logbl` divide-by-zero signal in Node. Three native-passing probes
confirmed that FWAIT, FSTP and FISTP continued past a pending FXTRACT
exception in that build. The
probes distinguish the signal address, unchanged memory/stack state,
and signal return. Images, outputs and source evidence are archived
at `/mnt/s/codex-recovery/linux-wasm-private-20261126/x87-examine`.

## Delivery before waiting x87 instructions

FEX `e486ba7d4` and JIT `86c9c07` mark waiting instructions at
decode, materialize x87 state and test the exception summary before
running the instruction. The ordinary path uses a Wasm flag load
and branch. The fault path uses the existing Linux x86 signal
dispatch. No-wait state operations such as FNSTSW and FNCLEX
retain their access to pending state.

Node and both Chromium rounds matched the native bundle output for
FWAIT, FSTP, FISTP and the FNCLEX control, including fault addresses,
untouched stack and memory, and sigreturn. The same bundle also
rechecked FXTRACT-to-FXTRACT delivery and both original libm functions
with exceptions masked. Both browser rounds waited for machine and
device closure, followed by browser closure.

The original unmasked glibc probe advanced through its first four
cases, including divide-by-zero, denormal and invalid exceptions
from FXTRACT. At the fifth case, FISTP set invalid but failed to
schedule the deferred x87 fault. The library proceeded to set
EDOM and reached an SSE invalid signal. A native probe confirmed
the required distinction: an unmasked invalid FISTP preserves
memory and TOP, while an unmasked precision exception still stores
the rounded result and pops. Source pins, exact images and logs
are at `/mnt/s/codex-recovery/linux-wasm-private-20261126/x87-wait`.

## x87 integer-store commit and original glibc trap ordering

FEX `5f2b6a49b` and JIT `1a1ecaa` route full-precision FIST, FISTP
and FISTTP through the guest-memory path. A conversion computes the
integer and status first. Only after the writable span passes the
guest address-space check does it update x87 state. Unmasked invalid
preserves the destination and TOP. Unmasked precision commits the
rounded integer and any pop before the next waiting instruction
delivers the exception.

For a read-only destination and fresh unmasked invalid, the native
reference exhibited two outcomes. This implementation selects the
write-protection fault at FISTP without changing memory or x87 state.
Exact and inexact writing conversions also preserved both on a
write-protection fault. The bundle exercised the real guest protection
path, all three integer-store encodings, zero and nonzero stack effects,
and the deferred invalid and precision signal cases.

The unmodified x86-64 glibc library passed all seven unmasked
`logbl`/`ilogbl` cases in Node and in two Chromium runs. The suite
checked signal type, errno and the separation between saved x87 and
SSE exception state. It also repeated all 14 masked cases. Node
separately passed the prior-pending FISTP regression. Both browser
rounds verified machine and device closure before closing Chromium.
The exact images, output and logs are archived at
`/mnt/s/codex-recovery/linux-wasm-private-20261126/x87-integer-store`.

## Pathname translation for chroot and pivot_root

FEX `634810dd6` connects both x86 syscall tables to the existing JIT
pathname helpers on wasm64. The helpers copy the x86 process's paths
into host-readable memory, apply the existing FileManager path policy and
invoke the standard Linux syscalls. The previous executable, using the
same private code-arena runtime, returned EFAULT from the valid chroot
call. The new executable successfully changed root and read and removed
a marker there.

The x86-64 pivot_root program mounted independent temporary roots,
changed into a proc-free root, pivoted to the new mount and verified its
device and inode. A function first called after the pivot verified both
root markers, detached the old root and confirmed the new root stayed
usable. This passed in Node and in two Chromium 151.0.7922.34 rounds.
The x86-64 and i386 chroot programs passed the same runtime matrix.
The static i386 program additionally checked EFAULT for a null
path and ENOENT for a missing path or a path outside its new root.
Each browser round waited for the machine and both devices, and the
page and browser closed.

This evidence covers the private code-arena build and disposable machines
with the privileges needed for mount and root changes. The fd-based
loader had previously needed /proc after a root change. Exact images,
the build patch and logs are archived at
`/mnt/s/codex-recovery/linux-wasm-private-20261126/root-change`.

## x87 environment restores and original glibc feupdateenv

FEX `95179357b` derives x87 ES and B from the sticky exception bits
and the restored exception masks in the Wasm frontend. FNSTENV saves
the old state and masks live exceptions after the last successful
store. The native instruction probe covers FLDENV, FNSTENV, FLDCW,
FRSTOR and FXRSTOR. Before the fix, the exact target output showed
missing ES/B for an unmasked overflow and stale ES/B with all
exceptions masked.

The original x86-64 glibc libm uses FNSTENV, FLDENV and FWAIT when
feupdateenv raises overflow, underflow or inexact again. The old FEX
executable returned from the unmasked overflow call without a signal.
The fixed executable delivered SIGFPE at FWAIT with the expected
si_code, restored rounding and masks, and matching x87/MXCSR state.
The masked case preserved the expected sticky flags and returned normally.

The instruction probe and all four glibc modes passed in Node and
twice each in Chromium 151.0.7922.34. Both browser rounds for each
mode waited for the machine and devices, and the page and browser
closed. JIT `b32adb9` records the fixtures. Images, versions and
logs are archived at
`/mnt/s/codex-recovery/linux-wasm-private-20261126/x87-environment`.

## i386 legacy signal registration and delivery

FEX `6d3b3a0be` gives i386 syscall 48 the Linux one-shot and
nondeferred flags and returns registration errors. JIT `9a34233`
consumes an installed one-shot action at delivery, using a snapshot
of the original action for that invocation. Registration and action
selection share a lock. Host signals are blocked before taking it
and restored after release. The lock is released before dispatching
the handler, so it can query its disposition or register a new one.

The original candidate executable returned success for an invalid
signal in the registration probe. The fixed build matched native
i386 for registration errors, action flags, and prior handler
returns. A second consumer sent itself SIGUSR1. Inside the legacy
handler it observed SIG_DFL and an unblocked SIGUSR1. After
sigreturn it checked the interrupted registers and stack.

Both consumers passed Node and two Chromium 151.0.7922.34 rounds.
Both browser runs awaited the machine and devices, and closed the
page and browser. Node also passed the x86-64 POSIX timer and glibc
overflow-signal controls. Exact images, patches and logs are at
`/mnt/s/codex-recovery/linux-wasm-private-20261126/legacy-i386-signal`.

## Pathname exec after changing root

A static x86-64 consumer copies itself into a new root and calls
execve on /leaf. The replacement checks its custom argv[0], an
argument with spaces, the environment and AT_EXECFN. With the
existing plain launcher or the OP binfmt_misc registration, a
proc-free root returned ENOENT from execve. The isolated OPF
registration let the kernel start the replacement FEX image.

In the proc-free case, the replacement FEX loaded the target ELF
and reached thread creation. The last startup trace is entry to
GetWasmAddressSpace, after which the caller caught std::bad_alloc.
Adding /tmp alone reproduced the same error. The equivalent exec
without changing root reached the x86 entry and passed. With a proc
mount in the new root, the restored production FEX binary passed
in Node and in two Chromium 151.0.7922.34 rounds. Chromium waited
for the machine and devices on each round before closing the page
and browser. The remaining proc-free failure is before execution
of the replacement x86 program.

The first OPF rule and trace code were isolated experiments. Those
images, comparison sources, patches and logs are archived at
`/mnt/s/codex-recovery/linux-wasm-private-20261126/chroot-exec`.

The follow-up isolated the failure to the optional bundled glibc
jemalloc interposer. Its probe of /proc/sys/vm/overcommit_memory
falls back to a PROT_NONE reservation with procfs absent. The
replacement FEX failed its first guest address-space allocation
after the platform rejected that reservation. A standalone SDK C++
consumer passed its malloc, realloc, calloc, new and mmap checks in
all four combinations of direct launch and chroot plus exec,
with and without procfs.

FEX `d3c45c284` defaults the wasm64 profile to SDK musl allocation
and keeps the internal FEX allocator enabled. JIT `64f66a2` adds
the x86-64 regression and uses a fixed interpreter for the test
launcher's opt-in binfmt_misc mode, matching the installed rule's
file lifetime across a root change.

With the rebuilt FEX and the previous FEXServer, the proc-free
pathname exec and the libz custom-allocator stream copy passed
Node and two Chromium 151.0.7922.34 rounds each. The browser
waited for the machine and both devices before closing the page
and browser. The libz consumer checked exact output and exit status.
The independent FEXServer relink exposed a guest stack growth
dependency. JIT `73b63c3` and FEX `9d964c0e7` remove the direct
dependency from Core and install the existing growth operation
through a private LinuxEmulation service for active x86 threads.
FEX and FEXServer both relinked with the fixed SDK. The proc-free
pathname exec and libz stream copy passed again with both rebuilt
executables. The timerfd regression also passed. It checks that an
invalid fd leaves the mapping intact and that a valid gettime
copies the result across the boundary into a grown guest stack.
All three passed Node and two Chromium rounds with machine and
device shutdown followed by page and browser closure.

The pathname exec result applies to fixed binfmt_misc registration.
The private recovery directory under
`~/.local/state/codex-private-recovery/20261126/chroot-exec-allocator`
contains the fixtures, images and logs.

## Narrow x87 loads and nexttoward

The first x86-64 libm consumer failed on a subnormal operand.
The x87 conversion helper widened the value without setting the
denormal flag for FLD. JIT `0f44487` and FEX `fbec84d5e` give
narrow FLD its own Wasm IR operation and conversion tag. The helper
checks the original bits, sets DE, and sets ES/B when the exception
is unmasked. FLD still pushes the widened value. The existing
waiting-instruction path handles pending exceptions. Other users
of the generic floating-point conversion keep their existing path.

JIT `63014c7` exports x86-64 nexttoward and nexttowardf at
GLIBC_2.2.5. It compares the direction at x87 extended precision
and preserves the return bits and guest floating-point exceptions.
The linked consumer checks fifteen cases for both widths under
four rounding modes, including signed zero, NaNs, underflow and
overflow. It compares errno, MXCSR and the x87 status word.

FEX and FEXServer rebuilt together. The independent FLD instruction
test and the full libm consumer passed Node and two Chromium
151.0.7922.34 rounds apiece. Both browser runs waited for the machine
and devices, then closed the page and browser. The fixed images,
baseline failure, and logs are in the private recovery directory
under `~/.local/state/codex-private-recovery/20261126/libm-nexttoward`.

## Original GnuPG dearmor

The original Ubuntu x86-64 GnuPG 2.4.4 ran with its original library
closure, including libgcrypt 1.10.3. It decoded a public deterministic
ASCII armor fixture back to the exact binary bytes produced by native
GnuPG. Node and two Chromium 151.0.7922.34 rounds checked the bytes
and exit status. Chromium waited for machine and device shutdown
and closed the page and browser. GnuPG reported insecure memory in
the target. The fixture uses public input and exercises decoding
without key handling. The image and evidence are under
`~/.local/state/codex-private-recovery/20261126/original-gpg`.

## x87 masked FADD and long double roundeven

The full x86-64 libm client exposed FADD returning a positive quiet
NaN with a payload for an unsupported x87 input encoding. Native
x86 returned negative indefinite and set IE. JIT `34dd1bb` checks
the explicit integer bit on both operands before masked FADD and
returns those exact bits. The active case requires the invalid
exception to be masked.

JIT `9500dd2` exports roundevenl at GLIBC_2.25. Finite values are
rounded in the original 80-bit encoding, retaining signed zero
and avoiding changes to the guest precision, rounding control
and inexact exception status. The fixture checks 480 combinations,
including native NaN propagation and the unsupported input case.
It passed Node and two Chromium rounds with machine, device,
page and browser closure. The prior nexttoward client also
passed against the rebuilt FEX in Node. The exact images and logs
are under `~/.local/state/codex-private-recovery/20261126/libm-roundevenl`.

## Original Zstd with two compression workers

The original Ubuntu x86-64 Zstd and its installed dependencies
compressed a deterministic 5.7 MiB file at level 5 with `-T2`.
The original native executable produced the expected archive.
Native Zstd decompressed that archive back to the exact input.
The FEX target matched the archive bytes and exit status in Node
and two Chromium 151.0.7922.34 rounds with two virtual CPUs.
Chromium awaited machine and device shutdown before closing the
page and browser. The exact image, package versions and logs are
under `~/.local/state/codex-private-recovery/20261126/original-zstd`.

## x87 FPREM, FPREM1 and long double remainder

JIT `4e3ad4d` and FEX `1b5780d07` route full-precision Wasm x87
remainder through the exact 80-bit implementation. A standalone x86
fixture verified quotient flags, partial completion, the final value
and an unmasked denormal exception in Node and two Chromium rounds.

JIT `5971d8e` preserves the masked denormal flag during quiet x87
comparisons. JIT `a803493` exports `fmodl` and `remainderl` at
`GLIBC_2.2.5`. The dynamically linked x86 consumer verified exact result
bits, errno and floating-point exception flags in Node and two Chromium
rounds. Both browser rounds awaited machine and device shutdown, and the
page and browser closed. Runtime images and logs are archived under
`~/.local/state/codex-private-recovery/20261126/x87-remainder`.

## Long double remquo and original GNU find

JIT `0b9ab93` records a masked denormal operand on x87 multiplication.
The original remainder candidate exposed the missing flag for infinity
times the smallest subnormal. JIT `5668f3e` exports `remquol` at
`GLIBC_2.2.5`. The dynamic x86 consumer checks exact remainder bits,
signed quotient modulo eight, exception flags, errno and quotient
storage. Some glibc inputs return eight or negative eight where this
implementation returns zero, all of which have the required low bits.

The original Ubuntu x86-64 `find` located both aliases of a hard-linked
file, reported each with a link count of two, and used `-exec` to run
the original `basename` and collect its output. The test supplies
ordered starting paths so directory enumeration order does not affect
the native output oracle. Both programs ran with the normal libraries.

Both workloads passed Node and two Chromium 151.0.7922.34 runs. Each
browser case awaited machine and device shutdown, then closed its page
and browser. Images and logs are under
`~/.local/state/codex-private-recovery/20261126/libm-remquol` and
`~/.local/state/codex-private-recovery/20261126/original-find`.

## Extended precision square root and original GNU awk

JIT `065cd4b` exports `sqrtl@GLIBC_2.2.5`. The x86 shim uses FSQRT
for extended precision and reproduces the native glibc negative-domain
result, errno and SSE invalid flag. A dynamically linked x86 client
checked 56 cases across four x87 rounding modes, with independent SSE
rounding control, exact result bits and floating-point flags.

The original Ubuntu GNU awk loaded the original `ordchr` and `filefuncs`
shared libraries. The program used one extension to read the input file's
metadata and the other to convert characters, then sorted and printed
the grouped data. The result matched native output byte for byte.

Both workloads passed Node and two Chromium 151.0.7922.34 rounds.
The browser checks awaited machine and device shutdown in each round
and closed the page and browser. Images and logs are under
`~/.local/state/codex-private-recovery/20261126/libm-sqrtl` and
`~/.local/state/codex-private-recovery/20261126/original-gawk`.

## Extended precision frexp and original GNU xargs

JIT `e42fe0a` exports `frexpl@GLIBC_2.2.5`. It splits the input into
the exact signed extended-precision fraction and exponent at the default
x87 precision. Normalization of exponent-zero inputs uses the x87
multiply path and observes the precision control and exception flags.
The dynamic x86 consumer checked 121 fixed cases, including the smallest
subnormal, payloads, exponent output width and control-word preservation.

Ubuntu's original GNU xargs ran `-0 -a items -P 2 -n 1` with the original
GNU basename. Six NUL-separated arguments included whitespace, a newline
and quoting characters. All six child invocations produced the expected
line and xargs returned success.

Both workloads passed Node and two Chromium 151.0.7922.34 rounds.
Each browser round awaited machine and device shutdown before page and
browser closure. Images and logs are under
`~/.local/state/codex-private-recovery/20261126/libm-frexpl` and
`~/.local/state/codex-private-recovery/20261126/original-xargs`.

## Extended precision modf and the original Ninja spawn failure

JIT `1e4f6b5` exports `modfl@GLIBC_2.2.5`. The dynamically linked
x86 consumer checks the exact integral and fractional encodings,
signed zero, NaN payloads, exception flags and guarded output storage
across four rounding modes. At explicitly reduced x87 precision, the
implementation preserves finite extended values even in the cases where
the native glibc reference rounds `LDBL_MAX` to infinity. Node and two
Chromium 151.0.7922.34 rounds passed, including machine and device
shutdown and page and browser closure. Evidence is under
`~/.local/state/codex-private-recovery/20261126/libm-modfl`.

The original Ninja 1.13.2 build completed two independent file targets
and a dependent shell command on native Linux. On Wasm the same build
stops at the first `posix_spawn` with `EOPNOTSUPP`. The native trace
identified `clone3(CLONE_VM | CLONE_VFORK | CLONE_CLEAR_SIGHAND)` with
a separate child stack, the same required contract as GNU Make.
Acceptance needs both the successful shell launch and the original
exec error when the child cannot start. The immutable reproduction and
logs are under `~/.local/state/codex-private-recovery/20261126/original-ninja-spawn`.

## Generated code in a borrowed-address-space callback

JIT `518b83a` exercises the existing standard shared callback clone
through Linux, using the private generated-code import adapter. The
parent creates an arena and publishes a block. A child using a separate
callback stack creates its own arena and publishes a different block,
using the same numeric arena ID, slot and generation. The child calls
its block, destroys its arena, publishes the result to shared memory
and exits 73. The parent sees that result when clone returns, reaps the
child and calls and releases its original block successfully.

Node and two Chromium 151.0.7922.34 rounds verified these stages. Both
browser rounds observed machine and device shutdown, then page and
browser closure. Inputs, exact runtime source revision and logs are
under `~/.local/state/codex-private-recovery/20261126/shared-vfork-generated-code`.

This establishes a per-Worker generated-code path using the existing
adapter. The x86 launch still needs independent emulator CPU and signal
state, defined host TLS ownership, and agreed cleanup at child exec or
exit. Existing shared loader restrictions remain in effect.

## Host TLS and signal dispositions during shared vfork

JIT `cf1cbe7` extends the generated-code probe to report the host
TLS addresses. In Node and two Chromium rounds, the parent's and
child's `errno` addresses matched, as did the addresses of an ordinary
compiler-generated TLS variable. A temporary child write was visible
through the parent's address and was restored before exit. A child
`SIGUSR1` disposition change stayed in the child. The parent preserved
its original handler and code arena. The browser checked the exact TLS
stage, pass and machine, device, page and browser closure. Evidence is
under `~/.local/state/codex-private-recovery/20261126/shared-vfork-host-state`.

JIT `8f8a794` verifies separate host TLS storage in the same callback
profile. The private probe uses the pinned musl `d485dfd` internal
headers and static startup archive. It prepares a distinct libc TLS
record and compiler TLS block. The child installs its kernel thread
pointer with `set_thread_area`, initializes compiler TLS from its
template and checks that both addresses differ from the parent's.
The parent retains its thread record, errno and TLS contents, reaps
the child with status 73 and releases the three child mappings.
The exact image passed Node and two Chromium rounds with full closure.
The executable SHA-256, source and logs are under
`~/.local/state/codex-private-recovery/20261126/shared-vfork-isolated-tls`.
The probe covers the startup image's compiler TLS and the libc thread
record. Allocator state, FEX thread registration, dynamic TLS and
exec-time cleanup still require integration checks.

The private CMake target `FEXWasmBorrowedForkTLS` now contains the
reusable TLS owner. Set `FEX_WASM_BORROWED_FORK_MUSL_SOURCE` to the
musl source used by the SDK, and build `FEXWasmSharedVForkIsolatedTLS`
to link the probe with that owner. The helper allocates independent
libc TLS and zeroed key storage, initializes compiler TLS in the child
and reclaims both mappings after the child stops using them. The probe
uses stock allocation and pthread key access in the child and checks
the parent's retained key value and TLS. It covers normal exit, a
successful exec and ENOENT returned to the parent through shared memory.
The CMake-built image passed Node and two Chromium rounds with machine,
device, page and browser closure. Evidence is under
`~/.local/state/codex-private-recovery/20261126/borrowed-fork-tls-helper`.
FEX child registration and guest signal state remain separate integration work.

## Translated clone3 child with borrowed address space

FEX `82c70721d` and JIT `548a697` add the opt-in
`FEX_WASM_SHARED_GUEST_VFORK` configuration. It requires software
mappings, the private Worker code arena and the SDK's matching musl
source. The callback installs independent host TLS before creating a
child FEX frame and JIT runtime. The child uses the parent's x86 address
space, starts at the supplied x86 stack top and releases its runtime
before returning an exit status.

The same static x86 ELF passed on native Linux and on the fixed Wasm64
SDK in Node 24.18.0 and two Chromium 151.0.7922.34 rounds. The parent
observes the child's shared write before calling wait4, then checks the
returned PID and exit status 37. The launcher checks the program's exact
output and exit status 7. The Node runner awaits shutdown. Both Chromium
rounds confirmed machine and device closure before the page and browser
closed. The exact image, input hashes and logs are under
`~/.local/state/codex-private-recovery/20261126/fex-shared-clone3`.

This profile handles one x86-64 clone3 flag combination with a supplied
stack and a sole tracked parent. It blocks child signals and allows exit
and process identity syscalls. Child exec, signal semantics, cleanup after
abnormal child termination and unmodified posix_spawn consumers remain
pending.

### Exec replacement and failure recovery

FEX `549e20981` and JIT `699acd0` reuse the existing FEX pathname
and argument preparation for a borrowed x86-64 child's execve. The child
captures the resolved host request in the shared launch owner, unwinds
its translated execution and releases its code and signal resources
before calling the host kernel. If exec fails, it restores the host
signal actions and resumes at the next x86 instruction with the
kernel's negative errno.

The static x86 fixture first executes a readable ELF with mode 0644.
The host returns EACCES, the child resumes and the parent reads that
result before wait4. A second child replaces itself with the x86
fixture and checks argv, environment and exit status in the new image.
Native Linux, Node and two Chromium rounds passed. Node awaited shutdown
and both browser rounds confirmed machine and device closure. The
matching image and logs are retained under
`~/.local/state/codex-private-recovery/20261126/fex-shared-exec`.

The unmodified Ninja and GNU Make still failed in this revision.
Target traces confirmed that clone succeeded and both reached x86
rt_sigprocmask in the borrowed child. Ninja then requested setpgid.
Make requested getuid and setresuid. These pre-exec operations are
a separate increment.

### Process setup for GNU Make

FEX `750e6dfce` and JIT `77e5088` let the borrowed child preserve a
logical x86 signal mask through exec and use host task-local process
group, credential, descriptor and resource-limit operations. The host
Worker keeps its physical signals blocked during translated setup.
The child passes its requested mask to the replacement image. The
parent retains its own mask and process group.

The extended x86 fixture checked the child's process group and blocked
signal after exec, both credential calls, and the prior EACCES recovery.
Unmodified GNU Make 4.3 ran a two-job recipe through x86 Dash and returned
the exact expected output. Both images passed in Node and in two Chromium
rounds with shutdown. Evidence is under
`~/.local/state/codex-private-recovery/20261126/fex-posix-spawn-make`.
The separate Ninja run advanced to its openat file action and still
returned EOPNOTSUPP in this revision.

### Ninja file actions

JIT `037de02` sends the borrowed child's openat through the existing
FEX path, guest-memory and flag conversion. Unmodified Ninja
`1.13.2.git.kitware.jobserver-pipe-1` ran two build jobs with its
normal x86 shell and cat. The launcher verified both expected output
lines and exit 0.

The Node run and two Chromium rounds in one browser page passed.
Both browser rounds confirmed machine and device shutdown. The initial
Chromium attempt reported a renderer crash while a separate Node
regression was active. The same image passed both rounds when run
alone. The crash cause was not established. GNU Make 4.3 passed again
with this build in Node and two Chromium rounds, including machine
and device shutdown. Evidence and exact images are retained under
`~/.local/state/codex-private-recovery/20261126/fex-posix-spawn-ninja`.

The opt-in profile still requires a sole parent thread. General guest
signal delivery and abnormal child termination remain separate work.

### Borrowed child signal dispositions

JIT `07220fa` gives a borrowed x86-64 child independent default and
ignored dispositions in its pre-exec syscall path. With
`CLONE_CLEAR_SIGHAND`, the child retains inherited ignores and starts
with default dispositions for caught signals. Its `rt_sigaction`
uses the x86-64 kernel layout and strips unsupported flag bits.
The exec handoff applies the child's dispositions to its separate
host sighand and restores the previous host actions if exec fails.

The x86 fixture changed two dispositions in the child, checked them
again after image replacement, and confirmed that the parent retained
both of its original values. It passed on native Linux, Node and two
Chromium rounds. Both browser rounds confirmed machine and device
closure. The unmodified Ninja and GNU Make two-job workloads also
passed again in Node on this build. The profile still defers translated signal delivery and
still excludes host-libc-reserved signals from the physical handoff.

### Standalone FWAIT signal and retry

Fixture `1cbef28` exercises the existing waiting-instruction path
with masked, clear and pending unmasked x87 invalid status. It checks
`SIGFPE/FPE_FLTINV` at the FWAIT instruction, trap 16, and the saved
x87 control word and status. After clearing the saved exception it
retries that instruction and verifies that the x87 stack value survived.
Native Linux, Node and two Chromium rounds passed with shutdown.
Both images, fixed input hashes and logs are preserved under
`~/.local/state/codex-private-recovery/20261126/fex-borrowed-sigaction-fwait`.

### Fatal synchronous fault in a borrowed child

JIT `e4fc997` stops the borrowed child at the dispatcher boundary after
an unhandled synchronous fault. It releases the translated thread,
generated code and alternate signal stack, then delivers the fault
using the child's own Linux default disposition. The caller gets
the ordinary signaled wait status.

An x86 child executed UD2 while the suspended parent had a caught
SIGILL disposition. The parent reaped the child with SIGILL, launched
another borrowed child, reaped exit 37, and checked that its own
handler was intact. The previous target build failed at the second
child check after reporting the first SIGILL. The fixed image passed
native Linux, Node and two Chromium rounds with machine and device
closure. The baseline, fixed image and logs are stored under
`~/.local/state/codex-private-recovery/20261126/fex-borrowed-fault`.
Forced termination outside this dispatcher boundary still needs its
own cleanup path.

### POSIX spawn directory and session actions

JIT `5a60679` reuses ordinary x86 syscall dispatch for a borrowed
child's chdir, fchdir, setsid and fcntl descriptor flags. The host
callback clone has its own filesystem context and descriptor table.
Both fixtures call glibc posix_spawn and perform a real image
replacement.

The first fixture executes a relative name after a chdir action,
uses fchdir to set the replacement image's working directory, and
checks ENOENT for a missing directory. The second starts a new
session and uses same-descriptor dup2 to carry a CLOEXEC pipe through
exec. The new image verifies the pipe bytes. The parent retains its
directory, session and original descriptor flags.

Both probes passed native Linux and returned EOPNOTSUPP on the previous
Wasm build. The fixed build passed Node. Each image also passed two
Chromium rounds with machine and device closure. Exact images and
input hashes are kept under
`~/.local/state/codex-private-recovery/20261126/fex-posix-spawn-actions`.

### POSIX spawn descriptor range actions

JIT `2328799` forwards the borrowed child's x86 `close_range` to
the host kernel using the child descriptor table. The glibc
`posix_spawn_file_actions_addclosefrom_np` fixture confirmed that
descriptors 100 and 110 were closed in the replacement process,
descriptor 90 remained readable, and all three parent descriptors
remained usable. The prior Wasm build returned EOPNOTSUPP.

The fixture passed native Linux, Node and two Chromium rounds with
machine and device shutdown. The image and logs are stored under
`~/.local/state/codex-private-recovery/20261126/fex-posix-spawn-closefrom`.

### Direct compare sign branches

JIT `be7b6c8` lowers x86 CMP followed by JS or JNS to a subtraction
sign test. The default tracked code-byte check leaves the branch on
the guard's successful edge. It can test the existing subtraction
result's sign bit while the producer retains the x86 flags needed
by the guard's exit and later instructions.

The target trace observed ten 32-bit and ten 64-bit guarded rewrites
with actual SubWithFlags producers. The fixture checked arithmetic
wraparound and verified that PUSHFQ still observed the original
carry, sign and overflow flags. The existing compare/zero/carry
fixture passed as a control. Both production images passed Node
and two Chromium rounds with machine and device shutdown. Images,
hashes and diagnostics are kept under
`~/.local/state/codex-private-recovery/20261126/fex-cmp-sign-branch`.

### POSIX spawn scheduling attributes

JIT `af2a58a` routes the borrowed child's sched_setscheduler and
sched_setparam through the existing guest-copy adapters. A real glibc
posix_spawn changed an inherited SCHED_BATCH policy to SCHED_OTHER
when requested and retained SCHED_BATCH for a parameter-only action.
The parent retained its policy. An invalid priority returned EINVAL
through posix_spawn. The old target rejected the first operation with
EOPNOTSUPP.

Native Linux, Node and two Chromium rounds passed. Both browser rounds
confirmed machine and device shutdown. The exact image and logs are
stored under
`~/.local/state/codex-private-recovery/20261126/fex-posix-spawn-scheduler`.

### Direct signed ordering through a code-byte guard

JIT `0332277` gives guarded x86 CMP followed by JL, JGE, JG or JLE
direct Wasm signed comparisons over the original subtraction operands.
The guard and later flag consumers still see the ordinary flag producer.
The fixture covers both widths, equality, and operands where the wrapped
subtraction sign alone would give the wrong ordering.

The target diagnostic observed all four conditions at both widths.
The exact uninstrumented image passed Node and two Chromium rounds
with machine and device shutdown. A native x86 reference matched the
fixture output. The image and logs are stored under
`~/.local/state/codex-private-recovery/20261126/fex-cmp-signed-order`.

### Permission checks for named x86 ELF execution

JIT `9909d28` and FEX `6c7d57182` pin the named x86 ELF used by the
Wasm interpreter fallback. The Linux execute-access check and the
interpreter handoff use the same inode. A borrowed child transfers its
inherited descriptor to the deferred exec and closes it if that exec
returns with an error.

The old image failed the borrowed child's `EACCES` check for a
mode-0644 ELF. The corrected image checks `EACCES` in ordinary and borrowed execution,
`ELOOP` for a symlink with `AT_SYMLINK_NOFOLLOW`, and successful
borrowed replacement with the expected arguments and environment.
Native Linux, Node 24.18.0, and two Chromium 151.0.7922.34 rounds
matched the expected output and exit status 7. Each browser round
confirmed machine and device shutdown. The exact image also passed
the high-descriptor `O_PATH` control in Node. The low-descriptor
control reports descriptor 4 reused for `/proc` on both images, so
that control cannot establish that descriptor 4 stays vacant after
replacement.

The exact images, input hashes, and logs are stored under
`~/.local/state/codex-private-recovery/20261126/fex-named-exec-permissions`.

### Descriptor execution from a borrowed child

JIT `eb339d4` admits glibc `fexecve` on an `O_PATH` descriptor from
the opt-in borrowed x86-64 child. It uses the existing pinned ELF
permission check and deferred exec handoff. The x86 test checks
`EACCES` for a mode-0644 target, successful image replacement with
the intended argv and environment, and the parent's unchanged
`FD_CLOEXEC` descriptor on both paths.

The old Node image failed the descriptor access check. The new
image matched the native reference in Node and two Chromium
151.0.7922.34 rounds with machine and device closure. The existing
named execution path passed again in Node. The descriptor path
covers regular x86 ELFs with empty pathname and `AT_EMPTY_PATH`.
Images, logs and build input digests are retained under
`~/.local/state/codex-private-recovery/20261126/fex-borrowed-fexecve`.

### Unmodified rsync and guarded subtraction

The original Ubuntu x86-64 rsync 3.2.7 failed with SIGSEGV before
copying any files. The version command also failed while OpenSSL
initialized its algorithm list. A private trace resolved the
faulting read of address `0x18` to libcrypto at offset `0x221887`.
Rebuilding with the pre-`0332277` branch pass completed the copy.
Disabling only the guarded signed-order rewrite for `SubWithFlags`
also completed it.

JIT `37f9145` reads the saved flags after a flag-setting subtraction
with a result and retains direct signed comparisons for `SubNZCV`.
The ordinary rsync local copy matched native itemized output for a
nested file, a symbolic link and a hard link, and exited 0 in Node
and two Chromium 151.0.7922.34 rounds. Both rounds confirmed machine
and device shutdown. The signed CMP fixture passed in Node again.
This was a local initramfs copy and did not check xattr preservation.
The exact images and logs are retained under
`~/.local/state/codex-private-recovery/20261126/fex-original-rsync`.

### FFmpeg audio resampling and rsync on writable ext4

The fixed image used JIT `37f9145` and FEX `6c7d57182`. The
unmodified Ubuntu FFmpeg 6.1.1 generated a 997 Hz tone at 48 kHz
and resampled it to 16 kHz signed 16-bit PCM. Its SHA-256 output
and exit 0 matched native Linux in Node and two Chromium
151.0.7922.34 rounds. Both browser rounds confirmed machine and
device shutdown. The first staging attempt omitted the OpenCL
loader from the search path. The verified dependency tree passed
the same command in an isolated native root.

The unmodified Ubuntu rsync 3.2.7 preserved a file's data and
`user.test` extended attribute, a symbolic link, and a hard link
on a writable ext4 disk. The x86 launcher created the source
inside the running system, checked the destination and called
`syncfs`. Node and two Chromium rounds passed with the expected
output and exit 7. Both browser rounds confirmed machine and all
three device closures. An offline read of the Node disk confirmed
the exact attribute bytes after shutdown. The initramfs root
filesystem returned `EOPNOTSUPP` when asked to create the attribute.

Exact images, checksums, reproduction inputs and logs are retained
under `~/.local/state/codex-private-recovery/20261126/` in
`fex-original-ffmpeg` and `fex-rsync-ext4-xattr`.

### Read-only descriptor execution from a borrowed child

JIT `8d1f437` accepts an ordinary `O_RDONLY` descriptor for an
empty-path `fexecve` from a borrowed x86-64 child. The interpreter
reopens the pinned inode with an independent file offset before
checking the ELF and preparing the deferred replacement.

The old Node image failed the access-denied check on a mode-0644
file opened read-only. The new image matched native Linux for
`EACCES` and successful replacement. Both branches preserved the
parent's close-on-exec bit and nonzero file offset. Node verified
all three modes (named, `O_PATH`, and `O_RDONLY`). Two Chromium
151.0.7922.34 rounds verified `O_RDONLY` and confirmed the machine
and both devices closed. The images and build inputs are recorded
under `~/.local/state/codex-private-recovery/20261126/fex-borrowed-readonly-exec`.

### Original curl over loopback HTTP and TLS 1.3

The unmodified Ubuntu x86-64 curl 8.5.0 read a chunked HTTP
response over TCP loopback. The same client also completed a
TLS 1.3 request, validating the fixture certificate for 127.0.0.1
and returning the exact dechunked body. The matching native and
Wasm runs used FEX `6c7d57182` and JIT `8d1f437` for the Wasm side.
Node and two Chromium 151.0.7922.34 rounds per protocol passed,
with machine and device closure in each browser round.

The short TLS fixture deadlines led to a handshake failure in
Node and a curl timeout in Chromium. The passing profiles used
30 seconds for the Node client and 120 seconds for the Chromium
client. JIT `7e4b6d7` lets the private browser harness configure
its per-round execution limit independently of boot and shutdown.
The TLS browser profile used `--runtime-timeout-seconds 150`.
These are loopback and explicit trust-root checks. The exact
images and logs are under
`~/.local/state/codex-private-recovery/20261126/fex-curl-loopback`.

### Descriptor duplication before borrowed child exec

JIT `998539f` lets the opt-in x86-64 borrowed child call `dup`,
`dup3`, and the `F_DUPFD` and `F_DUPFD_CLOEXEC` commands.
These operations use the child's separate Linux descriptor table.
The fixture checked the returned descriptors, close-on-exec flags,
and `EINVAL` when `dup3` targets the source itself. It closed the
child's original descriptor and used the duplicate to replace its
image. The parent kept its original descriptor and offset, and
the child's destination descriptor remained absent in the parent.

The old Node image failed during descriptor setup. Native Linux,
Node and two Chromium 151.0.7922.34 rounds verified the corrected
flow. Both browser rounds confirmed machine and device closure.
The earlier read-only descriptor path passed again in Node.
The exact images and logs are under
`~/.local/state/codex-private-recovery/20261126/fex-borrowed-duplicate-fds`.

### Native x86 libffi callback execution

With FEX `6c7d57182` and JIT `998539f`, a dynamically linked
x86-64 program used the original Ubuntu libffi 3.4.6 to prepare,
invoke through glibc `qsort`, and free 36 closures. Each closure
received its own context, and the program verified ascending and
descending orders. Native Linux, Node and two Chromium 151 rounds
matched the expected output and exit 0. Both browser rounds
confirmed machine and device closure.

The first CPython 3.12 `ctypes` replays exceeded the Node watchdog
before the first sort. An isolated probe reached and loaded the
`_ctypes` extension. The initial rootfs copy had excluded the
installed standard-library bytecode. With those original files
retained, the measured `encodings` import fell from about 52 to 11
seconds in the sampled Node runs.

Unmodified Ubuntu CPython 3.12.3 then ran 36 `ctypes.CFUNCTYPE`
closures through glibc `qsort`. The isolated native reference, Node,
and two Chromium 151.0.7922.34 rounds matched the expected output
and exit 0. Both browser rounds confirmed machine and device closure.
The images and input digests are under
`~/.local/state/codex-private-recovery/20261126/fex-libffi-qsort`.

### Original CPython subprocess

Ubuntu x86-64 CPython 3.12.3 ran its original subprocess module to
launch Dash with a working directory, an environment, captured stdin
and stdout, and a separately inherited pipe descriptor. It checked
the parent's original descriptor flags, ENOENT for a failed exec,
and a subsequent successful launch with exit status 37. The native
trace captured vfork, close_range, and execve.

The first Node and Chromium runs reached their respective 210- and
200-second deadlines. The diagnostic Node run was still importing
the standard library when its deadline expired. The identical workload
passed with a 420-second Node watchdog and a 480-second Chromium
per-round limit. Both Chromium 151.0.7922.34 rounds confirmed machine
and device closure, followed by page and browser closure. The image,
traces and logs are under
`~/.local/state/codex-private-recovery/20261126/fex-original-python-subprocess`.

## Mapping inheritance across x86 fork

JIT `4faa533` honors `MADV_DONTFORK` and `MADV_DOFORK` in private
forks. The child omits excluded anonymous, private-file and shared-file
mappings, and drops translated code for the omitted ranges. The parent
keeps its original mappings. Canceling the exclusion restores inheritance
and preserves an independent `MADV_WIPEONFORK` setting.

The x86-64 fixture checked partial ranges, protection changes, file
reload, fixed remap and growth. It also verified that a child could map
an excluded address again, and that executing previously translated
code at an excluded address faults with SIGSEGV while the parent can
still execute it. The baseline rejected the advice with errno 95.
Native Linux, Node and two Chromium 151.0.7922.34 rounds passed the
fixture. Both browser rounds verified shutdown of the machine and its
devices. The existing wipe-on-fork fixture passed again in Node.
Images, logs and checksums are under
`~/.local/state/codex-private-recovery/20261126/fex-madv-dontfork`.

## Extended precision adjacent values

JIT `1b7b1d0` adds the x86-64 libm symbols `nextupl` and `nextdownl`
at `GLIBC_2.24`. The guest steps the 80-bit encoding and preserves
the signed zero, subnormal, normal, and infinity boundaries without a
conversion to binary64. It uses x87 operations for NaN and operand
exception behavior. The dynamic test matched native glibc for 136
results, including raw encodings, NaN payloads, exception flags, and
unchanged errno in two rounding modes.

The final image passed Node and both Chromium 151.0.7922.34 rounds.
Both browser rounds verified the machine and devices closed, followed
by page and browser closure. Evidence is under
`~/.local/state/codex-private-recovery/20261126/fex-libm-nextlong`.

## Masked x87 comparison of unsupported encodings

JIT `51e0826` classifies extended values with a nonzero exponent
and a clear explicit integer bit before comparing them in SoftFloat.
With invalid masked, FUCOMPP sets IE and the unordered condition
codes. The old Node image ordered some unnormal operands as numbers
and left IE clear. The fixed image matched native x86 for both operand
orders, with normal, subnormal and pseudo-NaN controls. Node and two
Chromium rounds passed with full shutdown. The adjacent-value libm
fixture also passed again in Node. The fix covers masked invalid.
Evidence is under
`~/.local/state/codex-private-recovery/20261126/fex-x87-unsupported-compare`.

## Extended precision power-of-two scaling

JIT `42ef17b` adds `ldexpl`, `scalbnl` and `scalblnl` at
`GLIBC_2.2.5`. A trial using the existing FSCALE fallback returned
zero without underflow flags for an extreme negative scale and
lost directed rounding for an extreme positive scale. That
fallback computes a separate scale factor before multiplication.

The libm implementation shifts the binary80 exponent directly for
exact normal results. A single guest x87 multiplication handles
rounding and exception status at the range boundaries. The dynamic
consumer matched glibc's 144 result encodings, errno values and
floating-point exception flags across all four rounding modes.
Node and two Chromium 151.0.7922.34 rounds passed. Both browser runs
verified machine and device shutdown. The exact image, native
reference and logs are under
`~/.local/state/codex-private-recovery/20261126/fex-libm-scalelong`.

## Finite FSCALE instruction

JIT `1ccd136` handles finite x87 operands with exceptions masked by
truncating the scale operand directly and applying it to the value's
binary exponent. Normal results remain exact. At the range boundaries
one SoftFloat multiplication applies the guest rounding mode and
records exceptions. Operand denormal status remains sticky.

The static x86-64 fixture executed FSCALE directly and checked 52
encodings and exception states, including fractional scales, signed
zero, subnormal operands, and scales that would separately overflow
or underflow. The old image disagreed with native x86. The fixed
image matched native in Node and two Chromium 151.0.7922.34 rounds
with machine and device shutdown. This verifies the fully masked
finite path. Images and logs are under
`~/.local/state/codex-private-recovery/20261126/fex-x87-scale-finite`.

### FSCALE special operands

JIT `361825d` handles special operands when x87 exceptions are masked.
An infinite scale produces the corresponding signed limit, invalid
combinations return x87 indefinite, and NaNs preserve the native
propagation and invalid-exception behavior. The static x86-64 probe
matched native for 81 ordered pairs covering infinities, NaNs,
unsupported encodings, signed zero, and subnormal operands.
Node and both Chromium rounds passed with machine and device
shutdown. The earlier finite and rounding-mode fixture passed again
in Node. Unmasked exceptions remain outside this target result.
Evidence is under
`~/.local/state/codex-private-recovery/20261126/fex-x87-scale-special`.

## Mapped file growth after plain fallocate

JIT `668f646` publishes mapping growth after a successful mode-zero
`fallocate`. It uses the existing file resize transaction and preserves
all existing bytes in the allocated range. The old x86-64 ext4 probe
received SIGBUS when it accessed the enlarged file through an existing
mapping. The corrected build exposed the new pages, preserved shared
dirty data and private copy-on-write data, and wrote back through
`msync` with the original descriptor.

The native reference, Node and two Chromium rounds passed. Both
browser rounds confirmed closure of the machine and all three devices,
including the writable ext4 disk. The fixed target's memfd control
returned host `EOPNOTSUPP` for mode-zero allocation. The images and
logs are under
`~/.local/state/codex-private-recovery/20261126/fex-fallocate-mapped-growth`.

## Aligned vector streaming stores and network timestamp queries

JIT `9dfe969` checks the effective address of a non-temporal vector store
before any write. The 128-bit form requires 16-byte alignment and the
256-bit pair requires 32-byte alignment. A failed check produces #GP(0)
at the store instruction. A static x86-64 ELF verified the signal frame,
absence of a partial write, continuation after the handler and successful
aligned stores. The preceding target failed the SSE fault assertion.

JIT `34993b6` sends `ETHTOOL_GET_TS_INFO` through the existing
`SIOCETHTOOL` translation for both x86 user ABIs. Freestanding i386 and
x86-64 ELFs verified the loopback reply, exact payload bounds and EFAULT
for an invalid nested pointer. Both preceding target runs rejected the
query. The host Linux kernel supplies the timestamp capability fields.

All three ELFs matched their native output and exit status in Node. Each
candidate image also completed two Chromium 153.0.8010.36 boots with exact
output and exit status, followed by machine, device and browser shutdown.
The images, input hashes and logs are under
`~/.local/state/codex-private-recovery/20261126/fex-movnt-ethtool`.

## Extended precision exponent extraction

JIT `ad6e9b5` adds `ilogbl` and `logbl` at `GLIBC_2.2.5`. Both use x87
instructions to handle the extended encodings and preserve the expected
exception order. The dynamically linked consumer compared finite and
exceptional values in 120 cases. A separate x86 binary verified seven
unmasked x87 and SSE traps, including the `si_code`, errno and status
word at delivery. Both passed the exact output and exit checks in Node
and two Chromium 151.0.7922.34 rounds each. The browser awaited machine
and device shutdown and closed each page and browser. Evidence is under
`~/.local/state/codex-private-recovery/20261126/libm-ext80-exponent`.

## virtio-net channel and ring queries

JIT `2e91184` forwards fixed-size `ETHTOOL_GCHANNELS` and
`ETHTOOL_GRINGPARAM` through the existing nested `SIOCETHTOOL`
adapter for i386 and x86-64. The kernel supplies the channel counts
and queue sizes. Both static ELF probes queried a real virtio-net
interface, checked bounds, preserved the bytes around the output
structures and verified `EFAULT` and `ENODEV`. The baseline rejected
the first query in both ABIs.

Each ABI passed in Node and two Chromium 153.0.8010.36 rounds.
Each run verified the program's exact output and exit status and
closed the machine and all three devices. The browser also closed
the page and process. See `2026-11-27/ethtool-channels-ring`.

JIT `de15cd4` also supports `ETHTOOL_GCOALESCE` through the same
adapter. A virtio-net interface returned its receive and transmit
coalescing settings. Both x86 ABIs checked the exact 92-byte output,
canaries and the invalid nested pointer error. The baseline rejected
the getter. Node and two Chromium 153.0.8010.36 rounds per ABI passed,
including machine and all three device closures. See
`2026-11-27/ethtool-coalesce`.

JIT `2dee054` implements the two-stage `ETHTOOL_GLINKSETTINGS` query
in both x86 ABIs. It stages the 48-byte request base, copies only that
base for a negative count and copies three masks for an accepted
positive count. The probes checked both replies and adjacent bytes.
They also placed the command in the final four readable bytes of a
page and verified EFAULT for the inaccessible base tail. Both ABIs
passed on virtio-net in Node and two Chromium 153.0.8010.36 rounds,
including machine and device shutdown. See
`2026-11-27/ethtool-link-settings`.

## Extended precision minimum and maximum

JIT `ccb678d` exports x86-64 `fminl` and `fmaxl` at
`GLIBC_2.2.5`. The guest thunk operates on binary80 values and
preserves signed-zero tie selection. It classifies a quiet NaN before
comparing with a number. The first target build used the generic x87
compare for that case and set invalid on unordered input. The thunk
uses x87 arithmetic for signaling NaN propagation and retains the
numeric comparison path.

The old dynamic library failed symbol resolution. The updated build
matched native glibc on all 24 cases, including adjacent binary80
values, signed zeros, both operand orders, quiet and signaling NaNs,
infinities, exception flags and errno. Node and two Chromium
153.0.8010.36 rounds verified exact output and exit status. Both
browser rounds closed the machine, both devices, the page and the
browser. At this revision the generic FUCOMI quiet-NaN issue still
affected callers outside the thunk.
See `2026-11-27/libm-binary80-minmax` for the source, exact images
and logs.

## Quiet full-precision x87 comparisons

FEX `c813aa501` carries the quiet mode from x87 decode through stack
optimization into the compare IR. JIT `ddd1db5` passes that mode to
the runtime helper. For a quiet NaN with neither signaling NaN nor
unsupported operand, the comparison reports unordered and preserves
the existing sticky invalid bit. The compare's side-effect marker
keeps it live when subsequent instructions overwrite its condition
flags. [Intel x86 instruction reference](https://cdrdv2-public.intel.com/774492/325383-sdm-vol-2abcd.pdf)

A static x86-64 ELF exercised FUCOM, FUCOMP, FUCOMPP, FUCOMI and
FUCOMIP, with signaling FCOM variants as controls. It also checked
masked signaling NaN and unsupported encodings, prior sticky invalid,
numeric order, stack pops and quiet NaN with invalid unmasked. The
baseline failed six cases. The patched target matched all 22 native
output lines and exit status in Node and two Chromium 153.0.8010.36
rounds. Both browser runs closed the machine, devices, page and
browser. The earlier binary80 minimum and maximum consumer also
passed a Node replay with the rebuilt FEX. Deferred traps for unmasked
signaling operands remain outside this full-precision verification.
The exact source pair, fixtures and results are in
`2026-11-27/fucom-quiet-compare`.

## Binary80 rounding and raising guest floating-point exceptions

FEX `ab19c2847` retains full-precision rounding instructions for their
status effects. JIT `22e6512` requests exact exception reporting from
SoftFloat for FRNDINT. On the previous target rounding 1.25 returned
without the precision flag. The fixed static x86-64 probe observes
the flag even after discarding the rounded value and confirms that an
exact integer does not set it.

JIT `8798020` exports `feraiseexcept` at `GLIBC_2.2.5`. The
dynamic probe checks individual and combined masks, separates x87
and MXCSR flags, verifies the rounding mode and errno, and checks
the signal codes for unmasked SSE invalid and x87 overflow.

JIT `55b7bc2` exports `rintl` and `roundl` at the same version.
The dynamic consumer matches native glibc for the four rounding
modes, ties, signed zeros, an integer above 2^53, NaNs, and sticky
exceptions. Each of the three probes passed in Node and two
Chromium 153.0.8010.36 rounds, with machine and device shutdown.
See `2026-11-27/libm-binary80-round`.

JIT `1a2f9d8` provides `lrintl` and `llrintl` at `GLIBC_2.2.5`
using the existing full-precision x87 integer store. The dynamic
x86-64 consumer matched 72 native glibc output lines across four
rounding modes. Its inputs include values one binary80 unit from one,
signed integer limits, NaNs, unsupported encodings and subnormals.
The checks include x87 status and control, MXCSR and errno. Node and
two Chromium rounds passed exact output, exit and shutdown checks.
See `2026-11-27/libm-binary80-to-int`.

## Feature, terminal and block-device queries

JIT `9391765` forwards `ETHTOOL_GFEATURES` for both x86 ABIs.
On virtio-net, the probe requested zero, one and more than the
supported number of blocks. It also checked a cross-page payload
whose second half was protected. The header and writable payload
prefix were copied before the ioctl returned EFAULT.
See `2026-11-27/ethtool-gfeatures`.

JIT `8e70f15` and FEX through `98baca266` provide
`TIOCGDEV`, `TIOCGSOFTCAR` and `TIOCSSOFTCAR`. The FEX
route also uses the existing Wasm PTY number and lock path for i386.
The target checked the same device number on the PTY master and peer,
lock state before and after unlocking, CLOCAL set, clear and restore,
four-byte copy widths and kernel EBADF/EFAULT precedence.
The x86-64 terminal case labels were misplaced in the intermediate
FEX commit `52b78382f` and corrected in `98baca266`, the verified
revision. See `2026-11-27/terminal-device-softcar`.

JIT `6772725` and FEX `98baca266` forward `BLKRAGET`,
`BLKFRAGET` and `BLKDISCARDZEROES`. On the real virtio block
device, the x86-64 and i386 probes checked native-width read-ahead
values, zero discard-zeroes, null-pointer errors, ENOTTY on a
regular file and untouched canaries. See `2026-11-27/block-read-ahead`.

Each of the three ioctl probes passed exact stdout and exit in
Node and two Chromium 153.0.8010.36 rounds per ABI. All target runs
closed the machine and attached devices.

## zlib inflateUndermine

JIT `2b4a6ba` routes versioned `inflateUndermine` calls through
the active inflate session to zlib 1.3.1. The dynamic x86-64
consumer resolved `ZLIB_1.2.3.3`, matched native errors for null
and uninitialized streams, and received the default host build's
Z_DATA_ERROR for a valid stream. It checked errno and visible stream
state, then inflated the original bytes and ended the stream successfully.
Node and two Chromium rounds passed exact output, exit and shutdown.
See `2026-11-27/libz-inflate-undermine`.

## Managed file source copies and mapped output reproduction

JIT `db195f3` retains the original managed source descriptor for
`copy_file_range`. Regular-file transfers flush the broker's leased
source bytes before the host call, including pages other participants
hold. This reuses the existing broker file flush and keeps the
kernel's explicit-offset and file-position handling.

The x86-64 SQLite writer dirtied a mapped source byte before each
copy without reading it back through the descriptor or calling msync.
The baseline reached the explicit copy but failed its data and offset
assertions. The fixed run checked new bytes, explicit offsets and
implicit descriptor positions. It also repeated a regular-destination
`sendfile` with a newly dirtied source byte. The observer found all three
writer locks after both copy stages and the SQLite reader kept its snapshot.
Node and two Chromium 153.0.8010.36 rounds passed with machine and device
shutdown. See `2026-11-27/fex-x86-wal-copy-range`.

The separate managed-output reproducer transferred one byte into a
live mapping. The native file already contained 77, while the writer
and broker mapping still read zero and the native observer found the
write lock released. The tested source changes cover regular destinations
outside the managed inode. Managed output needs both lock preservation
and publication of the written bytes into the live broker pages.
See `2026-11-27/fex-x86-wal-managed-output`.

## Feature strings, legacy terminal controls and binary80 rounding

JIT `c76c99c` returns the kernel's supported mask and compact
counts for `ETHTOOL_GSSET_INFO` and the fixed feature string table for
`ETHTOOL_GSTRINGS`. The virtio-net probes checked a mixed supported
and unknown mask, valid counts and names, preserved canaries, and a
guard-page EFAULT after the writable response prefix. GSTRINGS
support here covers the feature table.
See `2026-11-27/ethtool-feature-strings`.

JIT `387df59` and FEX `37b397782` support the 18-byte legacy
`TCGETA`, `TCSETA`, `TCSETAW` and `TCSETAF` controls. The PTY
probes verified state changes, input flushing, the writable prefix
before a guard-page fault, and EBADF/EFAULT ordering.
Both ioctl probes passed in Node and two Chromium rounds per x86 ABI
with exact output, exit status and shutdown.
See `2026-11-27/termio-legacy-ioctl`.

JIT `83f3ef6` adds `truncl`, `floorl` and `ceill` at
`GLIBC_2.2.5`. The dynamic x86-64 consumer exercised all four
rounding modes, including subnormals, signed zero, NaNs and range
edges, and checked sticky x87 flags, control word, MXCSR and errno.
It matched native output in Node and two Chromium rounds with
machine and device shutdown. See `2026-11-27/libm-binary80-integral`.

## Managed file output through sendfile

JIT `df66cfa` borrows the managed destination descriptor from the
trusted file-mapping scope and wraps the host sendfile in a broker
transaction. The broker flushes leased pages before the host call
and reads the pinned file back into the live arena afterward. The
ordinary mapping refresh stays in the existing write path. Bus-error
aliases still require a readable mapping-owned descriptor.

The SQLite WAL consumer requested eight bytes with one byte left at
the source EOF. It checked the short count, both offsets, the file
byte and live mapped byte, neighboring dirty data, and the original
writer locks. The reader kept its old snapshot and then advanced to
the committed value. Node and two Chromium rounds completed these
stages and closed the machine and devices. See
`2026-11-27/fex-x86-wal-managed-output`.

## Binary80 integer rounding

JIT `192a8a0` provides `lroundl` and `llroundl` at
`GLIBC_2.2.5`. The x86-64 consumer matched 100 native output rows
across four rounding modes, including binary80 ties, NaNs, integer
limits, errno, and the source of invalid in the x87 status word or
MXCSR. Node and two Chromium rounds matched the exact expected output
and exit status and confirmed shutdown. See
`2026-11-27/libm-binary80-lround`.

## Block device size for x86 and i386

FEX `f022209ce` routes the two x86 request encodings for
`BLKBSZGET`. JIT `6adbb76` returns the configured block size for
x86-64 and the logical sector size for i386, matching Linux native
and compat handling. A 4 KiB ext4 filesystem on a 512-byte-sector
virtio disk exposed the difference. The preceding i386 build
returned 4096 where Linux compat requires 512.

Both x86 ABIs passed the corrected consumer in Node and two Chromium
rounds each. It verified the four-byte output, adjacent canaries,
EBADF, EFAULT, ENOTTY, unmount, and target shutdown. See
`2026-11-27/block-device-size-compat`.

## Binary80 positive difference

The first `fdiml` candidate reached an x87 subtraction bug. The
old target set invalid for an unsupported unnormal operand and
returned a numeric result. JIT `5521192` returns negative
indefinite with invalid set for masked FSUB, using the existing
FADD classification. The direct instruction consumer checked the
unsupported encoding on either side, quiet NaN, ordinary inputs
and a pseudo-denormal.

JIT `d38ad68` provides `fdiml` at `GLIBC_2.2.5`. The dynamic
x86-64 consumer checked exact binary80 outputs, x87 flags, MXCSR,
control word and errno across four rounding modes. Both consumers
passed in Node and twice in Chromium, with machine and device
shutdown. See `2026-11-27/libm-binary80-fdim`.

## Managed file output through copy_file_range

JIT `edbe8cb` uses the broker write transaction for same-filesystem
regular-file copies to a managed destination. It keeps the original
destination descriptor open and refreshes broker-owned pages through
the transaction, including copies with explicit destination offsets.
Ordinary and private aliases use their mapping-owned readback path.

The SQLite WAL writer checked implicit and explicit output offsets,
a one-byte short copy, the preserved neighboring mapped byte and
all three record locks. A separate observer read the same value from
the file and the arena in both cases. The reader retained its snapshot
and advanced after commit. The first Chromium check saw interleaved
console output from the controller and writer. Publishing the exact
stage before releasing the writer preserved the stage gate. Node and
two Chromium rounds then completed all stages and closed the machine
and devices. See `2026-11-27/fex-x86-wal-managed-copy-range`.

## Unix descriptor transfer control and binary80 NaN construction

JIT `20c2c10` forwards the standard Linux `SO_PASSRIGHTS` option.
The x86-64 consumer disabled descriptor passing on an AF_UNIX
receiver, observed EPERM and an empty receive queue, then reenabled
it and read from the transferred pipe descriptor. It checked the
close-on-exec flag and the non-Unix rejection. The same workload
first passed directly on Linux/Wasm. The prior x86 build rejected
the initial getter. See `2026-11-27/unix-passrights`.

JIT `a59d089` exports `nanl` at `GLIBC_2.2.5`. A dynamic x86-64
consumer resolved the symbol and matched native binary80 NaN bits
in 15 cases, including payload boundaries, malformed tags, overflow
errno and preserved floating-point control state. See
`2026-11-27/libm-binary80-nan`.

Both x86 consumers passed in Node and two Chromium rounds, including
exact output, exit status and machine and device shutdown.

## Managed pipe output through splice

JIT `8f4b5ec` borrows the trusted managed destination descriptor
and runs the host pipe-to-file splice inside the broker write
transaction. The VMA lock is released before that syscall. The
broker refreshes its leased pages, and the existing refresh path
handles ordinary aliases and executable invalidations.

The SQLite WAL consumer used an empty pipe to check `EAGAIN`
and unchanged offsets, then transferred one byte in an eight-byte
request. Explicit and implicit destination positions both passed.
The native descriptor and active mapping agreed on the new byte,
the nearby mapped byte and the writer's record locks survived,
and the reader retained and advanced its snapshot. Node and two
Chromium rounds completed the stages and shutdown. See
`2026-11-27/fex-x86-wal-managed-splice`.

The broker serializes operations on the managed file for the
duration of the splice, including time spent waiting on the pipe.
If a readable pipe descriptor cannot be pinned for managed output,
the syscall route returns that pin error before transferring data.

## x87 multiply and divide, peer addresses, and binary80 payloads

JIT `1e845d3` extends the masked-invalid handling of unsupported
binary80 operands to FMUL and FDIV. The direct x86 consumers checked
negative indefinite and sticky invalid for unsupported encodings in
either operand, plus quiet NaN, finite and pseudo-denormal controls.
See `2026-11-27/x87-muldiv-unsupported`.

JIT `43ecfbd` forwards `SO_PEERNAME` to Linux. A real abstract
AF_UNIX peer exercised exact and short address prefixes, zero
length, oversized and unconnected errors, and the writable prefix
before a cross-page EFAULT. See `2026-11-27/unix-peername`.

JIT `468e2bb` exports `getpayloadl`, `setpayloadl` and
`setpayloadsigl` at `GLIBC_2.25`. The dynamic x86-64 consumer
matched 22 native results, including the maximum payload, invalid
inputs, quiet and signaling encodings, errno and FP state. See
`2026-11-27/libm-binary80-payload`.

All four consumers matched native output in Node and two Chromium
rounds each. Machine and device shutdown completed in each run.

## UDP receive queue drops and binary80 canonicalization

JIT `9643d08` forwards the Linux `SO_RXQ_OVFL` socket option.
The x86-64 consumer overflowed a bounded UDP queue on loopback,
made room for a marker datagram, and received a positive kernel
drop count as a 32-bit control message. It also checked the enabled
and disabled states. The old target rejected the option before
the datagrams were sent. See `2026-11-27/udp-queue-overflow`.

JIT `09a5489` adds `canonicalizel` and `__iscanonicall` at
`GLIBC_2.25`. The dynamic x86-64 consumer matched native canonical
and pseudo encodings, destination preservation, in-place operations,
and signaling NaN quieting with masked x87 invalid. See
`2026-11-27/libm-binary80-canonical`.

Both consumers verified exact output and target shutdown in Node
and two Chromium rounds each.

## UDP receive priority and binary80 signaling equality

JIT `f291077` forwards `SO_RCVPRIORITY`. A static x86-64 consumer
set a sender priority on loopback and read the resulting 32-bit
`SO_PRIORITY` control message. It verified that disabling the
receiver option suppresses the control message.
See `2026-11-27/udp-receive-priority`.

JIT `2202bba` provides `__iseqsigl` at `GLIBC_2.25`. The dynamic
x86-64 consumer matched 28 native results for both operand orders,
including signed zeros, denormals, NaNs and unsupported binary80
encodings. It checked x87 status, MXCSR and errno, and cleared x87
sticky flags between cases. The previous library failed symbol
resolution. See `2026-11-27/libm-binary80-iseqsig`.

Both consumers matched expected output and exit status in Node
and in two Chromium 153 rounds each. The machine and devices
closed in each run.

## Unix stream receive queue size

JIT `002238e` forwards `SO_INQ` for x86 Linux. The x86-64 consumer
queued five bytes, read the first two with `recvmsg`, and verified
that `SCM_INQ` reported three bytes. It also verified the disabled
state, the exact integer size and the option's boolean argument.
The fixture reached the same behavior directly on the Wasm kernel.
The preceding FEX image rejected the option with `EOPNOTSUPP`.

Node passed and closed the machine and devices. The first Chromium
attempt reported a worker failure after `/init` without a specific
cause. A retry of the same image passed two rounds with exact output,
exit status and machine and device shutdown. Both logs and the image
are retained under `2026-11-27/unix-stream-inq`.

## Complex binary80 functions and socket policies

JIT `1973215` provides `creall`, `cimagl`, `conjl` and `cprojl`
at `GLIBC_2.2.5`. The previous library failed to resolve `cprojl`.
The dynamic x86-64 consumer matched 18 native results for component
bits, signed zeros, infinities, NaNs, denormals, x87 status and MXCSR.
See `2026-11-27/libm-binary80-complex`.

JIT `99c01ad` forwards `SO_BUF_LOCK` and `SO_TXREHASH`. The static
x86-64 consumer read changes to send and receive buffer locks, set
and reset the TCP rehash policy, and verified the fixed Linux kernel's
errors for invalid settings and non-TCP sockets. The same checks
passed directly on the Wasm kernel. See `2026-11-27/tcp-socket-policy`.

Both x86-64 consumers matched expected output and exit status in Node
and two Chromium 153 rounds. Each run closed the machine and devices.

## Masked denormal operands in x87 arithmetic

JIT `15b55a8` records the masked denormal-operand flag for x87 add,
subtract and divide, alongside the existing multiply path. Quiet NaNs
suppress this flag, and a denormal numerator divided by zero reports
the divide-by-zero flag. Pseudo-denormal operands follow native x86
behavior. The x86-64 reproducer matched 13 native status and result
records in Node and two Chromium rounds with clean shutdown.
See `2026-11-27/x87-masked-basic-denormal`.

## GNU cp on writable ext4

The original Ubuntu x86-64 GNU `cp` ran `-a --sparse=always
--reflink=never` on a directory tree through FEX. The x86 supervisor
checked the exact four MiB of source and destination bytes, sparse
allocation, hard-link identity, symlink target, mode, mtime, and a
`user.*` xattr, then synchronized the mounted filesystem.

Node and two Chromium 153 rounds matched the native supervisor's
output and exit status and closed the machine and devices. A host
readback from the Node disk image confirmed that the copy persisted.
See `2026-11-27/original-cp-sparse-ext4`.

## ext4 file range shifts with existing mappings

JIT `a28c079` refreshes mapped bytes after `FALLOC_FL_COLLAPSE_RANGE`
and `FALLOC_FL_INSERT_RANGE`. The previous image returned stale shared
bytes after a successful collapse. The x86-64 fixture checked shifted
bytes, sparse insertion, collapse at offset zero, unaffected private
COW pages, invalidation of affected COW pages, and `SIGBUS` beyond a
new EOF. Node and two Chromium rounds matched native output and exit
status and closed all devices. See `2026-11-27/fallocate-range-shift`.

At `a28c079` the verified path uses ordinary ext4 mappings. Managed insertion uses
the broker write transaction and still rejects cases that need new
leases for an existing faulting tail. Managed collapse remains gated on
broker shrink support. Concurrent stores during the host shift and
readback remain outside the verified scope.

## C23 binary80 extrema and pseudo-denormal comparisons

JIT `e3ac79c` compares a pseudo-denormal at its equivalent exponent-one
value and retains the original encoding for exception classification.
The initial target library resolved the new symbols but differed from
native x86 in eight results involving equivalent binary80 encodings.

JIT `304046e` adds all eight C23 long-double extrema at `GLIBC_2.35`,
including numeric-preference and magnitude variants. The dynamic
x86-64 consumer matched 200 native result records for value encodings,
errno, x87 sticky exceptions, the control word, and MXCSR in Node and
two Chromium rounds. The machines and devices closed in each run.
See `2026-11-27/libm-binary80-c23-extrema`.

## Per-socket TCP timers

JIT `10811ed` forwards `TCP_RTO_MAX_MS`, `TCP_RTO_MIN_US`, and
`TCP_DELACK_MAX_US`. The x86-64 consumer verified integer round trips,
kernel tick rounding, rejection without state changes, and restoration
of the original timer values. The fixed Wasm kernel also passed the
direct probe. Node and two Chromium 153 rounds verified expected output,
exit status, and closure. See `2026-11-27/tcp-rto-options`.

## Managed ext4 range shifts across x86 processes

JIT `a8c2fcf` lets the private broker prepare a shrink when every live
page lease retains its valid span. It checks the planned size before
making the host call and refreshes the retained pages before publishing
the new size. In the x86 writer/peer fixture, both processes observed
the shifted data after a collapse and the zero page after insertion.
The writer then unmapped its last page and attempted a further collapse.
The broker refused because the peer still held that page. The file size
and contents matched the pre-call state.

The fixture uses a private launcher to attach the broker. Node and two
Chromium 153 rounds verified all five stages and machine and device
closure. Cross-process lease revocation and concurrent writes during the
shift remain outside this verified scope. The fixture and logs are in
`2026-11-27/fallocate-managed-range-shift`.

## UDP fragment-size notifications

JIT `68c7d17` forwards `IP_RECVFRAGSIZE` and `IPV6_RECVFRAGSIZE`
through the socket option bridge. With a loopback MTU of 1280, an
x86-64 program received the original 3800-byte datagram and exactly
one fragment-size control record for each address family. Disabling
the options suppressed those records. The program also checked
that an inaccessible output pointer returns EFAULT after the option
length has been written back.

The previous runtime rejected the IPv4 option with EOPNOTSUPP. The
updated runtime matched native output and exit status in Node and
two Chromium 153 rounds. Each run verified machine and device
shutdown, and Chromium closed the page and browser. The fixture,
source snapshot, and logs are in `2026-11-27/ip-recvfragsize`.

## Legacy glibc magnitude extrema

JIT `203bfab` exports the six `fmaxmag*` and `fminmag*` entries at
`GLIBC_2.25`. The previous thunk failed to resolve `fmaxmag`. The
new entries preserve the legacy signed-zero ties, NaN payload and
exception rules for float, double, and x87 long double.

A dynamic x86-64 consumer compared 456 result records against native
glibc, including the C23 counterparts as controls. The check compared
raw encodings, errno, MXCSR, and x87 sticky exceptions. Node and two
Chromium 153 rounds matched the native output and exited cleanly, with
machine and device shutdown in each run. See
`2026-11-27/libm-legacy-magnitude`.

## Original Perl pipe and process wait

Unmodified x86-64 Perl 5.38.2 ran with its original loader, libraries,
and the standard `strict` and `warnings` modules. A Perl script forked,
transferred 4096 bytes through a pipe, verified the exact payload and
EOF, and reaped the child with exit status 37. Node and two Chromium
153 rounds matched native output and verified machine and device
shutdown. Chromium also closed the page and browser. See
`2026-11-27/perl-pipe-fork`.

## UDP destination address notifications

JIT `50799ce` routes `IP_RECVORIGDSTADDR` and
`IPV6_RECVORIGDSTADDR` through the existing Linux socket option bridge.
The previous runtime refused the IPv4 setter with EOPNOTSUPP.
The x86-64 test bound wildcard sockets and verified the exact local
destination address, port, control record layout, and datagram bytes
over IPv4 and IPv6 loopback. It also checked that clearing the
option suppresses the record and that getsockopt writes the length
before reporting a bad result pointer.

Native and direct Wasm runs passed. Node and two Chromium 153 rounds
with FEX matched the expected output and confirmed machine and
device closure. The source and logs are in
`2026-11-27/ip-original-destination`.

## Mount namespace ioctl diagnostics

The same fixture on native x86 and directly on the pinned Wasm64
kernel reads the mount namespace type and ID, then verifies that
`NS_MNT_GET_INFO` reports the same ID. It also exercises the
invalid-pointer and wrong-descriptor cases. Under FEX the scalar type
query succeeds and `NS_GET_MNTNS_ID` returns EFAULT with a valid x86
output pointer. The Wasm x86-64 ioctl dispatch has no namespace
output-buffer adapter for this request. Keep this gap in the
private syscall compatibility path. See
`2026-11-27/nsfs-pointer-ioctls`.

## Original GNU timeout

The distribution's x86-64 GNU `timeout` and `sleep` binaries ran
with their original dynamic loader and libc. Running
`timeout 0.3 /bin/sleep 5` gave the native exit status 124 and
empty stdout in Node and two Chromium 153 rounds. The machines
and devices closed in each run. Chromium also closed the page
and browser. The image and logs are in
`2026-11-27/coreutils-timeout`.

## glibc floating-point environment entry points

JIT `81ba2bf` exports `feupdateenv` at `GLIBC_2.2.5` and
`fegetmode` and `fesetmode` at `GLIBC_2.25`. The earlier thunk
failed symbol resolution. The current thunk restores the saved
x87/MXCSR environment before raising the saved public exceptions.
Internal calls use the thunk's existing local fenv implementations.
Mode restoration preserves the live x87 stack and exception flags,
including MXCSR sticky status with `FE_DFL_MODE`.

Five dynamic x86-64 cases passed in Node and two Chromium 153 rounds
each. They cover the saved and default control modes, masked
exception flags, and unmasked overflow, underflow, and inexact.
The signal consumer checked FWAIT's instruction address, the
`SIGFPE` code, and the saved x87/MXCSR fields. All machines and
devices closed. An initial masked browser run expected the wrong
launcher message for exit status 7. The corrected runner passed
both rounds using the same image. See `2026-11-27/libm-fenv-mode`.

## UDP extended error priority

JIT `777497b` forwards Linux `SO_SELECT_ERR_QUEUE`. An x86-64 UDP
program confirmed that a loopback port-unreachable error reports
priority through both `poll` and `epoll` only while the option is
enabled. Reading with `recvmsg(MSG_ERRQUEUE)` recovered the sent
payload and ICMP error and cleared readiness. The previous runtime
rejected the option with EOPNOTSUPP. Native and direct Wasm checks,
Node and two Chromium 153 rounds passed. The target runs confirmed
machine and device shutdown. See `2026-11-27/udp-error-priority`.

## Original taskset and legacy libm aliases

Unmodified x86-64 util-linux `taskset` selected CPU 1 in a two-CPU
machine and executed a separate ELF. The new image observed a
one-bit affinity mask and reported CPU 1 through `sched_getcpu`.
Node and two Chromium 153 rounds passed and confirmed machine
and device shutdown. See `2026-11-27/original-taskset`.

JIT `46cbfa4` exports `pow10@GLIBC_2.2.5` and
`pow10f@GLIBC_2.2.5` as non-default aliases of the existing
thunk implementations. The old runtime failed symbol resolution.
The dynamic x86-64 consumer exercised both aliases, range errno,
and the unchanged compatible and default `exp10` exports. Node
and two Chromium 153 rounds matched the native results and shut
down. See `2026-11-27/libm-pow10-compat`.

## Direct I/O alignment comparison

The ext4 fixture succeeded on all four aligned scalar operations.
Native Linux 6.14 rejected a one-byte-displaced input, while both
FEX and the direct Wasm program accepted it on the pinned Wasm64
7.1.5 kernel. The direct control preserved `O_DIRECT`, reported
512-byte memory and offset alignment through `STATX_DIOALIGN`,
and returned 4096 bytes for both unaligned positional operations.
This localizes the observed behavior to the platform path. The
comparison and geometry probe are in `2026-11-27/x86-direct-io-align`.

JIT `420a69a` preserves the x86 address's low page bits in the
staging buffer for direct regular-file and block-device I/O. It
keeps each vector's alignment independently and retains the
existing dense write snapshot for mapped-file synchronization.
On the same IPv6 source-route kernel, the original runtime
returned `EINVAL` for an aligned 64 KiB write. The corrected
runtime matched the native scalar and vector transfers, rejected
misaligned buffers, and preserved the file contents and offset.
The 4 KiB fixture passed with kernel `4d73271e3`. Each fixture
passed Node and two Chromium 153 rounds with resource closure.
The exact candidate images and logs are in the same recovery
directory. Concurrent `F_SETFL` can change the open-file status
between checking `O_DIRECT` and issuing the host call.

## Masked x87 square root

JIT `cef9a0b` records the masked denormal-operand flag for
positive denormal and pseudo-denormal x87 `FSQRT` inputs. It
returns x87 negative indefinite and records masked invalid for
unsupported encodings. The static x86-64 fixture matches native
results and status for six inputs, including signed zero and
negative finite input. The old runtime failed three cases. The
candidate passed Node and two Chromium 153 rounds with machine,
device, and browser shutdown verified. The fixture covers masked
exceptions. See `2026-11-27/x87-fsqrt-status`.

JIT `bcbb18b` preserves ST0 and records the pending exception when
`FSQRT` raises unmasked invalid or denormal operand. The next
`FWAIT` delivers the exception through the existing signal path.
The original runtime returned from `FWAIT` after negative input
with only the invalid status flag set. Three native x86-64 cases
now match in Node and two Chromium 153 rounds. The signal handler
checks the fault address, Linux signal code, saved control and
status words, and original ST0. The six masked cases also passed
again in both environments. Each run verified resource closure.
JIT `e0bcd57` also records an unmasked precision exception after
rounding the result. With sqrt(2) and control word `0x035f`, Node and
two Chromium 153 rounds matched the native `FPE_FLTRES` at `FWAIT`
and the rounded ST0 in the signal context. The old runtime returned
without a signal. Empty-stack behavior and C1 are outside these
checks. See `2026-11-27/x87-fsqrt-status`.

## x86-64 System V semaphore arrays

JIT `262590b` implements `semctl` `GETALL` and `SETALL` for x86-64
using the existing x86-32 staging path. The native x86-64 fixture
checks arrays of 3 and 257 elements, no copy beyond the reported
count, null-buffer `EFAULT`, intact values after rejection, a
write-only update, and `IPC_RMID` cleanup. The original runtime
rejected `SETALL` with `EOPNOTSUPP`. Node and two Chromium 153
rounds matched the native result and closed all resources. See
`2026-11-27/x86-sem-array`.

## Original GNU dd direct I/O

The unmodified x86-64 GNU coreutils 9.4 `dd` used `iflag=direct`
and 4 KiB blocks to read 8 KiB from ext4 through JIT `420a69a`
and Linux `4d73271e3`. Node and two Chromium 153 rounds matched
all bytes and exit status 0, then closed the machine and devices.
A separate Node run used `oflag=direct` and `conv=fsync` to copy
the file. Offline journal replay on a disk copy exposed the
destination, which matched the input byte for byte. See
`2026-11-27/original-dd-direct`.

## Original GNU tar extracting a sparse PAX archive

Unmodified x86-64 GNU tar 1.35 extracted a PAX archive through
original Dash onto writable ext4. A separate x86 verifier checked
all bytes of a 2 MiB file, its sparse allocation, hard-link inode,
symbolic-link target and `user.wasm_fixture` attribute. It called
`syncfs` before exit. Node and two Chromium 153 rounds passed and
closed all resources. Journal replay on a post-shutdown copy
confirmed the two allocated 4 KiB extents, the hard links and the
saved attribute. The earlier extract-only run returned success but
closed the machine before the changes could be verified on disk.
See `2026-11-27/original-tar-ext4`.

## exFAT volume-label ioctls

JIT `f625c57` forwards `GETFSLABEL` and `SETFSLABEL` for exFAT.
The x86 fixture verifies the exact label and NUL, checks that bytes
after the terminator stay untouched, and confirms that a rejected
setter leaves the label intact. The original JIT returned
`EOPNOTSUPP` on the first getter. The ASCII update passed in Node
and two Chromium 153 rounds, including remount and resource shutdown.
With kernel `f1fca3205`, the Unicode fixture also passed in Node and
two Chromium 153 rounds. It read back all UTF-8 bytes for `卷ABC`,
preserved the sentinel tail, rejected a bad setter pointer and read
the same label after a read-only remount. Each run confirmed closure.
The Node image passed an offline `fsck.exfat -n`. See
`2026-11-27/x86-exfat-label`.

## Original GNU Bash process substitution and coprocess

Unmodified x86-64 GNU Bash 5.2.21 read two lines through process
substitution, preserved status 37 across a `pipefail` pipeline, and
completed a bidirectional `coproc` round trip before reaping the child.
Each stage passed separately in Node. The combined script matched native
stdout and exit 0 in Node and two Chromium 153 rounds. The machines and
devices closed, followed by the browser page and browser. See
`2026-11-27/original-bash-processes`.

## Unrelated mremap with a live auxiliary file mapping

JIT `21e75f8` keeps the typed auxiliary backing when rebuilding an
unaffected mapping during `mremap`. A real x86-64 ELF mapped a
verified ext4 file through the lease test launcher, moved a separate
anonymous page, read the original file bytes again and unmapped both
mappings. The original lease-enabled build terminated with SIGSEGV.
The fixed build passed in Node and two Chromium 153 rounds, including
the broker's lease release check and resource closure. The test used
the existing opt-in lease launcher and shared memory grant. The normal
FEX build was restored and rebuilt. See `2026-11-27/fex-unrelated-mremap-lease`.

## Fixed relocation of a leased read-only mapping

JIT `78a3a02` carries the auxiliary backing through an equal-length
`MREMAP_FIXED` move. The x86-64 probe verifies exact bytes at the new
address, removal of the old address, preservation of the read-only
restriction, and unmapping. The prior build returned `EOPNOTSUPP`.
The updated build passed in Node and in two Chromium 153 rounds, with
lease release and resource closure in the opt-in test launcher. The
normal FEX build was restored and rebuilt. Fixed shrink shares the
updated path and remains to be verified in a target run. Growth,
zero-length aliases, and `MREMAP_DONTUNMAP` still reject auxiliary sources.
See `2026-11-27/fex-relocate-lease`.

## Zero-length alias and MREMAP_DONTUNMAP on leased read-only mapping

`SoftwareMapRemap.cpp` allows zero-length alias creation and
`MREMAP_DONTUNMAP` over non-writable file-backed `AuxiliaryReadBacking`
sources. Both `alias_lease` and the extended `remap_alias` x86-64 tests
verified exact bytes across original and moved aliases, `EACCES`/`SIGSEGV`
write protection before and after partial `munmap`, and clean lease release
in Node and two Chromium 153 rounds (`::vm-test::pass`, machine and all 3
devices closed, page and browser closed).

## Fixed shrink of a leased read-only mapping

An independent x86-64 guest probe (`remap_fixed_shrink_test`) mapped
two read-only `MAP_SHARED` pages over a leased file and relocated/shrank
them via `MREMAP_MAYMOVE | MREMAP_FIXED` from 8192 B to 4096 B,
confirming both old pages fault (`SIGSEGV`), the new 4096 B mapping
retains exact file bytes and `EACCES`/`SIGSEGV` read-only protection,
and `LiveLeases` returns to zero after `munmap`. Passed in Node and two
Chromium 153 rounds (`::vm-test::pass`, machine and all 3 devices closed,
page and browser closed).

## Auxiliary lease in-place shrink and fixed overwrite

A subsequent x86-64 guest probe (`remap_edge_cases_test`) verified
in-place shrink of a 2-page leased read-only `MAP_SHARED` mapping
(preserving prefix bytes while unmapping the tail), `EINVAL` on
zero-length self-overlapping `MREMAP_FIXED`, and `MREMAP_FIXED`
overwriting another live leased read-only mapping (`victim`) with clean
lease reclamation. Passed in Node and two Chromium 153 rounds
(`::vm-test::pass`, machine and all 3 devices closed, page and browser
closed).

## x87 stack-arithmetic unmasked exceptions and FSQRT edge flags

FEX routes x87 stack arithmetic (`FADD`/`FSUB`/`FMUL`/`FDIV`/`*P`) and
`OP_F80SQRTSTACK` to `WasmX87BinaryStack` / `WasmX87Sqrt`, and JIT
`SoftFloatUnary.cpp` preserves operands/`TOP` on unmasked `#I`/`#D`/`#Z`,
reports empty-stack `#IS` (`SF`/`IE`/`ES`/`B`), and sets exact `C1` on
inexact rounding. Both `x87_faddp_fsqrt_test` (5/5 cases) and the
Previously failing `x87-faddp-unmasked/consumer` passed in Node and two
Chromium 153 rounds (`::vm-test::pass`, machine/device/browser closure).

## Unmodified CPython 3.12 zlib workload after code-cache updates

Following the `UseScore` Clock decay and `SlotReverseIndex` updates,
unmodified x86-64 CPython 3.12 executing `zlib` compress/decompress/crc32
over un-thunked `libm.so.6`/`libz.so.1` completed in Node (`74.10s`, vs
`89.70s` prior baseline) and passed two Chromium 153 rounds with
`--runtime-timeout-seconds 180` (`::vm-test::pass`, machine and both
devices closed, page and browser closed).

## x87 comparison unmasked #I/#D exceptions and integer-store checks

`SoftFloatCompare.cpp` and Wasm64 `FCOMI` dispatch preserve `ST(0)`/`ST(1)`
and set `FSW.ES`/`FSW.B` on unmasked `#I`/`#D` comparisons instead of
popping the stack. `fist_fcom_probe_v2` verified `fistp`/`fisttp` and
`fcomp`/`fucomp`/`fcompp` against native behavior in Node and two
Chromium 153 rounds (`::vm-test::pass`, machine and both devices closed,
page and browser closed).

## x87 state save/restore and ucontext round-trip verification

Following the unmasked exception updates, `env_save_probe_v2` verified
`FNSTENV`/`FLDENV`, `FNSAVE`/`FRSTOR`, `FXSAVE`/`FXRSTOR`, and signal
`ucontext->uc_mcontext.fpregs` inspection/retry after an unmasked `faddp`
`#I` fault (`sw=b081`), passing in Node and two Chromium 153 rounds
(`::vm-test::pass`, machine and both devices closed, page and browser
closed).

## Guest/host-thunked CPython 3.12 zlib and 20,480-block eviction stress

CPython 3.12 executing `zlib` against guest-thunk `libm.so.6`/`libz.so.1`
paired with built `libm-host.so`/`libz-host.so` passed without hitting
`LoadLib` asserts in Node (`124.99s`) and two Chromium 153 rounds with
`--runtime-timeout-seconds 240` (`::vm-test::pass`, machine/device/browser
closure). Separately, `cache_stress` (20,480 x86-64 blocks across 3
mixed hot/cold phases exceeding `MaximumSlots = 16,384`) passed in Node
(`30.68s`) and two Chromium 153 rounds (`::vm-test::pass`,
machine/device/browser closure).

## x87 MMX switching and transcendental edge-case semantics

`SoftFloat.cpp` fixes Wasm64 boundary behavior in `FYL2X` (`(1, 0)` ->
`-Inf` with `ZE=1`, negative `x` -> indefinite NaN with `IE=1`),
`FYL2XP1(1, -0.0)` (preserves `-0.0`), and `FPATAN(+0.0, -0.0)` (`+pi`
with `PE=1`), alongside `EMMS`/MMX tag verification. `mmx_trans_probe_v3`
passed in Node and two Chromium 153 rounds (`::vm-test::pass`, machine
and both devices closed, page and browser closed).

## SSE MXCSR rounding and integer-conversion edge behavior

`sse_mxcsr_probe` verified `LDMXCSR`/`STMXCSR` preservation of `FTZ`/`DAZ`
and `RC` bits, `fesetround`-controlled rounding across `CVTSS2SI`,
`CVTSD2SI`, `ROUNDSS`, `ROUNDSD`, `ADDSS`, `ADDSD`, and `CVTTSS2SI`/
`CVTTSD2SI` indefinite/inexact flags (`mx=01`/`20`), matching native
x86-64 in Node and two Chromium 153 rounds (`::vm-test::pass`, machine
and both devices closed, page and browser closed).

## SSE FTZ/DAZ flush and unmasked MXCSR fault delivery

`sse_ftz_avx_probe` verified `DAZ=1` input subnormal flushing with
`DE=0`, `FTZ=1` underflow flushing with `UE|PE` (`0x30`), unmasked
`MXCSR` `divss` division-by-zero `SIGFPE` (`FPE_FLTDIV`), and
`AVX`/`OSXSAVE` CPUID reporting against native behavior in Node and two
Chromium 153 rounds (`::vm-test::pass`, machine and both devices closed,
page and browser closed).

## Flattened guest signal delivery for synchronous faults and siglongjmp

`SignalDelivery.cpp` and `Dispatcher.cpp` deliver guest signals without
entering a nested `RunWasmSignalHandler` host dispatch frame when
`HasKernelSignalFrame` is false, keeping `WasmSignalHandlerDepth == 0`,
preserving `HostMaskForHandler` via `KeepMaskOnExit`, clearing inherited
entries in `GuestFork.cpp` (`ClearWasmFlattenedSignals`), and servicing
`rt_sigreturn`/`sigreturn` directly in `RunDispatchLoop`. A test running
normal `rt_sigreturn`, 48 consecutive `PROT_NONE` `SIGSEGV` ->
`siglongjmp` escapes (verifying blocked `SIGUSR1` inside the handler),
and subsequent `fork()` + `waitpid()` passed in Node and two Chromium
153 rounds (`::vm-test::pass`, machine/device/browser closure).

## NS_GET_MNTNS_ID ioctl forwarding

FEX `Passthrough.cpp`/`IoctlEmulation.cpp` and JIT `GuestIoctl.cpp`
forward `NS_GET_MNTNS_ID` (`0x8008b705`). An x86-64 guest probe opened
`/proc/self/ns/mnt`, verified non-zero mount-namespace ID output, `EFAULT`
on an invalid pointer, and `ENOTTY` on a pipe FD in Node and two
Chromium 153 rounds (`::vm-test::pass`, machine and both devices closed,
page and browser closed).

## x87 FWAIT pending unmasked exception delivery

FEX dispatches `0x9B` (`X87FWAIT`) to `WasmCheckX87PendingInvalid`, and
JIT `GuestFaultOps.cpp` checks unmasked pending flags (`IE`..`PE`) in
`CpuStateFrame`, sets `FSW.ES`/`FSW.B`, and exits with `SIGFPE` and the
matching `FPE_*` code. Target runs (`fwait_invalid`, `fsqrt_unmasked`,
`fsqrt_precision`) passed in Node (`fwait_invalid` also passed in two
Chromium 153 rounds with `::vm-test::pass`, machine/device/browser closure).

## Code-cache UseScore decay and SlotReverseIndex eviction

`GeneratedCodeTransport` raises eviction watermarks from 50%->37.5% to
87.5%->75% with 8-bit `UseScore` Clock decay, while `ContextRuntime` and
`Wasm64JITCore` add `SlotReverseIndex`/`SlotToHandle` to replace linear
eviction scans. Host unit/perf checks, an 18,000-block arena eviction
fixture, and the `binutils-pipeline` multi-process workload passed in Node
and two Chromium 153 rounds (`::vm-test::pass`, machine/device/browser
closure).

## GCC 12 compiler pipeline under 128 MiB code arena

Under the 128 MiB code arena (`fex-wasm-jit` `84b78a0`), an unmodified
x86-64 GCC 12 multi-process compile/assemble/link pipeline (`cc1 -O2` +
`as` + `ld`) executed via `binfmt_misc` passed end-to-end in Node
(`261.33s`) and in two solo Chromium 153 rounds (`::vm-test::pass`,
`Linux binfmt_misc: x86 interpreter execution verified`, machine/device/page/browser
closed).

## 32-bit x87 DE..PE and ES/B preservation across signal frames

`FEX-wasm` commit `a7ca86f52` updates `GuestFramesManagement.cpp`
(`RestoreFrame_ia32`, `RestoreRTFrame_ia32`, `SetupFrame_ia32`,
`SetupRTFrame_ia32`) under `#if defined(ARCHITECTURE_wasm64)` to call
`SaveWasmX87AdditionalStatus` and `RestoreWasmX87AdditionalStatus`.
`i386_x87_probe` passed in Node and two Chromium 153 rounds
(`FEX guest: exact output and exit status 0 verified`, `::vm-test::pass`,
machine/device/browser closure), and `i386_fork` / `i386-mapping-target`
passed in Node.

## i386 siglongjmp, nested altstack signals, and SMC/code invalidation

Three additional end-to-end suites passed in Node and two solo Chromium
153 rounds (`FEX guest: exact output and exit status 0 verified`,
`::vm-test::pass`, machine and both devices closed, page and browser
closed) without requiring runtime changes:

- `i386_siglongjmp_fork_test`: 32-bit `SA_SIGINFO` and legacy signal frames,
  48 `PROT_NONE` `SIGSEGV` -> `siglongjmp` escapes preserving `sa_mask`,
  and subsequent `fork()`/`waitpid()`.
- `altstack_nested_signal_test`: `sigaltstack` execution of `SIGUSR1` +
  nested synchronous `SIGSEGV` recovery with return to main stack.
- `smc_test`: `mprotect(RW->RX)` over cross-page hot stubs, `munmap` +
  `mmap(MAP_FIXED)` at the same VA, `mremap` relocation + rewrite, and
  `fork()` executing rewritten code.

## Atomics, multithreaded signals, dynamic i386 C++, SIMD, and ABI/trap suites

Additional end-to-end verification suites passed in Node (`--cpus 2` for
multithreaded tests) and two solo Chromium 153 rounds (`FEX guest: exact
output and exit status 0 verified`, `::vm-test::pass`, machine and both
devices closed, page and browser closed) without requiring runtime changes:

- `pthread_signal_restart_test`: concurrent per-thread `rt_sigreturn` and
  `siglongjmp` flattened signals with `pthread_kill`, plus blocking `read`
  `EINTR` vs `SA_RESTART`.
- `atomic_x64_probe` and `atomic_i386_probe`: `LOCK CMPXCHG16B`, `LOCK XADD`,
  `LOCK CMPXCHG`, `XCHG`, `LOCK BTS/BTR/BTC`, and `i386` `LOCK CMPXCHG8B`
  flag and 50,000-iteration zero-tear contention under `--cpus 2`.
- `i386_dyn_probe`: dynamically linked 32-bit `i386` C++ binary (`ld-linux.so.2`,
  `libstdc++.so.6`, `libgcc_s.so.1`, `libc.so.6`, `libm.so.6`) covering `dlopen`,
  cross-`.so` DWARF unwind, `std::thread` + `thread_local` (`GS`), `SIGUSR1`,
  and `fork()` + `waitpid()`.
- `jit_stress_test`: `memfd_create` executable mapping + `fork()`,
  `madvise(MADV_DONTNEED)` zeroing + 16x `mprotect(RW->RX)`, and 2-CPU
  concurrent SMC/unmap race.
- `sse4_probe`: bit-exact SSSE3 (`PSHUFB`, `PHADDD`, `PMADDUBSW`, `PALIGNR`),
  SSE4.1 (`DPPS`/`DPPD`, `PTEST`, `ROUND*`), and SSE4.2 (`PCMP*STR*`, `CRC32`).
- `abi_trap_probe`: 128-byte System V Red-Zone and `DF` (`STD`) preservation/clear
  across signal handlers, `IDIV` `SIGFPE`/`FPE_INTDIV`, `UD2` `SIGILL` `REG_RIP`
  advance, and `INT3` `SIGTRAP`.
- Unmodified guest workloads under the private code arena kernel: `vfork`,
  `clone` guest stack, `dash` fork, `openssl dgst -sha256`, `sqlite3` WAL
  database operations, and `jq` regex/array pipeline.

## Extended x86/ABI, memory/process lifecycle, and multi-process Chrome 153 passes

`FEX-wasm` commit `adcd9d444` updates `Thread.cpp` (`arch_prctl`
`ARCH_GET_FS` and `ARCH_GET_GS`) under `#if ARCHITECTURE_wasm64` to use
`FEXWasmCopyToUser`. Nine additional suites passed in Node (`--cpus 2` for
multithreaded tests) and two solo Chromium 153 rounds (`::vm-test::pass`,
machine and both devices closed, page and browser closed):

- `flag_corner_x64` and `flag_corner_i386`: `SHLD`/`SHRD` (`cl=0,1,>1`),
  `MUL`/`IMUL`, `DIV`/`IDIV`, `BSF`/`BSR` (`src=0` dst preservation),
  memory `BT*` negative/cross-word bit offsets, `INC`/`DEC`/`ADC`/`LAHF`/`SAHF`/`PUSHFQ`/`POPFQ`.
- `cross_page_x64` and `cross_page_i386`: 4 KiB page-crossing `u64`, `MOVDQU`
  `u128`, 80-bit `FLDT`/`FSTPT`, split-page `PROT_NONE` `SIGSEGV` (`si_addr`
  at `off=4096`) + unlock restart, and `STD` reverse `REP` string ops.
- `seg_tsc_x64` and `seg_tsc_i386`: dynamic `ARCH_SET_GS`/`ARCH_GET_GS`,
  `ARCH_GET_FS` save/restore around custom `%fs` + `SIGUSR1` + `rt_sigreturn`,
  `RDTSC`/`RDTSCP` monotonicity, and `--cpus 2` per-thread `%gs`.
- `fpu_fork_unaligned_atomic`: `--cpus 2` `FCW`/`MXCSR` isolation, `fork()`
  FPU/`XMM`/`ST` inheritance, and unaligned `p+62`/`p+4094` `LOCK XADD`/`LOCK CMPXCHG`.
- `mt_fork_shared` and `execve_msync`: `--cpus 2` `fork`/`vfork` `EOPNOTSUPP`
  under `mm_users > 1`, clean post-`join` `fork()`, `SharedFileBacking` alias
  behavior vs single-process `pread`/`msync(MS_SYNC)` visibility, and
  `x86-64 -> i386 -> x86-64` `execve` / `posix_spawn` state reset.
- `iov_splice`, `async_fault`, and `futex_robust`: self `process_vm_readv`/`writev`,
  `preadv2`/`pwritev2`, `copy_file_range`, `sendfile`, `tee`, `splice`;
  `epoll`/`EPOLLET`/`eventfd`/`timerfd`/`signalfd4`/`inotify`; exact
  `SEGV_MAPERR` vs `SEGV_ACCERR`; `RLIMIT_NOFILE`; `FUTEX_WAIT_BITSET`/`REQUEUE`/`WAKE_OP`,
  `set_robust_list` (`EOWNERDEAD`), and `membarrier`.
- Private code arena workloads: `gnu-make-node` (`Linux binfmt_misc: x86 interpreter execution verified`,
  2 rounds PASS), plus after fixing `FEX-wasm` `creat` guest path copying (`7d5957800`), `FEX-wasm` full 2-bit x87 FTW tags (`ec55e4dab`), `FEX-wasm` / `fex-wasm-jit` `F2XM1` and out-of-range trig `C2` (`9f18b5e4b` / `23f6ceb`), and retiring `GeneratedCodeImports` on worker stop/exit (`3323070`), all of the following additional suites passed Node and two solo Chromium 153 rounds (`::vm-test::pass`, machine and both devices closed, page and browser closed):
  - `x87_trans_sse_cmp`, `x87_sub_div_align` (`x86-64` and `i386`), `x87_fisttp_bcd` (`x86-64` and `i386`), and `x87_fprem_scale` (`x86-64` and `i386`);
  - `unix_tcp_test`, `clone_ns_test`, `rt_sig_dl` (`x86-64` + `i386`), `memfd_prctl` (`x86-64` + `i386`), and `i386_compat_syscalls`;
  - Private code arena workloads with patched `GeneratedCodeImports` retirement: `archive-node` (`tar`/`gzip`/`xz`/`diff`), `python-ctypes-node`, and `git-node`.
  - Additional solo Chrome 153 (`Google Chrome 153.0.8010.36`, two-round `::vm-test::pass` + machine/device/page/browser clean shutdown): `py-mp-node`, `py-ssl-sqlite-node`, `curl-node2`, `vm-run-posix-misc`, `vm-run-pidfd-statx-pty`, `vm-run-rlimit-seccomp`, `vm-run-ipc-sched`, `vm-run-ucontext-cancel` (`ucontext` + `dl_iterate_phdr` + non-blocking `pthread_testcancel`), and `x87_fcmov_flags` (`work_x64` and `work_i386`).
  - After `fex-wasm-jit` commit `8380870` deferred `SYS_exit` invoked inside blocking `DispatchMode::SignalHandler` (`SIGCANCEL`) back to top-level `DispatchMode::Normal`, four more suites passed Node `--cpus 2 --binfmt-misc` and two solo Chromium 153 rounds (`::vm-test::pass`, machine and both devices closed, `PASS`, page and browser closed):
    - `vm-run-blocking-cancel` (`SIGCANCEL` during blocking `nanosleep`/`futex` on both `x86-64` and `i386`);
    - `vm-run-runtime-misc` (`setitimer`/`timer_create`, `flock`/`F_OFD_SETLK`, `getrandom`, `membarrier`, `signalfd4`+`epoll_wait` on `x86-64` and `i386`);
    - `vm-run-sigctx-tls` (`sigaltstack`+`ucontext_t`+`SA_NODEFER`, `madvise(MADV_DONTNEED)`, multi-threaded `dlopen` `global-dynamic` TLS on `x86-64` and `i386`);
    - `vm-run-ipc-file` (`SCM_RIGHTS` `memfd`+`pipe` across `fork`, `inotify`+`eventfd2`+`timerfd` in `epoll_wait`, concurrent `pthread` `preadv`/`pwritev`+`fsync` on `x86-64` and `i386`);
    - `vm-run-abi-sync` (`#!/bin/sh -> x86-64 -> i386 -> x86-64` 3-layer interpreter chain with `pipe2(O_CLOEXEC)`/`waitid(P_PIDFD)` plus 2-CPU `pthread_barrier_wait`/`pthread_rwlock`/`sem_timedwait(ETIMEDOUT)`);
    - `vm-run-avx-bmi` (paired with `FEX-wasm` `4009a3556` distinguishing aligned `VMOVAPS`/`VMOVAPD`/`VMOVDQA` vs unaligned `VMOVUPS`/`VMOVUPD`/`VMOVDQU` on wasm64 and `fex-wasm-jit` `fa89a53` advertising `BMI1`/`BMI2` independently: verified misaligned aligned-move `SIGSEGV`, unaligned `vmovups`/`vmovdqu` OK, and full `x86-64` + `i386` `CPUID`/`BMI1`/`BMI2`);
    - `vm-run-sse-mxcsr` (`x86-64` and `i386` MXCSR 4 rounding modes, `DAZ`/`FTZ` + syscall preservation, `QNaN`/`SNaN`, `minss`/`maxss`/`minsd`/`maxsd`, `ucomiss`/`comiss` `IE`/flags);
    - `vm-run-smc-trap` (`x86-64` and `i386` self-modifying code `PROT_RWX` <-> `PROT_EXEC` + 2-thread rewrite, `TF` single-step `SIGTRAP`/`TRAP_TRACE`, `IDIV 0` & `INT_MIN/-1` `SIGFPE`, `UD2` `SIGILL` `ucontext` recovery);
    - `vm-run-spawn-memfd` (after `ConsumeWasmGuestExecFilename` `/proc/self/fd/<ExecFD>` fallback for `memfd:` executables: `posix_spawn`, `prctl`/`comm`/`sched_getaffinity`/`auxv`, and `memfd_create` `fexecve` + `execveat(AT_EMPTY_PATH)` + non-`MFD_CLOEXEC` `AT_EXECFD` returning `"/memfd:... (deleted)"` on `x86-64` and `i386`);
    - `vm-run-crypto-cas` (2-CPU `cmpxchg16b`/`cmpxchg8b`, NIST AES-128 enc+dec, `pclmulqdq` all 4 selectors, `SHA-NI` 1/256, `crc32{b,w,l,q}`, `popcnt`/`lzcnt`/`tzcnt`, Node `--cpus 2` + Chrome 153 2 rounds PASS);
    - `vm-run-cxx-dlopen` (`x86-64` and `i386` `dlopen`/`dlsym`/`dlclose`, `.init_array`/`.fini_array`, `IFUNC`, cross-DSO C++ exception throw/catch on main & 2-CPU pthread, `thread_local` reverse dtor, `posix_spawnp`, Chrome 153 2 rounds PASS);
    - `vm-run-rep-lockbt` (`x86-64` and `i386` forward/backward `REP STOS`/`MOVS`/`SCAS`, `LOCK BT`/`BTC`/`BTR`/`BTS` atomic bitops across 2 CPUs, Node `--cpus 2 --binfmt-misc` and Chrome 153 2 rounds PASS);
    - `SharedInvalidateExit` (`Source/Interface/Core/JIT/{IRCompiler.h,IRCompiler.cpp,CodeInvalidationOps.cpp}`): shares a single cold `InvalidateCode` epilogue per compiled block instead of per-exit materialize/restore, verified with `smc_trap` in Node `--cpus 2 --binfmt-misc` and Chrome 153 2 rounds PASS;
    - `ContextIndexedOps` compile-time overlap narrowing (`Source/Interface/Core/JIT/ContextIndexedOps.cpp`): computes `[RangeStart, RangeEnd)` from `BaseOffset`/`Stride`/`AccessBytes` and spills/reloads only overlapping cached GPR/`PF`/`AF`/`XMM` locals (zero spills for `mm[]`), verified with `sse_mxcsr` in Node `--cpus 2 --binfmt-misc` and Chrome 153 2 rounds PASS;
    - `vm-run-io-mux` (`x86-64` and `i386` `epoll_wait` aggregating `eventfd`/`signalfd`/`timerfd`/`inotify` + `sendfile`/`copy_file_range`, Chrome 153 2 rounds PASS);
    - `vm-run-sigjmp-rep` + `SignalDelivery.cpp` flattened kernel signal delivery (`Source/Interface/HLE/SignalDelivery.cpp`): routes `HasKernelSignalFrame == true` signals through `FlattenedSignalStack` while preserving `Frame->WasmSyscallDepth`, `SA_RESTART`, and `FEXWasmSignalSyscallFinish` + `WasmSignalRestoreGeneration`, verified on `x86-64`/`i386` `siglongjmp` out of `SIGUSR1` + repeat `raise` + `SA_RESTART` + `REP`/`LOCK BT` (Chrome 153 2 rounds PASS);
    - `vm-run-fs-rlimit` (`x86-64` and `i386` `statx`, `renameat2`, `fallocate`/`ftruncate`, `xattr`, `prlimit64`, `getrusage`, `sysinfo`, `getrandom`, `umask`, Chrome 153 2 rounds PASS);
    - `vm-run-sigstack-fpu` (`x86-64` and `i386` dirty x87/`XMM`/`MXCSR` preservation across signal frames, `SA_ONSTACK` + `SS_AUTODISARM`, `SA_SIGINFO` `si_addr`/`SEGV_ACCERR`, `SA_NODEFER`, 2-level nested `sigaction` + `siglongjmp`, Chrome 153 2 rounds PASS);
    - `vm-run-unix-ipc` (`x86-64` -> `i386` `posix_spawn`, `AF_UNIX` `SOCK_STREAM` + `SOCK_SEQPACKET` `SCM_RIGHTS` FD passing & `SCM_CREDENTIALS`/`SO_PEERCRED`, `flock`/`lockf`, `preadv`/`pwritev`, `dup3`, `uname`/`getgroups`, Chrome 153 2 rounds PASS).
    - `SparseXMM` + `/proc/cpuinfo` (`FEX-wasm` `CPUID.cpp` `SetupHostHybridFlag()` `PerCPUData` + `GuestRegisterMask` XMM mask prescan & foreign-call/restore threading in `fex-wasm-jit/Source/Interface/Core/JIT/`, hardened `OP_LOADCONTEXT`/`OP_STORECONTEXT` `[Offset, Offset + 32)` & `FPRFixed`): verified dual-arch `sse_mxcsr` and `sigstack_fpu` in Node (`--cpus 2 --binfmt-misc`) and solo Chrome 153 (`153.0.8010.36`) 2 consecutive rounds `PASS`, plus `/proc/cpuinfo` & `xmm_clobber_check` in Node `PASS`.
    - `vm-run-proc-madvise` (`x86-64` + `i386` `/proc/self/*`, `/proc/cpuinfo` after `4b5a4f45d`, `sched_setaffinity`/`getcpu`, `madvise(MADV_DONTNEED)`, `mlock` `ENOSYS` under `CONFIG_MMU=n`, Chrome 153 2 rounds PASS).
    - `vm-run-rt-sig-x87` (`x86-64` + `i386` queued `SIGRTMIN+1` FIFO `sigqueue`/`sigtimedwait`/`SYS_rt_tgsigqueueinfo`/`SYS_tgkill` across cores, `fcomi`/`fucomi`/`fcmov*`/`fsin`/`fcos`/`fpatan`/`fscale`/`fyl2x`, `PCLMUL`/`AES`/`BMI1`/`BMI2`; fixes in `SignalDelivery.cpp` `HasInterruptedSyscall` on flattened signal return unmasking + `SoftFloat.cpp` non-tail calls + `CMakeLists.txt` `cephes_128bit -mno-tail-call`: Node & Chrome 153 2 rounds PASS).
    - `vm-run-x87-trans-sse4` (`x86-64` + `i386` `f2xm1`, `fptan` incl. out-of-range `C2=1`, `fsincos`, `fprem`/`fprem1` C0/C1/C3/C2 convergence, `fxtract`, `frndint` 4 RC modes, SSE4.1/SSE4.2 `ptest`/`blendvps`/`pblendvb`/`roundss`/`roundsd`/`pmuldq`/`pmulld`/`phminposuw`/`crc32`/`pcmpistri`/`pcmpestri`, `rdtscp`: Node & Chrome 153 2 rounds PASS).
    - `vm-run-atomic-unaligned-flags` (`x86-64` + `i386` unaligned loads/stores, 2-CPU `cmpxchg16b`/`cmpxchg8b`/`lock btc`, `bswap`/`bsr`/`bsf`/`lzcnt`/`popcnt`/`lahf`/PF: Node & Chrome 153 2 rounds PASS).
    - `vm-run-pty-jobctl` (`x86-64` <-> `i386` PTY `TIOCSCTTY`/`TIOCGPGRP`/`TIOCSPGRP`/`TIOCOUTQ`/`TIOCSWINSZ`/`TIOCGWINSZ`/`SIGHUP` after `FEX-wasm` `f85890b53` `x32/IoctlEmulation.cpp` fix: Node & Chrome 153 2 rounds PASS).
    - `vm-run-net-sockopt-ancillary` (`x86-64` <-> `i386` `SO_RCVTIMEO`/`SO_SNDTIMEO`/`SO_LINGER`/`TCP_NODELAY`/`IP_TTL`/`IPV6_V6ONLY`, `IP_PKTINFO`/`IPV6_PKTINFO` `cmsghdr` ancillary data across `cmsg=16`/`12`, `EINPROGRESS`+`SO_ERROR`/`MSG_PEEK`/`MSG_WAITALL`/`SHUT_WR`: Node & Chrome 153 2 rounds PASS).
    - `SparseGPR+PF/AF` (`Source/Interface/Core/JIT/IRCompiler.cpp`: prescans fixed `GPRFixed`/`FPRFixed`, `MarkContextOverlap` for `[gregs, pf_raw+af_raw, xmm]`, paired PF/AF flush overlap, `OP_MEMCPY`/`OP_WASMREPMEMCPY32`, `OP_LOADCONTEXTPAIR`/`OP_STORECONTEXTPAIR`, `OP_CONTEXTCLEAR`; clean A/B without Chrome: `gxx-cc1plus-tiny` `-2.1%` wall / `-5.5%` pubMiB, `py-stdlib` `-8.5%` wall / `-6.5%` pubMiB; verified with rebuilt `Bin/FEX` on `vm-run-fpu-exception-mxcsr-state`).
    - `vm-run-fpu-exception-mxcsr-state` (`x86-64` + `i386` x87 sticky exceptions/`FNCLEX`/`FNSTENV`/`FLDENV`/`FXSAVE64`/`FXRSTOR64`/`FXSAVE`/`FXRSTOR`, `MXCSR` sticky flags + syscall preservation, `SA_SIGINFO` `ucontext_t` FPU roundtrip, `INT3` `SIGTRAP` with `-mstackrealign` on `i386`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-avx2-fma-bmi-sha` (`x86-64` + `i386` dynamic `CPUID`-gated `BMI1`/`BMI2`/`ADX`/`MOVBE`/`SHA` + `AVX`/`AVX2`/`FMA`/`F16C` gate consistency on `50e44de` `SparseGPR+PF/AF`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `FEX-wasm` `38ee571de` (`Source/Tools/LinuxEmulation/LinuxSyscalls/SignalDelegator/GuestFramesManagement.cpp`: `#if defined(ARCHITECTURE_wasm64)` 16-byte SP alignment in `SetupRTFrame_ia32` + `MaxRealtimeSignalFrameSize` padding so `i386` SSE2 signal handlers without `-mstackrealign` execute `movaps` cleanly; rebuilt `FEX`, verified Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-fs-lock-lease-xattr` (`#407`, `x86-64` + `i386` POSIX `fcntl` / OFD locks + `F_SETLEASE` + `flock` + `xattr`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-epoll-timer-signalfd-edge` (`#424`, `x86-64` -> `i386` `posix_spawn` + `EPOLLET`/`EPOLLONESHOT`/`EPOLLRDHUP`/`epoll_pwait` + `timerfd_settime(TFD_TIMER_ABSTIME|TFD_TIMER_CANCEL_ON_SET)` + `signalfd4` `sigqueue` payload & inherited `sigprocmask`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-sysv-ipc-posix-mq` (`#433`, `x86-64` <-> `i386` cross-arch SysV `msgget`/`msgsnd`/`msgrcv`, `semget`/`semtimedop`, `shmget`/`IPC_STAT`/`IPC_RMID` + `eventfd` `EFD_SEMAPHORE` + `pipe2(O_DIRECT)`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-timer-itimer-clock-nanosleep` (`#440`, `x86-64` + `i386` `setitimer`/`alarm`, `timer_create(SIGEV_SIGNAL & SIGEV_THREAD_ID)` + `timer_getoverrun`, `clock_nanosleep(TIMER_ABSTIME & EINTR remain)`, `clock_gettime`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-openat2-statx-pidfd-send` (`#443`, `x86-64` + `i386` `openat2(RESOLVE_NO_SYMLINKS/BENEATH/IN_ROOT)`, `statx`, `renameat2(RENAME_NOREPLACE/EXCHANGE)`, `copy_file_range`, `pidfd_open`/`pidfd_send_signal` across `posix_spawn`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-prctl-rlimit-caps-creds` (`#451`, `x86-64` + `i386` `prctl` / `rlimit` / capabilities / credentials across `posix_spawn`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-splice-tee-vmsplice-preadv2` (`#474`, `x86-64` + `i386` `splice(SPLICE_F_MOVE)` / `tee(SPLICE_F_NONBLOCK)` / `vmsplice` / `sendfile64` / `preadv2` & `pwritev2` (`RWF_DSYNC`, `RWF_APPEND`): Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
    - `vm-run-inotify-fanotify-eventfd-memfd` (`#491`, `x86-64` + `i386` `inotify_init1` + `epoll_wait`, `memfd_create` / `F_ADD_SEALS`, `eventfd(EFD_SEMAPHORE | EFD_NONBLOCK)`, 80 KiB `copy_file_range` + `fallocate` `SEEK_HOLE`/`SEEK_DATA`: Node `--cpus 2 --binfmt-misc` & Chrome 153 2 rounds PASS).
- `FEX-wasm` `955841ec8` + `fex-wasm-jit` `3f9150d` (`#ifdef ARCHITECTURE_wasm64` `pthread_create` `EAGAIN` retry up to 200x in `Threads.cpp`/`Thread.cpp`/`Syscalls.cpp`; `WasmDispatchBudget = 512`, `CodeManager` per-module `UsedImports` subset registration, `WasmImportTracker` linear fallback, `EmitFinishPureForeignCall` + `TestCodeManager` passing; rebuilt production SDK `Bin/FEX`): verified across 5 additional dual-arch (`x86-64` + `i386`) suites in Node (`--cpus 2 --binfmt-misc`) and solo Chromium `153.0.8010.36` 2 consecutive rounds (`Round 1`/`Round 2` `observed ::vm-test::pass; machine.closed and both devices closed`, `PASS`, `Browser closed`):
  - `vm-run-robust-futex-clone-tls` (`#412`, `FUTEX_WAIT`/`FUTEX_WAKE` + `robust_list` `EOWNERDEAD`, `clone` + `CLONE_THREAD` + per-thread TLS);
  - `vm-run-sock-unix-cmsg-cred-fd` (`#507`, `AF_UNIX` `SOCK_STREAM` + `SOCK_SEQPACKET` `SCM_RIGHTS` + `SCM_CREDENTIALS` / `SO_PEERCRED`);
  - `vm-run-aio-io-uring-eventfd` (`#519`, POSIX AIO / `io_uring` + `eventfd` readiness);
  - `vm-run-mmap-mremap-mprotect-msync` (`#515`, anon `mmap`/`mprotect`/`mremap`/`MADV_DONTNEED`, `MAP_SHARED` `msync` vs `MAP_PRIVATE` CoW, `PROT_NONE` `SIGSEGV` `SA_SIGINFO` recovery);
  - `vm-run-sched-affinity-rusage-times` (`#497`, `sched_getaffinity`/`sched_setaffinity`, `getrusage`/`times`, `sysinfo`/`uname`/`getrandom`/`prlimit64`);
  - `vm-run-pthread-rwlock-barrier-cond` (`#532`, `x86-64` + `i386` `--cpus 2` `pthread_rwlock`/`pthread_barrier`/`pthread_cond_timedwait` contention);
  - `vm-run-renameat2-tmpfile-linkat` (`#544`, `x86-64` + `i386` `renameat2(RENAME_EXCHANGE/NOREPLACE)` / `O_TMPFILE` + `linkat(AT_EMPTY_PATH)` / `AT_SYMLINK_NOFOLLOW`).
- `fex-wasm-jit` `701667f` (`Source/Interface/HLE/SoftwareMapRemap.cpp`, `test/mremap-split-vma-restore.c`): extends `WasmRemapGuestMemory` to traverse contiguous `VMATracking.VMAs` entries with matching `Resource`, contiguous `Offset`, matching `Flags`, and matching `ProtectionBits` when sub-range `mprotect` splits remain uncoalesced (`test/mremap-split-vma-restore.c` native pass + host `Emitter` CTest + `wasm64` SDK rebuild OK).
- `fex-wasm-jit` `747f16d` (`Source/Interface/Core/JIT/{DispatchBudgetOps.cpp,BranchOps.cpp,IRCompiler.{h,cpp}}`, `unittests/TestStepAIR.cpp`): Step A Wasm code-cache & dispatch optimization — single-load `CooperativeDispatchBudget` via `LocalTee(WasmScratchLocal0)`, inline `Budget==0` short-circuit before `FEXWasmResolveTailTarget`, and `SharedTailExit` deduplication for functions with `>=2` `Op_ExitFunction` exits (`Emitter` `1/1 Passed`, `TestCodeManager: all pass`, `wasm64` SDK `Bin/FEX` rebuilt; solo Node `--cpus 2` A/B benchmarks on `gxx-cc1plus-tiny`: `pubMiB` `166.07->154.81 MiB`, `releases` `8295->6955`, `invMs` `8879->8510 ms`; `py-stdlib`: `pubMiB` `107.27->98.92 MiB`, `invMs` `13417->13147 ms`).
- Additional real `x86-64` + `i386` Linux userland workloads verified `PASS` under `--cpus 2` Node & solo Chromium `153.0.8010.36` (2 consecutive fresh VM rounds, `observed ::vm-test::pass; machine.closed and both devices closed`, `PASS`, `Browser closed`):
  - `vm-run-mremap-split-vma-restore` (`#575`, split-VMA `mprotect` + `mremap` grow/`MREMAP_FIXED`/`MREMAP_DONTUNMAP` + shared `ZeroLengthAlias`);
  - `vm-run-net-ipv6-mmsg-timestamp` (`#576`, `AF_INET6` `IPV6_V6ONLY` dual-stack TCP/UDP, `sendmmsg`/`recvmmsg`, `SO_TIMESTAMPNS`/`SCM_TIMESTAMPNS`);
  - `vm-run-x86-string-bcd-flags-edge` (`#583`, `rep movs`/`cmps`/`scas`/`lods`/`stos` + `DF=1`, x86 BCD `daa`/`das`/`aaa`/`aas`/`aam`/`aad`, `shld`/`shrd`/`btc`/`btr`/`bts`/`bsf`/`bsr`, `cdqe`/`cqo`/`sahf`/`lahf`/`pushf`/`popf`);
  - `vm-run-fd-dup-cloexec-flock-statfs` (`#586`, `dup2`/`dup3`/`F_DUPFD_CLOEXEC`, `O_CLOEXEC`/`FD_CLOEXEC` across `execve`, `flock` shared/exclusive/upgrade/`EWOULDBLOCK`, `statfs`/`fstatfs`/`statvfs`/`fstatvfs`);
  - `vm-run-glibc-regex-search-time` (`#628`, `x86-64` + `i386` `regcomp`/`regexec`, `fnmatch`/`glob`, `qsort_r`/`bsearch`/`tsearch`/`hcreate_r`, `mktime`/`gmtime_r`/`strftime`/`strptime`, `inet_pton`/`inet_ntop`, `snprintf`/`strtod`/`sscanf`);
  - `vm-run-file-mmap-cow-trunc-sigbus` (`#631`, `x86-64` + `i386` `MAP_SHARED` vs `MAP_PRIVATE` CoW, `ftruncate` `SIGBUS` `SA_SIGINFO` `si_addr` + `siglongjmp` recovery & re-extend, `--data-ext4` `fallocate(FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)` on live mapped `ext4` page, `madvise(MADV_DONTNEED)`).
- Landed compatibility & lifecycle hardenings (`Emitter` `1/1 Passed`, `wasm64` SDK `Bin/FEX` rebuilt):
  - `fex-wasm-jit` `d98f98c` + `FEX-wasm` `710794160`: `GuestAIO` dual-width bounce-buffer compatibility (`io_setup`/`io_destroy`/`io_submit`/`io_cancel`/`io_getevents`/`io_pgetevents`/`io_pgetevents_time64`, 31-bit opaque `GuestCtx`, `shared_ptr` UAF-safe cancellation, lock-free `FEXWasmResetAIOAfterFork`, pre-submit `aio_key=0` writeback; `test/aio-compat-bounce.c` native `x86-64` + `i386` pass).
  - `fex-wasm-jit` `d55ea31`: `TemporarySyscallSignalMaskScope` synchronizing `CurrentSignalMask.Val` and `TIF_RESTORE_SIGMASK` `Backup.sa_mask` across `ppoll`/`pselect6`/`epoll_pwait`/`epoll_pwait2`/`io_pgetevents`.
  - `FEX-wasm` `561d84e70`: `SetupFrame_x64` (`#if defined(ARCHITECTURE_wasm64)`) 16-byte stack alignment (`xstate` 64B / `_libc_fpstate` 16B / `ucontext_t` 16B) fixing `FEX_PACKED` misalignment.
  - `fex-wasm-jit` `8a02be6` + `FEX-wasm` `352114c44` + `ef2b1d97a`: `WasmExiting` + `TM.WaitForOnlyWasmThread` (with 50ms exiting grace window in `ef2b1d97a`).
- Additional dual-arch (`x86-64` + `i386`) real-userland workloads verified `PASS` under `--cpus 2` Node & solo Chromium `153.0.8010.36` (2 consecutive fresh VM rounds, `observed ::vm-test::pass; machine.closed and both devices closed`, `PASS`, `Browser closed`):
  - `vm-run-splice-sendfile-copyfilerange` (`#647`, `pipe2(O_NONBLOCK)`, `F_GETPIPE_SZ`/`F_SETPIPE_SZ`, `FIONREAD`, `vmsplice`, `tee`, `splice`, `sendfile`, `copy_file_range`, `preadv2`/`pwritev2(RWF_APPEND)` across `x86-64` & `i386`);
  - `vm-run-x86-simd-fpu-crypto` (`#649`, x87 4 rounding modes + sticky FPU flags, CPUID-gated SSE2/SSSE3/SSE4.1/SSE4.2/PCLMULQDQ/AES-NI/AVX, real system `libz.so.1` `deflate`/`inflate`/`crc32`, real system `libcrypto.so.3` `SHA-256`/`HMAC-SHA256`/`AES-256-GCM` across `x86-64` & `i386`);
  - `vm-run-epoll-et-seqpacket-timerfd` (`#660`, `epoll_create1` `EPOLLET|EPOLLONESHOT|EPOLLRDHUP` + `EPOLL_CTL_MOD`, `socketpair(AF_UNIX, SOCK_SEQPACKET)` `MSG_PEEK|MSG_TRUNC`, `timerfd`, `signalfd4`, `eventfd2(EFD_SEMAPHORE)` across `x86-64` & `i386`).
- Merged `fex-wasm-jit` `64aff10` + `FEX-wasm` `cecaaf60a` (`GuestNuma` + `GuestSocketIoctl`), updated `scripts/build-private-code-arena-runtime.py` (`511e372`) for `worker_exit()` `active_workers` tracking, rebuilt `runtime-128m` from `distro` `76a3bf4` (`77bb7ba` post-thread dynamic-vfork support), and verified four more dual-arch (`x86-64` + `i386`) suites `PASS` under `--cpus 2` Node & solo Chromium `153.0.8010.36` 2 consecutive fresh VM rounds (`observed ::vm-test::pass; machine.closed and both devices closed`, `PASS`, `Browser closed`):
  - `vm-run-posix-mq-shm-sem-notify` (`#611`, `pthread_create` + `pthread_join` followed by cross-arch `posix_spawn` and POSIX message queues, shared memory & semaphores);
  - `vm-run-numa-ioctl-hardening` (`#686`, single-node `GuestNuma` bounds/`EFAULT` + `GuestSocketIoctl` `0x8900..0x89FF`/`0x5400..0x54FF` & `FIOCLEX`/`FIONCLEX` passthrough across `x86-64` & `i386`);
  - `vm-run-libm-fenv-complex-cxx` (`#688`, C++ `<cmath>`/`<cfenv>`/`<complex>` directed rounding, FP exceptions, transcendentals, `NaN`/`±Inf`/`-0.0`/subnormals across `x86-64` & `i386`);
  - `vm-run-sigqueue-sigwait-pselect-ppoll` (`#589`, queued `sigqueue`/`sigtimedwait`, `pselect`/`ppoll`, and post-thread `posix_spawn` across `x86-64` & `i386`);
  - `vm-run-proc-self-rlimit-prctl-inotify` (`#697`, `/proc/self/{maps,status,stat,fd,exe,cmdline}`, `prlimit64`, `prctl`, `inotify`, `flock`/`fcntl` advisory locks across `x86-64` & `i386`);
  - `vm-run-x86-bitops-sse42-aes-crc` (`#698`, CPUID-gated `popcnt`/`lzcnt`/`BMI1`/`BMI2`, SSE4.2 `crc32`/`pcmpistri`/`pcmpestri`, `pclmulqdq`, NIST AES-128 keygen/enc/dec across `x86-64` & `i386`);
  - `vm-run-sqlite3-json-threads` (`#661`, real system `libsqlite3.so.0` + C++ STL/threads/filesystem/regex/chrono worker pool across `x86-64` & `i386`);
  - `vm-run-net-tcp-udp-unix-poll-shutdown` (`#706`, dual-arch non-blocking TCP `EINPROGRESS`/`SO_ERROR`/`TCP_NODELAY`/`TCP_CORK`, UDP `sendmmsg`/`recvmmsg`, `AF_UNIX` `SOCK_DGRAM` + abstract `SOCK_SEQPACKET` `SO_PEERCRED`/`SCM_RIGHTS`, `ppoll` `POLLRDHUP`/`POLLHUP` on `shutdown(SHUT_WR)`);
  - `vm-run-cxx-eh-tls-dlopen-mt` (`#707`, cross-thread C++ exceptions, `thread_local` dtor ordering, multi-threaded `dlopen`/`dlsym`/`dlclose` exceptions, deferred & async `pthread_cancel` cleanup across `x86-64` & `i386`).
- Merged **Step C2 + C3** (`FEX-wasm` `5b58659ec` + `fex-wasm-jit` `d3765d4`): epoch-guarded `thread_local WasmTailCache` (`Source/FEXWasm/TailCache.h`) in `FEXWasmResolveTailTarget`, `+16` `MarkUsed` score boost in `GeneratedCodeTransport.cpp`, and flat `#funcs` dispatch array in `GeneratedCodeArena.mjs` (3/3 host tests `Emitter`/`GuestNumaIoctl`/`TailCache` Passed; solo Node `--cpus 2` A/B on `gxx-cc1plus-tiny` `28.93s->28.49s` `-1.5%` wall & `py-stdlib` `39.32s->38.29s` `-2.6%` wall, `smc_trap` `rc=0`; rebuilt `runtime-128m` from `distro` `245ad41`) and verified three more dual-arch (`x86-64` + `i386`) suites `PASS` under `--cpus 2` Node & solo Chromium `153.0.8010.36` 2 consecutive fresh VM rounds (`observed ::vm-test::pass; machine.closed and both devices closed`, `PASS`, `Browser closed`):
  - `vm-run-fs-xattr-fallocate-sync-statfs` (`#714`, `setxattr`/`getxattr`/`listxattr`/`removexattr`, `fallocate`/`ftruncate`/`lseek(SEEK_DATA/SEEK_HOLE)`/`fsync`/`syncfs`, `statfs`/`utimensat`/`fchmodat`/`fchownat`);
  - `vm-run-x86-sse3-ssse3-sse41-rounding` (`#716`, SSE3/SSSE3/SSE4.1 `roundps`/`roundpd` 4 rounding modes, `dpps`/`dppd`, `blendvpd`/`pblendvb`/`ptest`/`phminposuw`/`pmulld`);
  - `vm-run-x86-avx2-fma-f16c-adx` (`#724`, CPUID/XGETBV-gated AVX2 256-bit shuffles/gathers/var-shifts, FMA3 single-rounding, F16C FP16 round-trip, `movbe`, and independent `adcx`/`adox` carry chains).
- Merged `@mntns-ioctl` `#725` (`FEX-wasm` `af86bf747` + `fex-wasm-jit` `7c221da`: `FEXWasmGuestKcmp64` `KCMP_EPOLL_TFD` marshaling + `ptrace` `#if !defined(ARCHITECTURE_wasm64)` gate; `4/4` host `ctest` Passed, rebuilt SDK `Bin/FEX`) and verified three more dual-arch (`x86-64` + `i386`) suites `PASS` under `--cpus 2` Node & solo Chromium `153.0.8010.36` 2 consecutive fresh VM rounds (`observed ::vm-test::pass; machine.closed and both devices closed`, `PASS`, `Browser closed`):
  - `vm-run-x86-x87-mmx-sse-cvt-denorm` (`#731`, MMX `emms`, SSE float/int conversions across 4 MXCSR rounding modes, integer indefinite, `DAZ`/`FTZ`, syscall MXCSR preservation);
  - `vm-run-dlopen-iconv-glob-nftw` (`#732a`, dynamic `dlopen`/`dladdr`/`dl_iterate_phdr`/`.fini_array`, `iconv_open`/`iconv` with `gconv` modules, `fnmatch`/`glob`/`nftw`);
  - `vm-run-posix-threads-tls-keys-once-rwlock` (`#732b`, `pthread_key_create` dtors, `pthread_once`, `pthread_barrier_wait`, `pthread_rwlock`, `pthread_cond_timedwait` `ETIMEDOUT` + broadcast, post-join `posix_spawn` into `i386`);
  - `vm-run-sigaltstack-ucontext-setcontext-longjmp` (`#740`, `sigaltstack` + `SA_ONSTACK` + `SS_AUTODISARM`, `getcontext`/`setcontext`/`makecontext`/`swapcontext`, nested-signal `sigsetjmp`/`siglongjmp` mask restoration);
  - `vm-run-kcmp-ptrace-hardening` (`#742`, `kcmp` `KCMP_VM`/`KCMP_FILES`/`KCMP_FILE`/`KCMP_EPOLL_TFD` + `EFAULT`/`ESRCH`/`EBADF`, `ptrace` `EPERM` safety without raw-pointer dereference, `landlock_create_ruleset`);
  - `vm-run-pty-termios-ioctl-epoll` (`#751`, `posix_openpt`/`grantpt`/`unlockpt`/`ptsname_r` + `devpts`, `tcgetattr`/`tcsetattr` canonical vs `cfmakeraw`, `TIOCSWINSZ`/`TIOCGWINSZ`/`FIONREAD`, `epoll_create1` `EPOLLET|EPOLLONESHOT` + `epoll_pwait`);
  - `vm-run-x86-atomic-cmpxchg-unaligned-rep` (`#752`, 2-thread `LOCK XADD`/`XCHG`/`BTS`/`BTR`/`BTC`/`CMPXCHG`/`CMPXCHG8B`/`CMPXCHG16B`, cross-page unaligned GPR + `movdqu`, `rep movsb`/`stosb`/`cmpsb`/`scasb` `DF=0`/`DF=1`, `bswap`/`cmovcc`/`setcc`/`shld`/`shrd` `CL=0`/masked).
- Merged **Step C1** (`FEX-wasm` `7930bf0cb` + `fex-wasm-jit` `4a6a324`): epoch-guarded single-thread `WasmMemoryPageCache` (`GuestMemoryCache.h`, `GuestAddressSpace.{h,cpp}`, `GuestMemory.{h,cpp}`, `ResetAfterFork` epoch/cache/`ActiveThreadCount=1` reset, `ThreadManager.{h,cpp}` active thread tracking); solo Node `--cpus 2` 2-round alternating A/B measured `py-stdlib` `39.39s -> 34.50s` (`-12.4%` wall, `-10.3%` user) and `gxx-cc1plus-tiny` `28.88s -> 27.45s` (`-5.0%` wall, `-5.9%` user), with `smc_trap`/`zlib_mt`/`ipc_file` gates `ok=True`, `rc=0`.
- Merged **`GuestMemoryLock`**, **`WasmX87Trig`**, **`GuestMiscSyscalls`**, **`X87ScaleState`**, **`EvalAtan` `FPATAN` special cases**, and **`X87PremExtractState`** (`FEX-wasm` `bffecd063` + `fex-wasm-jit` `6de91ee`; `10/10` host `ctest` Passed: `Emitter`, `GuestNumaIoctl`, `TailCache`, `GuestMemoryCache`, `GuestKcmp`, `GuestMemoryLock`, `GuestMiscSyscalls`, `X87Scale`, `X87PremExtract`, `X87Trig`; production SDK `Bin/FEX` rebuilt), and verified two more suites `PASS` under `--cpus 2` Node & solo Chromium `153.0.8010.36` 2 consecutive fresh VM rounds (`observed ::vm-test::pass; machine.closed and both devices closed`, `PASS`, `Browser closed`):
  - `vm-run-x86-fpu-trans-trig-log-exp-edge` (`#741`, dual-arch `x86-64` + `i386`: `fyl2x`, `fyl2xp1`, `f2xm1`, `fscale`, `fxtract`, `fpatan` `±0`/`±Inf`, `fptan`/`fsincos` large-angle `C2=1`, `fprem`/`fprem1`, `fnstenv`/`fldenv`);
  - `vm-run-real-python3-ctypes-sqlite-ssl` (`#783`, unmodified Ubuntu `/usr/bin/python3` `python3.12`: `sqlite3` in-memory + `/tmp` DB, `json`, `zlib`, `hashlib` SHA-256/SHA3-256, `re`, `decimal`, 2-thread `threading.Lock`, `ctypes` `CFUNCTYPE` runtime `libffi` closure callback).
- **2026-11-28 Convergence Batch (`FinalizeThread`, X87 Edge Hardening & Strictly Private GUI/GPU Phase 0–4 Foundation)**:
  - Landed `FEX-wasm` `b7b95ab01` (`FEXCore::Allocator::FinalizeThread()` calling `rpmalloc_thread_finalize()` under `#if defined(ARCHITECTURE_wasm64)`) + `fex-wasm-jit` `cd23afe` (`RunBorrowedChild` `InitializeThread`/`FinalizeThread` lifecycle fix resolving `#793` `GetWasmCodeManager` OOM after ~16 `posix_spawn`s), `X87BinaryEdgeState.h`, `X87CompareSqrtState.h`, `X87UnaryEdgeState.h`, and merged `X87IntegerEdgeState.h` (`SoftFloatInteger.cpp` / `SoftFloat.cpp::FEXWasmSoftFloatConvert` / `SoftFloatUnary.cpp::BCDStore` + `TestX87IntegerEdge`), rebuilding production SDK `Bin/FEX` cleanly (`9.5M`).
  - Verified `PASS` across 6 additional real-app & dual-arch suites under solo Node (`--cpus 2 --binfmt-misc`) AND host Chromium `153.0.8010.36` 2 consecutive fresh VM rounds (`Round 1`/`Round 2` `observed ::vm-test::pass; machine.closed and both devices closed`, `PASS`, `Browser closed`):
    - `vm-run-real-git-init-commit-diff-merge` (`#793`, unmodified Ubuntu `git` workflow);
    - `vm-run-real-perl5-regex-pack-io` (`#801`, unmodified Ubuntu `perl5`);
    - `vm-run-x86-x87-exc-precision-modes` (`#774`);
    - `vm-run-mlock-mempolicy-hardening` (`#775`);
    - `vm-run-zlib-deflate-crc-adler-mt` (`#759`);
    - `vm-run-elf-tls-reloc-ifunc-dlopen` (`#760`).
  - Added strictly private GUI/GPU schedule (`docs/gui-gpu-roadmap.md`, `docs/x11-rootless-plan.md`, kept strictly in `fex-wasm-jit` with zero pushes to public open-source repos) and Phase 0–4 host/browser foundations (`include/FEXWasm/{Display,Gpu,Wayland}BridgeABI.h`, `runtime/{private-display,private-gpu,private-wayland}/`, `ThunkLibs/{libSDL2,libEGL,libGL,libvulkan,libwayland-client,libX11}/`, opt-in `--enable-display`/`--enable-gpu` flags on `build-private-code-arena-runtime.py` & `serve-fex-browser.py`): host `ctest` **`20/20` Passed** and `node --test` **`9/9` Passed**.
- **2026-11-28 Phase 1/2 Live Browser GUI/GPU + JIT Flag Lowering + Real-App Batch (`fex-wasm-jit`, strictly private GUI/GPU)**:
  - Landed JIT 8/16-bit flag/branch lowering fixes (`Source/Interface/Core/JIT/{BranchOps,ConditionalFlagOps,FlagOps}.cpp`, `IRCompiler.h`, `TestConditionalFlagBranch.cpp`), deferred signal mask refinement (`SignalQueue.cpp`, `SignalSyscallDecision.h`, `SignalSyscall.h`, `TestSignalQueueDefer.cpp`), `TestSIMDControl.cpp`, and Phase 1 `Dispatcher.cpp` `TryHandleGuiBridgeSyscall` RIP+=2 advance + Phase 2 software-raster/WebGPU command-ring executor (`SoftwareRasterizer.js`, `VulkanWebGPUExecutor.js`, `GpuImports.js`, `DisplayImports.js`).
  - Made `ThunkLibs/{libSDL2,libGL,libEGL,libvulkan}` safe under `FEX_WASM_SOFTWARE_MAPPINGS=ON` via `FEXWasmReadThunkArguments`/`FEXWasmReadThunkString`/`FEXWasmReadThunkPointer`/`FEXWasmWriteThunkResult`, `calloc`-backed `HostBuf` (zero `libc++abi` RTTI/exception symbols), and `libSDL2_Guest.cpp` `pthread`/`calloc` guest-owned shadow `SDL_Surface` (zero `libstdc++.so.6` `NEEDED` dependency).
  - Verified host `ctest` **`24/24` Passed** (`0.95s`) and JS `node --test test/*.test.mjs` **`18/18` Passed** (`356.8ms`).
  - Verified live in headless Google Chrome `153.0.8010.36` (`--enable-display --enable-gpu`, `--cpus 2`, 2 rounds each + pixel readback):
    - Phase 1 `vm-run-gui-gpu-smoke`: `PASS`, `surface #1 destroyed (presents=2)`, `64x64` `nonZeroPixels=4096`, `distinctColors=4096`, `Browser closed` (pruned).
    - Phase 2 `#894` (`vm-run-sdl2-gl-vk-thunk-smoke`): `PASS`, `surface #1 destroyed (presents=2)`, `64x64` `nonZeroPixels=4096`, `distinctColors=4096`, `CONSOLE_PASS_COUNT=2`, `Browser closed` (pruned).
  - Verified 6 additional real Ubuntu x86-64 / MT VM suites under BOTH solo Node (`--cpus 2`) and Chrome `153.0.8010.36` (2 rounds `PASS`, pruned): `vm-run-real-cairo-pixman-png` (`#878`), `vm-run-openssl-tls13-loopback-mt` (`#766`), `vm-run-zstd-lzma-bz2-codec-mt` (`#767`), `vm-run-libffi-gmp-pcre2-jit-mt` (`#776`), `vm-run-real-python3-stdlib` (`#887`), `vm-run-real-git-workflow` (`#892`).
  - Documented the Hardware-First WebGPU/WebGL2 & zero-custom-shader-IR architecture decision in `docs/gui-gpu-roadmap.md` (§6).
- **2026-11-28 Phase 2.5 Hardware WebGL2 Draw + Phase 3 SPIR-V->WGSL + Shared EGL/GL Context (`fex-wasm-jit`, strictly private GUI/GPU)**:
  - Landed Phase 2.5 `OffscreenCanvas` hardware WebGPU/WebGL2 dual routing (`runtime/private-gpu/{GpuImports,VulkanWebGPUExecutor}.{js,d.ts}`, `scripts/build-private-code-arena-runtime.py`, `test/fex-browser-runner.html`) and Phase 3 SPIR-V binary -> WGSL translator (`runtime/private-gpu/SpirvToWgsl.{js,d.ts}`, `test/spirv-wgsl.test.mjs` `4/4` real `glslangValidator -V` tests).
  - Fixed `libEGL-host.so` <-> `libGL-host.so` shared `GpuContextState` isolation under `RTLD_LOCAL`: exported `fex_gl_shared_*` C entrypoints from `ThunkLibs/libGL/libGL_Host.cpp`, resolved `libGL-host.so` dynamically via `dlopen`/`dlsym` in `ThunkLibs/libEGL/EGLBridgeRuntime.cpp` under `#if defined(__wasm__)` (preserving native host `TestGpuCommandRing`), and removed duplicate `GLBridgeRuntime.cpp` linkage from `ThunkLibs/libEGL/CMakeLists.txt`.
  - Verified: host `ctest` **`24/24` Passed** (`0.95s`); JS `node --test test/*.test.mjs` **`24/24` Passed** (`262ms`); live headless Google Chrome `153.0.8010.36` (`--enable-display --enable-gpu --cpus 2`, `test/fixtures/egl-gl-hw-draw-guest.c`) 2-round **`PASS`** (`CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `#gpu-status: "gpu=webgl2:WebKit WebGL presents=4 (128x128)"`, `128x128` `nonZeroPixels=16384`, `distinctColors=5203`, corner `[13,26,64,255]`, center `[128,127,204,255]`, `Browser closed`, `.cpio` pruned).
  - Public `HighCWu/distro` dual-arch CI (`codex/mmap-initialized-backing`): `sched-affinity-priority` (`46100230556`), `sendfile-runtime` (`46117703613`), and `openat2-resolve-runtime` (`46117945840`) all completed `success`.
- **2026-11-28 Phase 3 Live Chrome 153 Hardware NVIDIA Lovelace WebGPU Vulkan Draw + `libGL`/`libSDL2` Expansion + `FEXServer` ThinLTO Fix + `#792` Verified (`fex-wasm-jit`, strictly private GUI/GPU)**:
  - **Phase 3 Hardware WebGPU Vulkan Draw (`vulkan-webgpu-hw-draw-guest.c`)**:
    - Added guest shadow `vkMapMemory`/`vkFlushMappedMemoryRanges`/`vkUnmapMemory` + host `fex_vkUploadMappedRange` (`ThunkLibs/libvulkan/*`, `pthread_mutex_t` + `calloc`, zero `libstdc++.so.6` `NEEDED`) and real `glslangValidator -V` `#version 450` `gl_VertexIndex` RGB gradient triangle VS + FS + CS guest test.
    - Fixed `SpirvToWgsl.js` (`u32 @builtin(vertex_index)` + `i32(...)` cast + local variable deduplication), `VulkanWebGPUExecutor.js` (lazy `ensureEncoder()` + `flushEncoder()`, swapchain canvas resize/configure, `VK_QUEUE_PRESENT` flush), `GpuImports.js`, and `build-private-code-arena-runtime.py` (`{ forceFallbackAdapter: true }` + bounded `prewarmGpuReady` / `start_after_gpu_prewarm` Worker gate so `prewarmedGpuDevice` settles before synchronous Wasm execution).
    - Verified in live headless Google Chrome `153.0.8010.36` (`--enable-unsafe-webgpu --enable-features=Vulkan --use-angle=vulkan --ignore-gpu-blocklist --enable-display --enable-gpu --cpus 2`): 2-round **`PASS`** (`CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `#gpu-status: "gpu=webgpu:lovelace+WebKit WebGL presents=4 (128x128)"`, `128x128` `nonZeroPixels=16384`, `distinctColors=2889`, corner `[0,0,0,255]`, center `[126,63,66,255]`, `Browser closed`, `.cpio` pruned).
  - **Phase 2.5+ `libGL` & `libSDL2` Expansion**: Added `0x020..0x02B` GL opcodes (`GpuBridgeABI.h`), 17 `gl*` uniform/state/VAO/query thunks (`ThunkLibs/libGL/*`), and 6 `SDL_GL_*` thunks wired via `fex_gl_shared_*` (`ThunkLibs/libSDL2/*`), built cleanly under wasm64 `HostLibs_64` and x86-64 zero-`libstdc++` guest SOs.
  - **`FEXServer` ThinLTO Link Fix & `#792` Verified**: Decoupled `TryHandleWasmFlattenedSignalReturn` from `libFEXCore.a(Dispatcher.cpp.o)` to `libLinuxEmulation.a(SignalDelivery.cpp)` via `Source/FEXWasm/FlattenedSignal.h` so both `FEX` and `FEXServer` link cleanly under ThinLTO (`FEX` retains real HLE handler). Re-ran `#792` (`vm-run-real-sqlite3-jq-gawk-pipeline`) in solo Node `--cpus 2`: **`::vm-test::pass` (`NODE_792_EXIT=0`, `.cpio` pruned)**.
  - Verified host `ctest` **`24/24` Passed** (`0.12s`) and JS `node --test test/*.test.mjs` **`26/26` Passed** (`522.3ms`).
  - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): landed and verified host `gcc` + CI `process-group-session-runtime` (`46128200329` `success`), `waitid-stopped-continued-runtime` (`46128388977` `success`), `symlink-readlink-realpath-runtime` (`46128660886`), plus `posix-spawn-cloexec-sigmask-runtime` (`46130068831` `success`) & `fcntl-dupfd-cloexec-flags-runtime` (`46130073331` `success`).
- **2026-11-28 Phase 2.5+ GL3 Textured Cube + `naga-wasm` + Phase 3 ClearColor + Phase 4 Wayland Live Chrome 153 (`fex-wasm-jit`, strictly private GUI/GPU)**:
  - **Phase 2.5+ 3D Rotating Textured Cube (`sdl2-gl3-cube-guest`)**: Extended `GpuBridgeABI.h` (`REGISTER_UNIFORM = 0x02C`), `GLBridgeRuntime.cpp` + `GpuImports.js` (`0x020..0x02C` state/VAO/texture/uniform WebGL2 execution) -> live Chrome `153.0.8010.36` (`--use-gl=angle --use-angle=swiftshader --enable-webgl --enable-unsafe-swiftshader --ignore-gpu-blocklist --enable-display --enable-gpu --cpus 2`) 2-round **`PASS`** (`CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `#gpu-status: "gpu=webgl2:WebKit WebGL presents=6 (256x256)"`, `256x256` `nonZeroPixels=65536`, `distinctColors=3`, `corner4_4=[20,31,56,255]`, `center=[240,245,255,255]`, `Browser closed`, `.cpio` pruned).
  - **Phase 3 `naga-wasm` (`naga v30.0.2`) & Vulkan `0x10D` `clearColor` Fix**: Added `tools/naga-spv-wgsl/{Cargo.toml,build.sh,src/lib.rs}` + `runtime/private-gpu/NagaSpirvBridge.{js,d.ts}` (`4/4` JS tests Passed against real `naga_spv_wgsl.wasm`), aligned `VulkanWebGPUExecutor.js` (`0x10D` 40B `clear_r/g/b/a` + `0x116..0x118`), and re-verified `vulkan-webgpu-hw-draw-guest` in Chrome `153.0.8010.36` NVIDIA Lovelace WebGPU: 2-round **`PASS`** (`CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `#gpu-status: "gpu=webgpu:lovelace+WebKit WebGL presents=4 (128x128)"`, `128x128` `nonZeroPixels=16384`, `distinctColors=2889`, `corner4_4=[13,25,64,255]`, `center=[126,63,66,255]`, `Browser closed`, `.cpio` pruned).
  - **Phase 4 Live Browser Wayland Client (`wayland-shm-draw-guest`)**: Added host/guest `libwayland-client` thunk targets (`ThunkLibs/libwayland-client/*`, shadow `wl_shm_pool` buffer, `LOAD_LIB(libwayland-client)` fix in `libwayland-client_Guest.cpp`) + `test/fixtures/wayland-shm-draw-guest.c`; verified in Chrome `153.0.8010.36` (`--enable-display --enable-gpu --cpus 2`): 2-round **`PASS`** (`CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `#display-status: "surface #1 destroyed (presents=4)"`, `128x128` `nonZeroPixels=16384`, `distinctColors=16384`, `px0_0=[48,0,48,255]`, `px20_4=[88,72,208,255]`, `Browser closed`, `.cpio` pruned).
  - Re-verified host `ctest` **`24/24` Passed** (`10.71s`) and JS `node --test test/*.test.mjs` **`31/31` Passed** (`1.70s`).
  - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): landed `nixfmt` fix `ad82986` (`linux-wasm-builder` `7b54677`) for `ftruncate-truncate-append-runtime` (`46133388345` `success`) & `sigwaitinfo-sigqueue-rt-runtime` (`46133396284` `success`).
- **2026-11-28 Phase 3 Full Vulkan 3D Cube (`naga-wasm` Runtime) + Phase 4 Live X11 Client + DOM Mouse/Key Interactive Loopback (`fex-wasm-jit`, strictly private GUI/GPU)**:
  - **Phase 3 `naga-wasm` Browser Wiring & Vulkan 3D Cube (`vulkan-3d-cube-guest`)**: Wired `NagaSpirvBridge` (`--naga-wasm` on `serve-fex-browser.py`, `/naga_spv_wgsl.wasm` pre-fetch in `worker.ts`, `shaderCompiler` telemetry) and extended locked Vulkan 3D ABI (`VulkanBridgeABI.h` `0x10A` 40B, `0x10B` 40B, `0x10F` 24B, `0x119` 24B, `0x11A` 32B, `VkDescriptorPool`/`VkDescriptorSet`/`VkPipelineVertexInputStateCreateInfo`/`VkPipelineDepthStencilStateCreateInfo`/`vkCmdBindIndexBuffer`/`vkCmdDrawIndexed`, lazy `depth24plus` swapchain depth attachment); verified 3 rotating frames (`256x256`) in Chrome `153.0.8010.36` NVIDIA Lovelace WebGPU: 2-round **`PASS`** (`CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `#gpu-status: "gpu=webgpu:lovelace+WebKit WebGL presents=6 fps=0.5 (256x256)"`, `nonZeroPixels=65536`, `distinctColors=2`, `corner4_4=[20,31,56,255]`, `center=[255,229,25,255]`, `Browser closed`, `.cpio` pruned).
  - **Phase 4 Live Browser X11 Client (`x11-draw-guest`)**: Added wasm64 host & zero-`libstdc++` x86-64 guest targets (`LOAD_LIB(libX11)`, `HostLibs_64/libX11-host.so`, `libX11.so.6`) in `ThunkLibs/libX11/*`; verified in Chrome `153.0.8010.36` (`--enable-display --enable-gpu --cpus 2`): 2-round **`PASS`** (`CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `#display-status: "surface #1 destroyed (presents=6)"`, `128x128` `nonZeroPixels=16384`, `distinctColors=16384`, `px0_0=[48,0,48,255]`, `px20_4=[88,72,208,255]`, `Browser closed`, `.cpio` pruned).
  - **Phase 0/1 Live DOM Mouse+Key Loopback (`sdl2-input-interactive-guest`)**: Fixed canvas coordinate scaling, per-round `activeInputRing` rebind, and `fps=...` telemetry in `test/fex-browser-runner.html` + bounded `SDL_Delay` in `SDL2BridgeRuntime.cpp`; injected real Playwright `page.mouse.click` + `page.keyboard.press("KeyA")` across both rounds in Chrome `153.0.8010.36` -> 2-round **`PASS`** (`injectedRounds=2`, `beforeColors=[[16,32,128,255],[16,32,128,255]]`, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `#display-status: "surface #1 destroyed (presents=4)"`, reactive `corner4_4=[32,200,64,255]` + `center=[255,208,32,255]`, `Browser closed`, `.cpio` pruned).
  - Re-verified host `ctest` **`24/24` Passed** and JS `node --test test/*.test.mjs` **`32/32` Passed** (`727.9ms`).
  - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): landed `unix-scm-rights-runtime` and `pty-termios-winsize-runtime` (`90d73ce` / `linux-wasm-builder` `1efb9bc`) and dispatched both dual-arch CI workflows.

  - **Unmodified Ubuntu `/usr/bin/es2gears_x11` (WebGL2 SwiftShader + X11/EGL/GLESv2) & Expanded 75-Export `libvulkan` Regression (`2026-11-28`, on top of `bc6098c2`)**:
    - Expanded `fex_gpu_v1` + guest/host thunks across GL/GLESv2/EGL (`0x02D` `BIND_ATTRIB_LOCATION`, `0x02E` `ENABLE_VERTEX_ATTRIB`, `GLESv2-guest` -> `libGLESv2.so.2`, `glGetShaderiv`/`glGetProgramiv`/`glGet{Shader,Program}InfoLog`, `eglBindAPI`/`eglCreatePixmapSurface`/`eglGetConfigAttrib`/`eglQueryString` -> `38/38` `gl*`/`egl*` imports of `/usr/bin/es2gears_x11` defined with zero `libstdc++.so.6` `NEEDED`), X11 (`XGetVisualInfo`/`XCreateColormap`/`XCreateWindow`/`XSetStandardProperties`/`XSetNormalHints`/`XFree`/`XDestroyWindow`/`XLookupString`, guest-side `GuestDisplayWrapper` matching x86-64 Xlib `Display`/`Screen` macro offsets `0xe0`/`0xe4`/`0xe8` and `0x10` for `DefaultRootWindow(dpy)`, plus `WaylandBridgeRuntime.cpp` `fex_wl_display_dispatch` calling `fex::wl::PollDisplayEvents` so `Escape` events are polled on `__wasm__` -> `13/13` `X*` imports defined with `NEEDED: [libc.so.6]`), `GpuImports.js` (`normalizeGlslTo300Es` `out vec4 fex_FragColor;` placement and `CREATE_BUFFER`/`CREATE_TEXTURE_2D` re-bind preservation), and 75-export `libvulkan` (`vkGetInstanceProcAddr`/`vkGetDeviceProcAddr` static lookup tables, WSI/query/image/sampler/viewport/fence thunks, zero `libstdc++.so.6`).
    - Verified host `ctest`: **`24/24` Passed** (`1.18 sec` after final C++ edit); `NAGA_SPV_WGSL_WASM=.swarm-tmp/naga_spv_wgsl.wasm node --test test/*.test.mjs`: **`34/34` Passed** (`653.17 ms`).
    - Verified **unmodified `/usr/bin/es2gears_x11`** running live in headless Chrome `153.0.8010.36` (`--use-gl=angle --use-angle=swiftshader --enable-webgl --enable-unsafe-swiftshader`) with `Escape` exit across 2 rounds: **`FINAL_RESULT=PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1_METRICS` (`300x300`, `presents=64`, `fps=550.9`, `nonZero=29130`, `distinctColors=256`, `samplePixel=[193,24,0,255]`), `ROUND_2_METRICS` (`300x300`, `presents=165`, `fps=588.1`, `nonZero=29136`, `distinctColors=256`, `samplePixel=[193,24,0,255]`), `FINAL_GPU_STATUS: "gpu=webgl2:WebKit WebGL presents=194 fps=594.6 (300x300)"`, `Browser closed`, `.cpio` pruned.
    - Verified `vulkan-3d-cube-guest` regression against expanded 75-export `libvulkan` in Chrome `153.0.8010.36` NVIDIA Lovelace WebGPU (`--enable-unsafe-webgpu --enable-features=Vulkan --use-angle=vulkan`) + `/naga_spv_wgsl.wasm`: **`PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `gpu=webgpu:lovelace+WebKit WebGL presents=6 fps=133.8 (256x256)`, `nonZero=65536`, `distinctColors=2`, `corner4_4=[20,31,56,255]`, `center=[255,229,25,255]`, `Browser closed`, `.cpio` pruned.
    - Verified `HighCWu/distro` (`codex/mmap-initialized-backing`) CI runs: `46133388345`, `46133396284`, `46135744528`, `46135751003`, and `46137727182` (`eventfd-signalfd-epoll-runtime`) all **`success`**.
  - **Unmodified Ubuntu `/usr/bin/vkcube` (Lovelace WebGPU + `/naga_spv_wgsl.wasm`), GL/SDL2/X11 Expansion & `/usr/bin/es2gears_x11` Regression (`2026-11-28`, on top of `b7b34a3`)**:
    - **Vulkan 1.x ABI + `vkcube` Bringup (`ThunkLibs/libvulkan/*`, `NagaSpirvBridge.js`, `VulkanWebGPUExecutor.js`, `test/fixtures/linux-fex-launch.c`)**:
      - Added locked Vulkan opcodes `0x11B..0x11F` (`CREATE_SAMPLER`, `COPY_BUFFER_TO_IMAGE`, `SET_VIEWPORT`, `SET_SCISSOR`, `UPLOAD_IMAGE_STAGING`), `FEX_GPU_VK_BIND_GROUP_FLAG_COMBINED_IMAGE_SAMPLER = 1u` (`0x10A` splitting combined `OpTypeSampledImage` binding `B` into `texture_2d` `@binding(B)` + `sampler` `@binding(B+16)` in `splitCombinedImageSamplers`), 101 `vk*` exports (`vkGetInstanceProcAddr`/`vkGetDeviceProcAddr`), and exact Vulkan 1.x `sizeof`/`offsetof` alignment across all 73 `Vk*` structs (including `VkPhysicalDeviceProperties` 824B + limits, `VkSwapchainCreateInfoKHR` 104B, `VkBufferCreateInfo` 56B, `VkPipelineDepthStencilStateCreateInfo` 104B, `VkGraphicsPipelineCreateInfo` 144B, `VkComputePipelineCreateInfo` 96B; `73/73` verified against `/usr/include/vulkan/vulkan.h`), plus `HOST_COHERENT` guest shadow-map flushing on `vkQueueSubmit`, default `DISPLAY=:0` in `linux-fex-launch.c`, and 2 MiB Vulkan staging slab + `VK_CREATE_IMAGE`/`VK_CREATE_SAMPLER`/`VK_CMD_COPY_BUFFER_TO_IMAGE`/`VK_UPLOAD_IMAGE_STAGING` packet decoder fixes + `less-equal` depth compare.
      - Verified **unmodified `/usr/bin/vkcube --wsi xlib --c 5 --width 256 --height 256`** running live across 2 automatic rounds in headless Chrome `153.0.8010.36` NVIDIA Lovelace WebGPU + `/naga_spv_wgsl.wasm` (`--enable-unsafe-webgpu --enable-features=Vulkan --use-angle=vulkan --enable-display --enable-gpu --cpus 2`): **`FINAL_RESULT=PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL presents=10 fps=147.8 (256x256)"`, `256x256` `nonZero=65536`, **`distinctColors=1429`**, `corner4_4=[51,51,51,255]`, `center=[128,128,128,255]`, `Browser closed`, `.cpio` pruned.
    - **Phase 1/2/4 GL/X11/SDL2 Thunk Expansion & `/usr/bin/es2gears_x11` Regression**:
      - Added GL opcodes `0x02F..0x035` (`GEN_FRAMEBUFFERS`, `BIND_FRAMEBUFFER`, `FRAMEBUFFER_TEXTURE_2D`, `TEX_SUB_IMAGE_STAGING`, `DELETE_RESOURCE`, `CULL_FRONT_FACE`, `UNIFORM_1F_2F_3F`) across `GpuBridgeABI.h`/`ThunkLibs/libGL/*`/`GpuImports.js`, X11 `XInitThreads`/`XInternAtom`/`XSetWMProtocols`/`XChangeProperty`/`XResizeWindow`, and 13 Phase 1 SDL2 texture/input/Vulkan-surface thunks.
      - Verified **unmodified `/usr/bin/es2gears_x11`** 2-round `Escape`-exit regression in headless Chrome `153.0.8010.36` (`--use-gl=angle --use-angle=vulkan --enable-features=Vulkan --enable-webgl --ignore-gpu-blocklist`): **`FINAL_RESULT=PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1` (`gpu=webgpu:lovelace+WebKit WebGL presents=11 fps=286.0 (300x300)`, `nonZero=28630`, `distinctColors=398`, `samplePixel=[44,44,218,255]`), `ROUND_2` (`presents=49 fps=280.9 (300x300)`, `nonZero=28563`, `distinctColors=392`), `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL presents=67 fps=327.3 (300x300)"`, `Browser closed`, `.cpio` pruned.
    - Verified host `ctest`: **`24/24` Passed** (`0.84s`); JS `node --test test/*.test.mjs`: **`37/37` Passed** (`575.69ms`).
    - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): landed dual-arch `madvise-msync-mlock-runtime` (`8129765`, NOMMU `MAP_PRIVATE` + `ENOSYS`-safe `msync` fix `6f5a315`, host test `PASS`) and verified CI run `46145450733` (`madvise-msync-mlock-runtime-check-both`) **`success`**.
  - **Unmodified Ubuntu `/usr/bin/vkcube --wsi wayland`, `/usr/bin/glxgears` (GL 1.x + GLX) & Vulkan Phase 3+ Complete (`2026-11-29`, on top of `78a6831`)**:
    - **Wayland Wire Protocol + `libwayland-egl.so.1` (`ThunkLibs/libwayland-client/*`, `test/fixtures/linux-fex-launch.c`)**:
      - Exported all 21 standard `wl_display_*`/`wl_proxy_*` C APIs and 22 `wl_*_interface` structs with `GuestWlProxy` opcode dispatch (`wl_display`, `wl_registry` bind+roundtrip, `wl_compositor`, `wl_surface` frame callbacks/commit, `xdg_wm_base`, `xdg_surface`/`xdg_toplevel` configure emission, `wl_seat`/`wl_keyboard` key forwarding, `wl_shm`), added guest-only `libwayland-egl.so.1` (zero `libstdc++.so.6`), and defaulted `WAYLAND_DISPLAY=wayland-0` + `XDG_RUNTIME_DIR=/tmp` alongside `DISPLAY=:0` in `linux-fex-launch.c`.
      - Verified **unmodified `/usr/bin/vkcube --wsi wayland --c 5 --width 256 --height 256`** running live across 2 rounds in headless Chrome `153.0.8010.36` NVIDIA Lovelace WebGPU + `/naga_spv_wgsl.wasm`: **`FINAL_RESULT=PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=10 fps=682.6 (256x256)"`, `256x256` `nonZero=65536`, **`distinctColors=1429`**, `corner4_4=[51,51,51,255]`, `center=[128,128,128,255]`, `Browser closed`, `.cpio` pruned.
    - **GL 1.x Fixed-Function + GLX + X11 Keysym/Geometry & Unmodified `/usr/bin/glxgears` (`ThunkLibs/libGL/*`, `ThunkLibs/libX11/*`)**:
      - Added GL 1.x matrix stacks (`GL_MODELVIEW`/`GL_PROJECTION`), `glLightfv`/`glMaterialfv`/`glShadeModel`/`glDrawBuffer`, display lists (`glGenLists`/`glNewList`/`glEndList`/`glCallList`/`glDeleteLists`), immediate-mode quad/strip/polygon triangulation -> internal GLSL ES 3.00 lighting shader, and 8 `glX*` entry points (`glXChooseVisual` 64-byte `XVisualInfo`, `glXCreateContext`/`glXMakeCurrent`/`glXSwapBuffers`, zero `libstdc++.so.6`), plus `XLookupKeysym` (`XK_Escape`/arrows/ASCII) & `XParseGeometry` in `ThunkLibs/libX11` (`16/16` `glxgears` `X*` imports).
      - Verified **unmodified `/usr/bin/glxgears`** running live across 2 rounds with `Escape` exit in headless Chrome `153.0.8010.36` (`--use-gl=angle --use-angle=vulkan --enable-features=Vulkan --enable-webgl --ignore-gpu-blocklist`): **`FINAL_RESULT=PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1` (`presents=14 fps=868.4`, `nonZero=27743`, `distinctColors=414`, `samplePixel=[25,25,125,255]`), `ROUND_2` (`presents=143 fps=1748.4`, `nonZero=27049`, `distinctColors=409`), `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL shader=builtin presents=206 fps=1382.9 (300x300)"`, `Browser closed`, `.cpio` pruned.
    - **Vulkan Push Constants (`0x120`) + Pipeline Flags + `IndexedDB` WGSL Cache**:
      - Added `VK_CMD_PUSH_CONSTANTS` (`0x120`), blend/topology/frontFace pipeline flags on `0x10B`, `attribMask` bit 3/4, `createIndexedDbWgslCache` in `NagaSpirvBridge.js`, and `{ willReadFrequently: true }` + `shader=` telemetry in `test/fex-browser-runner.html`.
    - Verified host `ctest`: **`24/24` Passed** (`0.87s`); JS `node --test test/*.test.mjs`: **`39/39` Passed** (`658.28ms`).
    - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): landed dual-arch `clock-getres-priority-runtime` (`1192e12`, host + wasm64 compile `PASS`), dispatched CI run `46209949061` (`clock-getres-priority-runtime-check-both`).
  - **Unmodified Ubuntu `/usr/bin/es2gears_wayland` (Lovelace WebGPU + `libdecor-0`) & `/usr/bin/vkgears` (Lovelace WebGPU + `naga_spv_wgsl.wasm`) (`2026-11-29`, on top of `a8e10d3`)**:
    - **Wayland `libdecor-0` + EGL + Input Forwarding (`ThunkLibs/libwayland-client/*`, `ThunkLibs/libEGL/*`, `scripts/build-private-code-arena-runtime.py`, `test/fex-browser-runner.html`)**:
      - Added zero-`libstdc++.so.6` `libdecor-0.so.0` guest shim (`libdecor-0_Guest.cpp`, `libdecor-0-guest.map`, verified zero `libstdc++.so.6` across all 7 guest `.so`s), pointer-aligned `EGLDisplay` + `EGL_NO_DISPLAY` client extensions, `wl_display_dispatch` registry roundtrip seeding, `wl_display_get_fd` pipe wake byte, `keymap_pending` XKB keymap deferral, `fex_disp_poll_events(0, ...)` for non-`wl_shm` GPU clients, non-blocking `wl_display_dispatch_pending` `Escape` polling, and `sharedInputRing` forwarding in `gpu_backend_info`.
      - Verified **unmodified `/usr/bin/es2gears_wayland`** running live across 2 rounds with `Escape` exit in Chrome `153.0.8010.36` (`--use-gl=angle --use-angle=vulkan --enable-features=Vulkan --enable-webgl --ignore-gpu-blocklist`): **`FINAL_RESULT: PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1` (`gpu=webgpu:lovelace+WebKit WebGL shader=builtin presents=10 fps=110.2 (300x300)`, `nonZero=28176`, `distinctColors=391`, `samplePixel=[44,44,218,255]`), `ROUND_2` (`presents=39 fps=133.6 (300x300)`, `nonZero=29195`, `distinctColors=402`, `samplePixel=[44,44,218,255]`), `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL shader=builtin presents=53 fps=185.2 (300x300)"`, `Browser closed`, `.cpio` deleted.
    - **Vulkan `vkgears` Bringup (`ThunkLibs/libvulkan/*`, `NagaSpirvBridge.js`, `VulkanWebGPUExecutor.js`)**:
      - Added `vkCmdPushConstants` (`0x120`) + `vkCmdUpdateBuffer` (`0x105`) command-buffer deferred staging patch recording (`VkCommandBuffer_T::DeferredStagingPatch`) and `fex_vkQueueSubmit` re-staging, `vkGetDeviceQueue2`, `fex_vkCmdBindVertexBuffers` multi-binding loop, `0x10B` pipeline flags `0x10`/`0x20` for 2-binding interleaved (`stride=24`) vertex inputs, `VkDeviceMemory_T::bound_buffers` + `has_written_data` post-unmap `vkBindBufferMemory` staging upload (with `vkDestroyBuffer`/`vkFreeMemory` cleanup), and `lowerPushConstantsWgsl` (`@group(1) @binding(0) var<uniform>`) + `createIndexedDbWgslCache` wiring.
      - Verified **unmodified `/usr/bin/vkgears`** running live across 2 rounds with `Escape` exit in Chrome `153.0.8010.36` NVIDIA Lovelace WebGPU (`--enable-unsafe-webgpu --enable-features=Vulkan --use-gl=angle --use-angle=vulkan --enable-webgl --ignore-gpu-blocklist`) + `--naga-wasm`: **`FINAL_RESULT: PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1` (`gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=13 fps=214.0 (300x300)`, `nonZero=25571`, `distinctColors=311`, `samplePixel=[7,7,218,255]`), `ROUND_2` (`presents=47 fps=182.6 (300x300)`, `nonZero=25557`, `distinctColors=319`, `samplePixel=[7,7,220,255]`), `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=66 fps=290.1 (300x300)"`, `Browser closed`, `.cpio` deleted.
    - Verified final host `ctest`: **`24/24` Passed** (`0.75 sec`); JS `node --test test/*.test.mjs`: **`42/42` Passed** (`829.01 ms`).
    - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): fast-forwarded local `sources/distro` to `2e1b870` (`distro/timerfd-nanosleep-runtime` dual-arch test); verified CI runs `46209949061` (`1192e12`) and `46211313751` (`2e1b870`) both **`success`**.
  - **Vulkan Generality (`0x121..0x123`/Offscreen/DynamicUBO), IndexedDB Main-Thread WGSL Persistence, `fex_audio_v1`, WebGL2 Scanout, Unmodified `/usr/bin/es2tri` (X11+EGL+GLESv2) & Expanded `libSDL2` (`2026-11-29`, Wave 2)**:
    - **Vulkan & WGSL Cache Generality (`ThunkLibs/libvulkan/*`, `runtime/private-gpu/{VulkanWebGPUExecutor,NagaSpirvBridge}.{js,d.ts}`, `scripts/build-private-code-arena-runtime.py`)**:
      - Added locked Vulkan opcodes `0x121` (`COPY_BUFFER`), `0x122` (`COPY_IMAGE`), `0x123` (generic `SET_VERTEX_LAYOUT` replacing hardcoded stride heuristics), `0x10D` `FEX_GPU_VK_RENDER_PASS_FLAG_OFFSCREEN` (`VkFramebuffer_T::color_image_id`), `0x10F` dynamic uniform buffer offsets, `COPY_SRC` usage flags, and `createIndexedDbWgslCache` `size()`/`flush()` plus synchronous `worker.ts` -> main-thread `index.ts` `wgsl_cache_put` forwarding so compiled WGSL survives worker exit (`fex-wgsl-cache-v1`).
      - Re-verified **unmodified `/usr/bin/vkgears`** in headless Chrome `153.0.8010.36` NVIDIA Lovelace WebGPU (`--naga-wasm`): **`FINAL_RESULT: PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1` (`presents=36 fps=227.5 (300x300)`, `nonZero=25612`, `distinctColors=312`), `ROUND_2` (`presents=100 fps=151.8`, `nonZero=25609`, `distinctColors=300`, hydrated `cache=indexeddb(2)`), `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL presents=138 fps=308.4 (300x300)"`, `IDB_PERSISTED_COUNT_AFTER_PAGE1=2`; Page 2 same-origin reload immediately logged `cache=indexeddb(2)` in `RELOAD_GPU_HISTORY` (`nonZero=25545`, `distinctColors=321`, `RELOAD_PAGE_ERRORS=[]`, `.cpio` deleted).
    - **Client-Side Vertex Arrays, EGL Query & X11 Expose + Unmodified `/usr/bin/es2tri` (`ThunkLibs/libEGL/*`, `ThunkLibs/libGL/*`, `ThunkLibs/libX11/*`, `runtime/private-gpu/GpuImports.js`)**:
      - Added `fex_eglQuerySurface` (`EGL_WIDTH`/`EGL_HEIGHT`/`EGL_CONFIG_ID`/`EGL_RENDER_BUFFER`) & `fex_eglQueryContext` (`EGL_CONTEXT_CLIENT_TYPE`/`EGL_CONTEXT_CLIENT_VERSION`/`EGL_CONFIG_ID`/`EGL_RENDER_BUFFER`), initial `X11_Expose` emission on `fex_XMapWindow`, `GLBridgeRuntime.cpp` `StageClientVertexArrays` + `SetClientArrayReader` for `bound_array_buffer == 0` client pointers (`0x80000000u + index` synthetic VBO upload at draw time), safe WebGL2 `LINK_PROGRAM` re-link tracking, and canvas pre-draw `clearRect`. Verified `es2tri missing: []` and ZERO `libstdc++.so.6` across all 9 guest `.so`s.
      - Verified **unmodified `/usr/bin/es2tri`** (X11 + EGL + GLESv2) live across 2 rounds with `ArrowLeft` + `Escape` exit in headless Chrome `153.0.8010.36` (`--use-gl=angle --use-angle=vulkan --enable-features=Vulkan --enable-webgl --ignore-gpu-blocklist`): **`FINAL_RESULT: PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1_INIT` (`presents=1`, `300x300`, `nonZero=11250`, `distinctColors=2000`, `sampleChromatic=[2,0,252,255]`), `ROUND_1` (`presents=2 fps=13.9`, `nonZero=11250`, `distinctColors=2000`), `ROUND_2` (`presents=4 fps=16.8`, `nonZero=11250`, `distinctColors=2000`), `.cpio` deleted.
    - **Phase 0 GPU Display Scanout + `fex_audio_v1` + Expanded `libSDL2` (`runtime/private-display/GpuDisplayPresenter.{js,d.ts}`, `include/FEXWasm/AudioBridgeABI.h`, `runtime/private-audio/AudioImports.{js,d.ts}`, `ThunkLibs/libSDL2/*`, `test/fex-browser-runner.html`)**:
      - Landed WebGL2 textured quad `GpuDisplayPresenter`, `fex_audio_v1` shared-memory PCM ring bridge (`stream_{open,write_notify,pause,close}`), and 30+ real-app/queued-audio APIs in `ThunkLibs/libSDL2` (`nanosleep` `SDL_Delay`, zero soft-float `fp128` symbols).
      - Verified live in headless Chrome `153.0.8010.36` (`--enable-display`, no `--enable-gpu`, 2 rounds) with an x86-64 `libSDL2-2.0.so.0` 2D/Surface/Texture/Audio/Input probe (`SDL2_SCANOUT_AUDIO_PASS`): **`FINAL_RESULT: PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `DISPLAY_HISTORY` `surface #1: 320x240 (presents=1..10, fps=127.6) scanout=webgl2`, `LAST_PRESENTED_SNAPSHOT` `nonZero=76796`, `distinctColors=2000`, `sampleChromatic=[18,36,72,255]`, `.cpio` deleted.
    - Verified final host `ctest`: **`24/24` Passed**; JS `node --test test/*.test.mjs`: **`45/45` Passed**.
    - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): landed `distro/sigprocmask-sigsuspend-runtime` dual-arch test (`99da7df`, fast-forwarded local `sources/distro`); verified CI run `46221316268` (`sigprocmask-sigsuspend-runtime-check-both`) **`success`**.
  - **WebAudio `AudioWorklet` + `MultiWindowCompositor`, Client EBO + GL Instancing/Mipmaps, Vulkan `STORAGE_BUFFER` + `LOAD_OP_LOAD`, Wayland Subsurfaces/Clipboard & Phase 5 Wine Roadmap (`2026-11-29`, Wave 3 on top of `acf6aaf`)**:
    - **WebAudio & Multi-Window Display (`runtime/private-audio/{AudioImports,WebAudioPlayer}.{js,d.ts}`, `runtime/private-display/MultiWindowCompositor.{js,d.ts}`, `scripts/build-private-code-arena-runtime.py`, `test/fex-browser-runner.html`)**:
      - Landed real browser `WebAudioPlayer` (`AudioWorklet` + wraparound `FexAudioRingHeader` S16LE/F32LE/S32LE -> `Float32Array` conversion, pause/close notifications) and `MultiWindowCompositor` (`#multi-windows`, handle focus/titles/`readPixels(handle)`), wired `worker.ts` -> `index.ts` `audio_pcm`/`audio_pause`/`audio_close` forwarding and `__fexAudioStats()` / `__fexMultiWindowInfo()` / `__fexReadDisplayPixels(handle)` test hooks.
      - Added 17 missing Wave 3 exports (`SDL_RenderFillRect`, `SDL_RenderFillRects`, `SDL_UpdateYUVTexture`, `SDL_MixAudioFormat`, `SDL_CreateThread`/`SDL_WaitThread`, `SDL_CreateMutex`/`SDL_Cond*`, `SDL_getenv`/`SDL_setenv`) to `ThunkLibs/libSDL2/libSDL2-guest.map`, wired `FexAudioRingHeader` + YUV/FillRect + guest pthread/callback pump in `ThunkLibs/libSDL2/{SDL2BridgeRuntime,libSDL2_Guest}.cpp`.
      - Verified **Check B (SDL2 real `fex_audio_v1` -> `WebAudioPlayer` + `MultiWindowCompositor` `scanout=webgl2` + `SDL_RenderFillRect` + `SDL_UpdateYUVTexture` + `SDL_MixAudioFormat`)** live across 2 rounds in headless Chrome `153.0.8010.36` (`--enable-display` without `--enable-gpu`, `--autoplay-policy=no-user-gesture-required`): **`FINAL_RESULT: PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1_LIVE` (`surface #2: 160x120 (presents=2, fps=88.3, windows=2) scanout=webgl2`, `audio=audioworklet streams=1 chunks=1 frames=2048 rms=0.345`, `mwInfo.maxCount=2`, window `1` & window `2` both `nonZero=19200`, `distinctColors=4`), `ROUND_2_LIVE` (`presents=26, fps=130.1, windows=2 scanout=webgl2`, `chunks=13 frames=26624 rms=0.345`), `FINAL_AUDIO_STATUS: "audio=audioworklet streams=0 chunks=24 frames=49152 rms=0.345"`, `.cpio` deleted.
    - **Desktop GL (`eglgears_wayland`) + Vulkan `STORAGE_BUFFER` / `LOAD_OP_LOAD` + Wayland Subsurfaces (`ThunkLibs/libGL/*`, `ThunkLibs/libvulkan/*`, `ThunkLibs/libwayland-client/*`, `runtime/private-gpu/{GpuImports,VulkanWebGPUExecutor}.js`, `runtime/private-display/WaylandCompositor.{js,d.ts}`)**:
      - Added `GpuBridgeABI.h` `0x036..0x039` (instancing `glDrawArraysInstanced`/`glDrawElementsInstanced` + mipmaps `glGenerateMipmap`/`glTexParameterf`), `libGL` client EBO staging (`0x80000100u`), Vulkan `FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_BUFFER` (`4u`), `FEX_GPU_VK_RENDER_PASS_FLAG_LOAD_COLOR` (`2u`), packed `mipLevels`/`samples` in `0x106`, `Compute->Render` in one `VK_QUEUE_SUBMIT`, and `wl_subcompositor`/`wl_subsurface`/`wl_data_device*` (`libwayland-client_interface.cpp` `opaque_type` additions).
      - Verified **Check A (unmodified `/usr/bin/eglgears_wayland`)** live across 2 rounds with `Escape` exit in headless Chrome `153.0.8010.36` NVIDIA Lovelace (`--enable-unsafe-webgpu --enable-features=Vulkan --use-gl=angle --use-angle=vulkan --enable-webgl --ignore-gpu-blocklist`, `/usr/share/X11/xkb` staged, `expected_stdout="EGL_VERSION = 1.5\n"`): **`FINAL_RESULT: PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1` (`presents=22 fps=482.6 (300x300)`, `nonZero=25603`, `distinctColors=405`, `samplePixel=[36,36,178,255]`), `ROUND_2` (`presents=65 fps=110.2 (300x300)`, `nonZero=25591`, `distinctColors=405`), `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL shader=builtin presents=81 fps=176.4 (300x300)"`, `.cpio` deleted.
      - Verified **Check C (Vulkan Compute -> Graphics `STORAGE_BUFFER` + `LOAD_OP_LOAD` probe with `--naga-wasm`)** live across 2 rounds in headless Chrome `153.0.8010.36` NVIDIA Lovelace WebGPU: **`FINAL_RESULT: PASS`**, `CONSOLE_PASS_COUNT=2`, `PAGE_ERRORS=[]`, `ROUND_1` (`gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=2 fps=11.7 (256x256)`, `blueBg=49336`, `greenTri=8100`, `redTri=8100`), `ROUND_2` (`presents=12 fps=8.7 (256x256)`, `blueBg=49336`, `greenTri=8100`, `redTri=8100`), `FINAL_GPU_STATUS: "gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=20 fps=9.7 (256x256)"`, `.cpio` deleted.
    - **Phase 5 Wine Schedule & Strict LGPL-2.1 Boundary (`docs/gui-gpu-roadmap.md`)**:
      - Scheduled Phase 5 (Windows / Wine ecosystem readiness) and documented the 4-layer LGPL-2.1 isolation boundary: L1 closed-source `fex-wasm-jit` implements Soft-MMU lazy `PROT_NONE` zero-backing reservation + `mprotect` split/commit + demand-zero, multi-thread-safe `WasmMemoryPageCache`, `fs`/`gs` TEB + `SIGSEGV`/`ucontext_t` SEH + `futex`/`eventfd` readiness, and standard public-ABI C-library thunks (zero Wine headers/source/linking); L2 public `linux-wasm` distro / standalone OSS repo hosts native wasm64 `wineserver` over Unix socket IPC; L3 replaceable x86_64 Wine New WoW64 + zlib DXVK guest rootfs.
    - **Final Host/JS Tests & Public `HighCWu/distro` CI**:
      - After pruning Wave 3 temp worktrees/branches and asserting `CPIO_COUNT=0`: host `ctest` **`24/24` Passed** (`0.99 sec`); JS `node --test test/*.test.mjs` (`NAGA_SPV_WGSL_WASM`) **`50/50` Passed** (`517.76 ms`).
      - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): fast-forwarded local `sources/distro` to `f6bb7a7` (`distro/pthread-mutex-cond-rwlock-runtime` dual-arch test); verified CI run `46228576663` **`completed` / `success`**; strict `git grep` + `git status` public/private separation audit **`CLEAN`** across all 4 public/upstream repos.
- **Wave 4 (2026-11-29)**: Wine Phase 5 Soft-MMU + Multi-Thread Soft-TLB + Vulkan MRT/Blit/Multi-Set/DynamicRendering + Wayland `prepare_read`/Popup + Chrome 153 Hardware Verification & `HighCWu/distro` `futex-eventfd-poll-runtime`:
  - **5 Parallel Resident Workers Merged**:
    - `@mntns-ioctl` (`deedd43`): `LazyUnbacked` in `Source/FEXWasm/GuestAddressSpace.h`, lazy zero-backing `PROT_NONE` reservation in `Source/Interface/HLE/AnonymousMapping.cpp`, `ProtectSnapshot` subrange split + on-demand zero-init `WasmGuestBacking` commit in `Source/Interface/HLE/GuestAddressSpace.cpp`, and `unittests/TestGuestAddressSpaceLazyReserve.cpp`.
    - `@code-cache` (`1c41bf6`): Upgraded `WasmMemoryPageCacheSize` `512` -> `1024`, added `WasmGuestMemoryRWSpinLock` + `WasmGuestMemoryReadGuard` in `Source/FEXWasm/GuestMemoryCache.h`, re-enabled multi-thread `thread_local WasmMemoryPageCache` in `Source/Interface/HLE/GuestMemory.cpp`, plus 4-reader+1-writer stress test in `unittests/TestGuestMemoryCache.cpp`.
    - `@x87-fwait` (`71fbd0f`): Added `FEX_GPU_VK_CMD_BLIT_IMAGE = 0x124` & `FEX_GPU_VK_CMD_BEGIN_RENDER_PASS_MRT = 0x125` (`ThunkLibs/libvulkan/VulkanBridgeABI.h`), multi-set `0..3` binding, up to 4-color+depth MRT framebuffers, `vkCmdBlitImage` & `VK_KHR_dynamic_rendering` in `VulkanBridgeRuntime.{h,cpp}` + `libvulkan_{Guest,Host,interface}.cpp`, plus `unittests/TestVulkanThunkBridge.cpp`.
    - `@remap-alias` (`93e996d`): Added `0x124` blit, `0x125` MRT render pass + multi-set `0..3` in `runtime/private-gpu/VulkanWebGPUExecutor.js` (plus post-merge fix to fragment output regex for attributed Naga parameters + `test/vulkan-executor.test.mjs`), and `wl_display_{prepare_read,read_events,cancel_read,dispatch_queue,dispatch_queue_pending}` + `xdg_positioner`/`xdg_popup` in `ThunkLibs/libwayland-client/*` (plus declaration-order fix in `libwayland-client_Guest.cpp`) & `runtime/private-wayland/WaylandCompositor.{js,d.ts}`.
  - **Sequential Solo Chrome `153.0.8010.36` Hardware Verification (`PASS`)**:
    - Check A (unmodified `/usr/bin/vkcube --wsi wayland --c 20`, `--naga-wasm`): `FINAL_RESULT: PASS`, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=241.3 (500x500)`, `CONSOLE_PASS_COUNT: 2`, `PAGE_ERRORS: []`.
    - Check B (unmodified `/usr/bin/glxgears`): `FINAL_RESULT: PASS`, `gpu=webgpu:lovelace+WebKit WebGL shader=builtin presents=218 fps=410.1 (300x300)`, `CONSOLE_PASS_COUNT: 2`, `PAGE_ERRORS: []`.
    - Check C (x86-64 guest 64 GiB lazy `PROT_NONE` @ `0x7ff000000000` + 256 MiB @ `0x140000000` + 64 KiB `mprotect(RW)` + 4-thread Soft-TLB + Vulkan Offscreen MRT `0x125` -> scaled `vkCmdBlitImage` `0x124` -> Multi-Set `0..1` swapchain draw, `--naga-wasm`): `FINAL_RESULT: PASS`, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=16 fps=8.1 (256x256)`, `blueBg=48832`, `greenTri=16704`, `CONSOLE_PASS_COUNT: 2`, `PAGE_ERRORS: []`.
  - **Tests, Public CI & Separation Audit**:
    - Host CTest (`25/25` passed, `1.04 sec`); Node tests (`51/51` passed, `1058.59 ms`); 9 guest thunk `.so` `libstdc++ check: CLEAN`.
    - Public `HighCWu/distro` (`codex/mmap-initialized-backing`): pushed `3a83188` (`distro/futex-eventfd-poll-runtime`), CI run `46232015955` **`completed` / `success`**, fast-forwarded local `sources/distro` to `3a83188`.
    - Pruned Wave 4 temp worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_COUNT=0`); strict separation audit **`CLEAN`** across all 4 public/upstream repos; all 5 resident swarm workers alive in `waiting`.
  - **2026-11-29 Wave 5 (Wine Soft-MMU Decommit + Vulkan DXVK Primitives + Clean-Room ALSA Thunk + Public `memfd`/`SCM_RIGHTS`/`epoll` Dual-Arch CI + Chrome 153 Hardware Check A/B/C)**:
    - **Code & Public CI**:
      - Wine Soft-MMU decommit reclaim (`@mntns-ioctl`, `a26f56c`): `GuestAdvice.cpp` (`MADV_DONTNEED`), `SoftwareMapRemap.cpp`, `GuestAddressSpace.cpp` (preserving `LazyUnbacked` in `PrepareCurrentOverlaysInternal`) + `GuestAddressSpaceLazyReserve` unit test.
      - Vulkan DXVK primitives (`@x87-fwait` `6db420c`, `@remap-alias` `0defe32`): `VulkanBridgeABI.h` opcodes `0x126..0x12A` (`DRAW_INDIRECT`, `DRAW_INDEXED_INDIRECT`, `DISPATCH_INDIRECT`, `SET_BLEND_CONSTANTS`, `SET_STENCIL_REFERENCE`), `FEX_GPU_VK_BIND_GROUP_FLAG_{SAMPLER_ONLY,SAMPLED_IMAGE_ONLY,STORAGE_IMAGE}`, Compute Push Constants (`pushConstantGroup`), `rgba8unorm` Storage Image (`STORAGE_BINDING`), Separate Sampler/SampledImage, `VK_KHR_timeline_semaphore` in `VulkanBridgeRuntime.{h,cpp}` & `VulkanWebGPUExecutor.js`.
      - Clean-room ALSA thunk (`@code-cache`, `9e06874`): `ThunkLibs/libasound/` (`libasound.so.2`, `@@ALSA_0.9` & `@@ALSA_0.9.0rc4` versioned symbols) bridged to `include/FEXWasm/AudioBridgeABI.h` (`fex_audio_v1`) + `AlsaThunkBridge` unit test.
      - Public `HighCWu/distro` `codex/mmap-initialized-backing` (`@public-ntfs`, `dbcc9ce` -> `59e589c`): `memfd-unix-scm-rights-epoll-runtime` switched `MAP_SHARED` `memfd` `mmap` probe to `pread`/`pwrite` + `fstat` for `CONFIG_MMU=n` (`EINVAL` fix); GitHub Actions run `46240873018` `conclusion="success"`.
      - Octopus-merged all 4 private branches cleanly into `fex-wasm-jit` (`codex/convergence-20261114`) at `1abdb73`; rebuilt `.swarm-tmp/gui-smoke-wasm64`, `.swarm-tmp/gui-smoke-runtime/kernel/dist/index.js`, `thunkgen`, and all 7 host+guest thunks (`libstdc++ check: CLEAN across 11 guest .so files`).
    - **Sequential Solo Chrome `153.0.8010.36` Hardware Lovelace WebGPU + WebAudio Verification**:
      - **Check A (`vkcube --wsi wayland --c 20`, `--naga-wasm`)**: **`PASS`** — `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=308.3 (500x500)`, `nonZero=250000`, `distinctColors=2000`, `PAGE_ERRORS=[]`.
      - **Check B (`glxgears` + `Escape`)**: Diagnosed initial X11 `headless: false` freeze to missing `--use-gl=angle --use-angle=vulkan --enable-webgl` causing WebGL2 `transferToImageBitmap()` GPU spin-lock; switching to headless Lovelace Vulkan ANGLE yielded **`PASS`** — `gpu=webgpu:lovelace+WebKit WebGL shader=builtin presents=219 fps=1493.3 (300x300)`, `nonZero=25560`/`25555`, `PAGE_ERRORS=[]`.
      - **Check C (`wave5probe`, `--naga-wasm`)**: **`PASS`** — 64 GiB `PROT_NONE` @ `0x7ff000000000` + `SEGV_ACCERR` `mprotect(RW)` store retry + `MADV_DONTNEED` reclaim, Compute Push Constants + `rgba8unorm` Storage Image + Separate Sampler/SampledImage + `vkCmdDrawIndirect` + Timeline Semaphore (`42..47`) -> `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=12 fps=313.1 (256x256)`, `greenPixels=65536`, `samplePixel=[25, 217, 64, 255]`, `dlopen("libasound.so.2")` -> `audio=audioworklet streams=0 chunks=2 frames=2048 rms=0.258`, `PAGE_ERRORS=[]`.
    - **Final Checks & Cleanup**: Host CTest `26/26` (`5.30 sec`), Node tests `52/52` (`1293.03 ms`), pruned Wave 5 temp worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_COUNT=0`), separation audit **`CLEAN`** (`linux-wasm-builder`, `sources/distro`, `sources/linux`; `FEX-wasm` working tree clean), 5 resident swarm workers alive in `waiting`.
  - **2026-11-29 Wave 6 (Browser Env Preflight Banner + DXVK Vulkan Formats/Views/`EXT_extended_dynamic_state` + Xwayland Wayland/libdecor Closure + Wine SEH `ucontext_t`/TEB + Public `flock`/`fcntl`/`rlimit` Dual-Arch CI)**:
    - **Browser Preflight & Diagnostics (`f9a1d2c`)**:
      - Added `runtime/private-display/BrowserEnvCheck.{js,d.ts}`, `test/browser-env-check.test.mjs`, `/env-check.js` in `serve-fex-browser.py`, and `#env-diagnostics` banner + `gpu_backend_info` re-evaluation in `test/fex-browser-runner.html`; verified across 3 real Chrome 153 flag sets (`default`, `vulkan_without_angle`, `vulkan_with_angle`) catching missing WebGPU, Chrome 153 SwiftShader WebGPU (`isFallbackAdapter: false`), SwiftShader WebGL2, and `linux_vulkan_angle_mismatch`.
    - **Swarm & Bug Fix (`80e74a0` octopus + `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES` `1000044003u` fix)**:
      - DXVK Vulkan formats/views/dynamic state (`@x87-fwait` `82d7d46`, `@remap-alias` `19e90a2`): `0x12B` (`VK_CREATE_IMAGE_EXT` 1D/2D/3D/Array/Cube), `0x12C` (`VK_CREATE_IMAGE_VIEW_EXT`), `0x12D` (`VK_EXT_extended_dynamic_state` cull/frontFace/topology/depth/stencil), `vkGetPhysicalDeviceFeatures2{,KHR}` (`Vulkan12Features`, `DynamicRenderingFeatures`, `TimelineSemaphoreFeatures`, `ExtendedDynamicStateFeaturesEXT`), `vkGetPhysicalDeviceFormatProperties{,2}`, and `vkFormatToWebGpu` across DXVK core color/depth/BC formats. Real Chrome 153 probe caught and fixed `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES` in `ThunkLibs/libvulkan/VulkanBridgeRuntime.h` (`1000044002u` -> `1000044003u`).
      - Xwayland Wayland/libdecor closure (`@code-cache` `5da6e95`): added `wl_array_*`, `wl_log_set_handler_client`, `wl_proxy_{set,get}_tag`, `wl_output` v3 / `wl_subcompositor` / `wl_data_device_manager`, `wl_region` (`create_region`), `wl_seat::get_touch`, and `libdecor_frame_set_{min,max}_content_size`; `Xwayland wl/xdg/libdecor imports: 48, missing: []`; `libstdc++ check: CLEAN across 11 guest .so files`.
      - Wine SEH `ucontext_t` + TEB audit (`@mntns-ioctl` `9c17270`): verified `SignalFault.cpp` / `SignalDelivery.cpp` (`REG_CR2`, `REG_ERR`, `rt_sigreturn` register recovery, `fs_cached`/`gs_cached` preservation; zero `FEX-wasm` edits) + `unittests/TestWineSehContext.cpp`.
      - Public `HighCWu/distro` `codex/mmap-initialized-backing` (`@public-ntfs` `09b2974`): dual-arch `flock-fcntl-lock-rlimit-runtime` using `posix_spawn` for `CONFIG_MMU=n`; CI run `46249200316` **`completed` / `success`** (`headSha=09b2974eda08def5bc19d7e92f3d297a3c682491`); local `sources/distro` fast-forwarded to `09b2974`.
    - **Sequential Solo Chrome `153.0.8010.36` Hardware Verification**:
      - **Check A (`vkcube --wsi wayland --c 20`, `--naga-wasm`)**: **`PASS`** — `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=396.7 (500x500)`, `nonZero=250000`, `distinctColors=2000`, `FINAL_ENV_REPORT={"severity": "ok", "warnings": [], "errors": []}`, `PAGE_ERRORS=[]`.
      - **Check B1 (`glxgears` + `Escape`, headless Lovelace Vulkan ANGLE)**: **`PASS`** — `gpu=webgpu:lovelace+WebKit WebGL shader=builtin presents=194 fps=1107.5 (300x300)`, `nonZero=25563`/`25568`, `PAGE_ERRORS=[]`.
      - **Check B2 (`/usr/bin/Xwayland :0 -noreset -ac` probe)**: All 48 Wayland/`libdecor` symbols linked cleanly; identified exact next prerequisite in `libGL.so.1` (`undefined symbol: glConvolutionParameterfv`).
      - **Check C (`wave6probe`, `--naga-wasm`)**: **`PASS`** — `ARCH_SET_GS` TEB (`0x1122334455667788`) + `SIGSEGV` (`REG_CR2`, `REG_ERR & 2`) + `rt_sigreturn` `REG_RIP`/`REG_RAX` (`0x5E400042`) redirect + TEB intact, `vkGetPhysicalDeviceFeatures2` (`dr=1`, `ts=1`, `eds=1`), `vkGetPhysicalDeviceFormatProperties` (`RGBA16F`/`D32_SFLOAT`/`BC7`), `0x12B` 2D-Array image + `0x12C` layer-1 `VkImageView` + `0x12D` `vkCmdSetCullModeEXT`/`vkCmdSetFrontFaceEXT`/`vkCmdSetPrimitiveTopologyEXT` -> `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=12 fps=526.9 (256x256)`, `cyanPixels=65536`, `samplePixel=[25, 229, 204, 255]`, `FINAL_ENV_REPORT={"severity": "ok", "warnings": []}`, `PAGE_ERRORS=[]`.
    - **Final Checks & Cleanup**: Host CTest **`27/27`** (`1.11 sec`), Node tests **`60/60`** (`1120.68 ms`), pruned Wave 6 temp worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_COUNT=0`), separation audit **`CLEAN`** (`linux-wasm-builder`, `sources/distro`, `sources/linux`; `FEX-wasm` clean working tree), all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 7 (`fex-wasm-jit` octopus `02c3f66` + `libvulkan_interface.cpp` fix; `HighCWu/distro` `a83c974`) — Legacy GL 310/310 Closure, Vulkan Descriptor Templates & Copy2/Blit2/Unaligned Upload, OPFS Block Device, Chrome 153 Hardware Verification & Xwayland XKB Root-Cause Pinning**:
  - **Worker Commits & Rebuilds**:
    - `@code-cache` (`947183d`): Added `ThunkLibs/libGL/libGL_LegacyStubs_Guest.cpp` (284 lines) and updated `ThunkLibs/libGL/CMakeLists.txt` (`-fno-exceptions -fno-rtti`); verified ZERO `libstdc++.so.6` across 11 guest `.so` files and closed `310/310` `/usr/bin/Xwayland` `gl*`/`glX*` imports (`missing: []`, alongside `48/48` `wl`/`xdg`/`libdecor` imports).
    - `@x87-fwait` (`062c3dd` + `ThunkLibs/libvulkan/libvulkan_interface.cpp` `VkDescriptorUpdateTemplate_T` opaque_type fix): Added `FEX_GPU_VK_COPY_FLAG_BLOCK_COMPRESSED = 1u` in `VulkanBridgeABI.h`, format-accurate `bytes_per_row`/`slice_bytes`/`mip_level`/`array_layer` in `fex_vkCmdCopyBufferToImage` (`0x11C`), `vkCreateDescriptorUpdateTemplate{,KHR}`, `vkDestroyDescriptorUpdateTemplate{,KHR}`, `vkUpdateDescriptorSetWithTemplate{,KHR}`, `vkCmdCopyBufferToImage2{,KHR}`, `vkCmdCopyBuffer2{,KHR}`, and `vkCmdBlitImage2{,KHR}` in `VulkanBridgeRuntime.{h,cpp}` + `libvulkan_{interface,Host,Guest}.cpp` + `TestVulkanThunkBridge.cpp`.
    - `@remap-alias` (`becc5bc`): Added `state.imageMeta`, `state.bufferShadow` (`<= 64 MiB` on `0x105`), `0x11C` `mipLevel`/`arrayLayer`/compressed block-row math + encoder-flushed `device.queue.writeTexture` fallback when `rawBpr % 256 !== 0`, and `0x11F` mip/layer/compressed support in `VulkanWebGPUExecutor.js` + `test/vulkan-executor.test.mjs`.
    - `@mntns-ioctl` (`973ddda`): Added `runtime/private-display/OpfsBlockDevice.{js,d.ts}`, added `"OpfsBlockDevice"` to `DISP_SOURCES` in `scripts/build-private-code-arena-runtime.py`, wired optional `?disk=opfs`, `?pointerLock=1`, and `globalThis.__fexClipboard` in `test/fex-browser-runner.html` + `test/opfs-block-device.test.mjs`.
    - `@public-ntfs` (`a83c974` on `HighCWu/distro` `codex/mmap-initialized-backing`): Added dual-arch `distro/inotify-poll-fs-events-runtime/{package.nix,runtime-test.sh,runtime.c}` + `distro/default.nix`; passed host `gcc` (`INOTIFY_POLL_FS_EVENTS_ALL_OK`) and `bwrap` `wasm-linux-dlopen-cc` (`INOTIFY_ALL_OK`); CI run [`46252279445`](https://github.com/HighCWu/distro/actions/runs/46252279445) (`in_progress` at wrap-up).
  - **Chrome `153.0.8010.36` Hardware Lovelace WebGPU Verification**:
    - Check A (`/usr/bin/vkcube --wsi wayland --c 20`, `--naga-wasm`): **`FINAL_RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=494.0 (500x500)`, `nonZero=250000`, `distinctColors=2000`, `FINAL_ENV_REPORT: {"severity": "ok", "warnings": []}`, `PAGE_ERRORS: []`.
    - Check B1 (`/usr/bin/glxgears` + `Escape`): **`FINAL_RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=builtin presents=222 fps=1233.5 (300x300)`, `PAGE_ERRORS: []`.
    - Check B2 / B2b (`/usr/bin/Xwayland :0 -noreset -ac` + `/usr/bin/xeyes`, keeping distro `libX11.so.6`): **`XW_RESULT: PASS`** (`/tmp/.X11-unix/X0` socket created, `xeyes` ran cleanly against real `libX11.so.6`, `XW_PAGE_ERRORS: []`); `-rootless` stderr probe pinned the remaining Xwayland startup issue (`Xwayland glamor: GBM backend (default) is not available` -> `sw` fallback OK -> `XKB: Failed to compile keymap` / `Fatal server error: Failed to activate virtual core keyboard: 2`).
    - Check C (`wave7probe`, `--naga-wasm`: `vkCreateDescriptorUpdateTemplate` + `vkUpdateDescriptorSetWithTemplate` + `16x16` 2D-Array `0x12B` Layer-1 view `0x12C` + unaligned `vkCmdCopyBufferToImage2` `0x11C` -> `bufferShadow` `writeTexture`): **`FINAL_RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=12 fps=462.7 (256x256)`, `magentaPixels=65536`, bit-exact `samplePixel=[230, 38, 204, 255]`, `PAGE_ERRORS: []`.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`0.18 sec`), Node tests **`63/63`** (`506.65 ms`, `0` fail), pruned Wave 7 private worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_COUNT=0`), separation audit **`CLEAN`** (`linux-wasm-builder`, `sources/distro`, `sources/linux`; `FEX-wasm` clean working tree), all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 8 (`fex-wasm-jit` octopus `5f85ae4` + `libvulkan_interface.cpp` union fix; `HighCWu/distro` `5d6ba8d`) — Phase 4 M1 (`Xwayland` + `/usr/bin/xeyes` Live Rendering), OPFS `virtio-blk` `ext4` Cross-Reboot Persistence, DXVK Vulkan `0x12E..0x134` & Public `eventfd`+`epoll` CI**:
  - **Worker Commits & Rebuilds**:
    - `@code-cache` (`ad38fa4`): Added `wl_shm::format` (`ARGB8888`/`XRGB8888`), `WL_SHM_FORMAT_XRGB8888` opaque alpha `0xFF` forcing in `libwayland-client_Guest.cpp` & `WaylandBridgeRuntime.cpp`, `640x480` `xdg_toplevel` configure fallback, `wl_pointer::enter`+`frame()`, `wl_keyboard::enter`+`modifiers()`, and `TestWaylandThunkBridge.cpp` test.
    - `@x87-fwait` (`2e5a6e6` + `VkClearValue`/`VkClearColorValue` `assume_compatible_data_layout` in `ThunkLibs/libvulkan/libvulkan_interface.cpp`): Added `VulkanBridgeABI.h` `0x12E..0x134` (`COPY_IMAGE_TO_BUFFER`, `CLEAR_COLOR_IMAGE`, `CLEAR_DEPTH_STENCIL_IMAGE`, `CLEAR_ATTACHMENTS`, `RESOLVE_IMAGE`, `SET_DEPTH_BIAS`, `QUERY_OP`), advertised & populated `VK_KHR_synchronization2`, `VK_KHR_create_renderpass2`, `VK_KHR_maintenance2`, `VK_EXT_vertex_attribute_divisor`, `VK_EXT_depth_clip_enable`, `VK_EXT_custom_border_color`, `VK_EXT_robustness2`, implemented `vkCmdPipelineBarrier2{,KHR}`, `vkQueueSubmit2{,KHR}`, `vk*RenderPass2{,KHR}`, `vkCmdCopyImageToBuffer{,2,2KHR}`, `vkCmdClear{Color,DepthStencil}Image`, `vkCmdClearAttachments`, `vkCmdResolveImage{,2,2KHR}`, `vkCmdSetDepthBias`, and `vk*QueryPool*`/`vkCmdWriteTimestamp*`/`vkGetQueryPoolResults`, plus `TestVulkanThunkBridge.cpp` tests.
    - `@remap-alias` (`93d1a8f`): Implemented WebGPU opcodes `0x12E..0x134` (`copyTextureToBuffer` with reusable 256B-aligned scratch readback, color/depth/attachment clear passes, MSAA `resolveTarget` + sample-count decoding in `0x12B`, `depthStencil` depthBias, and `queryPools` with `timestamp-query` feature guard) in `VulkanWebGPUExecutor.js` + `test/vulkan-executor.test.mjs` (`17/17`).
    - `@mntns-ioctl` (`c1722a6`): Added `writeZeroes` & `reset` to `OpfsBlockDevice.{js,d.ts}`, fixed `diskMode === "opfs"` `flush`/`close`/`writeZeroes` promises + `opfsName`/`opfsReset`/`__fexOpfsStats` in `test/fex-browser-runner.html`, added `--opfs-ext4`/`--opfs-name`/`--opfs-reset` in `scripts/serve-fex-browser.py`, and updated `test/opfs-block-device.test.mjs` (`3/3`).
    - `@public-ntfs` (`5d6ba8d` on `HighCWu/distro` `codex/mmap-initialized-backing`): Added dual-arch `distro/eventfd-epoll-ipc-runtime/{package.nix,runtime-test.sh,runtime.c}` + `distro/default.nix`; passed host `gcc` (`EVENTFD_EPOLL_IPC_ALL_OK`) & `bwrap` `wasm-linux-dlopen-cc` (`EFD_IPC_ALL_OK`); CI run [`46256368466`](https://github.com/HighCWu/distro/actions/runs/46256368466) completed **`success`** (Wave 7 CI `46252279445` also `success`; local `sources/distro` fast-forwarded to `5d6ba8d`).
  - **Runtime & Thunk Rebuilds**: Rebuilt `.swarm-tmp/gui-smoke-runtime` (`--enable-display --enable-gpu --enable-audio`), native `thunkgen`, and all 7 host+guest thunks (`libstdc++ check: CLEAN across 11 guest .so files`, `Xwayland 48/48 wl/xdg/libdecor + 310/310 gl/glX`, `missing: []`).
  - **Chrome `153.0.8010.36` Hardware Verification**:
    - Check 1 — **Phase 4 M1 (`Xwayland :0 -displayfd ... -geometry 640x480 -xkbdir /usr/share/X11/xkb` + `/usr/bin/xeyes`, keeping distro `libX11.so.6` & adding `/bin/dash` as `/bin/sh` + writable `/usr/share/X11/xkb/compiled` & `/var/lib/xkb`)**: **`FINAL_RESULT: PASS`**, `LIVE_SNAP_1` & `FINAL_CANVAS`: `{"w": 640, "h": 480, "nonZero": 307200, "distinctColors": 2000}`, `FINAL_DISP: surface #1 destroyed (presents=2)`, `scanout=webgl2`, `PAGE_ERRORS: []`.
    - Check 2 — **OPFS `virtio-blk` `ext4` Persistence (`?cpus=2&opfsName=wave8-persist.img&opfsReset=1&disk=opfs`)**: **`OPFS_RESULT: PASS`**, Round 1 (`seededFromInitial=true, reads=8, writes=9, flushes=6, bytesWritten=36864`) -> Round 2 (`seededFromInitial=false, reads=7, writes=4, flushes=4, bytesRead=87040`), both rounds printed `::vm-test::pass; machine.closed and all 3 devices closed (opfs disk)`, `OPFS_PAGE_ERRORS: []`.
    - Check 3 — **`wave8probe` (`--naga-wasm`: `RenderPass2`, `PipelineBarrier2`, `ClearColorImage`, `CopyImageToBuffer`, `SetDepthBias`, `QueryPool`/`WriteTimestamp`/`GetQueryPoolResults`)**: **`FINAL_RESULT: PASS`**, `ROUND_1`: `523.3 fps`, `ROUND_2`: `381.8 fps` (`gpu=webgpu:lovelace+WebKit WebGL shader=naga`), `greenPixels=65536`, bit-exact `samplePixel=[51, 204, 102, 255]`, `FINAL_ENV_REPORT: {"severity": "ok", "warnings": []}`, `PAGE_ERRORS: []`.
    - Check 4 — **Regression (`/usr/bin/vkcube --wsi wayland --c 20`, `--naga-wasm`)**: **`FINAL_RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=290.2 (640x480)`, `nonZero=307200`, `distinctColors=2000`, `envReport: {"severity": "ok", "warnings": []}`, `PAGE_ERRORS: []`.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`1.39 sec`), Node tests **`65/65`** (`1203.38 ms`, `0` fail), pruned Wave 8 temp worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_COUNT=0`), separation audit **`CLEAN`** (`linux-wasm-builder`, `sources/distro`, `sources/linux`; `FEX-wasm` clean working tree), all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 9 (`fex-wasm-jit` octopus `9dd4d80` + `VkPhysicalDeviceVulkan12Features` ABI index fix; `HighCWu/distro` `d7df955`) — 2 GiB Paged LRU OPFS Block Cache, `xterm` + Evdev Keyboard, `libasound` Live Chrome Audio, `wl_data_device` Clipboard Foundation, Vulkan 1.1/1.2 + `resolveQuerySet` & GTK4 `zenity` Diagnostic**:
  - `@mntns-ioctl` (`5606024`): Upgraded `OpfsBlockDevice.{js,d.ts}` to paged LRU block cache (`pageSize=65536`, `maxCachedBytes=32*1024*1024`, up to `2 GiB`, `seedChunkReader`), raised `bundle_manifest.py` `MAX_DISK_BYTES` to `2 GiB`, added HTTP `Range` (`206`) streaming in `serve-fex-browser.py`, and added `DOM_CODE_TO_EVDEV` keymapper + chunked OPFS seeding in `test/fex-browser-runner.html` (`test/opfs-block-device.test.mjs` `5/5`).
  - `@code-cache` (`a412cca`): Expanded `SendMinimalXkbKeymap` to full US QWERTY evdev XKB keymap, updated `ForwardKeyboardKey` + `wl_keyboard::modifiers`, added wake-pipe drain/re-arm hygiene, and implemented `wl_data_device`/`wl_data_source`/`wl_data_offer` UTF-8 clipboard in `libwayland-client_Guest.cpp` & `WaylandBridgeRuntime.{h,cpp}` (`WaylandThunkBridge` `1/1`).
  - `@x87-fwait` (`2239cb1` + `VkPhysicalDeviceVulkan12Features` field index fix in `VulkanBridgeRuntime.cpp` & `TestVulkanThunkBridge.cpp`): Added Vulkan 1.1/1.2 entrypoints (`vkGetPhysicalDeviceProperties2{,KHR}`, `Features2{,KHR}`, `MemoryProperties2{,KHR}`, `QueueFamilyProperties2{,KHR}`, `FormatProperties2{,KHR}`, `ImageFormatProperties2{,KHR}`, `GetBufferMemoryRequirements2{,KHR}`, `GetImageMemoryRequirements2{,KHR}`, `BindBufferMemory2{,KHR}`, `BindImageMemory2{,KHR}`, `GetDescriptorSetLayoutSupport{,KHR}`, `TrimCommandPool{,KHR}`) and aligned `VkPhysicalDeviceVulkan12Features` indices to `/usr/include/vulkan/vulkan_core.h` (`descriptorIndexing=9`, `scalarBlockLayout=31`, `imagelessFramebuffer=32`, `uniformBufferStandardLayout=33`, `separateDepthStencilLayouts=35`, `hostQueryReset=36`, `timelineSemaphore=37`, `bufferDeviceAddress=38`).
  - `@remap-alias` (`65ba621`): Added `encoder.resolveQuerySet` in `0x134` `QUERY_OP` (`VulkanWebGPUExecutor.js`) and hardened `splitCombinedImageSamplers` (`NagaSpirvBridge.js`); `26/26` tests passed.
  - `@public-ntfs` (`d7df955` on `HighCWu/distro`): Added dual-arch `distro/futex-requeue-bitset-runtime/` + `distro/default.nix`; passed host `gcc` (`FUTEX_REQUEUE_BITSET_ALL_OK`) & `bwrap` `wasm-linux-dlopen-cc` (`WASM64_COMPILE_OK`); CI [`46260939163`](https://github.com/HighCWu/distro/actions/runs/46260939163) **`success`**; `sources/distro` fast-forwarded to `d7df955`.
  - **Chrome `153.0.8010.36` Hardware Verification**:
    - Check 1 (`Xwayland` + `/usr/bin/xterm` + keyboard): **`FINAL_RESULT: PASS`**, `640x480` (`nonZero=307200`, `distinctColors=2000`, `scanout=webgl2`, `surface #1 destroyed (presents=15)`), `PAGE_ERRORS: []`.
    - Check 2a (`libasound` 440Hz S16LE -> `WebAudioPlayer`): **`ALSA_RESULT: PASS`**, `audio=audioworklet streams=0 chunks=24 frames=49152 rms=0.347`, `PAGE_ERRORS: []`.
    - Check 2b (`/usr/bin/zenity --info` GTK4 probe): Pinned exact missing `libgtk-4.so.1` Vulkan imports (`vkCreateSamplerYcbcrConversion`, `vkDestroySamplerYcbcrConversion`, `vkGetFenceStatus`, `vkGetPhysicalDeviceExternalSemaphoreProperties`, `vkGetPipelineCacheData`, `vkMergePipelineCaches`, `vkResetDescriptorPool`) queued for Wave 10.
    - Check 3 (`128 MiB` Paged LRU OPFS `ext4` persistence): **`OPFS_128M_RESULT: PASS`**, Round 1 (`capacity=134217728, pageSize=65536, maxCachedBytes=33554432, cacheHits=24, cacheMisses=5`) -> Round 2 (`seededFromInitial=false, cacheHits=14, cacheMisses=5`), `PAGE_ERRORS: []`.
    - Check 4a (`wave9probe` Vulkan 1.2 + `resolveQuerySet` + combined-image-sampler, `--naga-wasm`): **`FINAL_RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=12 fps=511.0 (256x256)`, `cyanPixels=65536`, `samplePixel=[25, 178, 240, 255]`, `envReport={"severity": "ok", "warnings": []}`, `PAGE_ERRORS: []`.
    - Check 4b (Regression `/usr/bin/vkcube --wsi wayland --c 20`, `--naga-wasm`): **`FINAL_RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=219.7 (640x480)`, `nonZero=307200`, `distinctColors=2000`, `envReport={"severity": "ok", "warnings": []}`, `PAGE_ERRORS: []`.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`1.23 sec`), Node tests **`69/69`** (`1191.94 ms`, `0` fail), pruned Wave 9 temp worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_COUNT=0`), separation audit **`CLEAN`**, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 10 (`fex-wasm-jit` octopus `adff0ab`; `HighCWu/distro` `fc19c33`) — GTK4 7 Vulkan Symbols Closed, `fex_disp_v1` Clipboard Host Wiring, L3 Wine Rootfs Assembler + Phase 6 Benchmark Suite, & Stage A/B Diagnostic Probes**:
  - `@x87-fwait` (`9329c34`): Implemented & exported all 7 missing `libgtk-4.so.1` Vulkan entrypoints (`vkGetPipelineCacheData` 32B header/`VK_INCOMPLETE`, `vkMergePipelineCaches`, `vkGetFenceStatus`, `vkResetDescriptorPool`, `vkGetPhysicalDeviceExternalSemaphoreProperties{,KHR}`, `vkCreateSamplerYcbcrConversion{,KHR}`, `vkDestroySamplerYcbcrConversion{,KHR}`), plus Mesa Zink `pNext` structs & `vkGetPhysicalDeviceExternal{Buffer,Fence}Properties{,KHR}` (`VulkanThunkBridge` `1/1`, `GTK4_MISSING_VK: []`).
  - `@code-cache` (`35d040f`): Added `fex_disp_v1.clipboard_{set,get}` imports + `FexDispHostDispatch` hooks (`DisplayBridgeABI.h`, `DisplayBridgeHooks.h`, `SDL2BridgeRuntime.cpp`) and `WaylandBridgeRuntime.{h,cpp}` host clipboard sync + `wl_data_device` listener registration (`WaylandThunkBridge` & `DisplayBridgeABI` passed).
  - `@remap-alias` (`d4172e7`): Exported `createSharedClipboardBuffer`/`writeClipboardToSharedBuffer`/`readClipboardFromSharedBuffer` + `clipboard_{set,get}` in `DisplayImports.{js,d.ts}`, wired into `build-private-code-arena-runtime.py` and `test/fex-browser-runner.html` `__fexClipboard` (`test/display-imports.test.mjs` `5/5`).
  - `@mntns-ioctl` (`462d9cd`): Added L3 `scripts/assemble-wine-rootfs.py`, Phase 6 `scripts/bench-fex-wasm.mjs`, and `test/wine-rootfs-assembler.test.mjs` (`2/2`).
  - `@public-ntfs` (`fc19c33` on `HighCWu/distro`): Added dual-arch `distro/signalfd-timerfd-runtime/` (`SIGNALFD_TIMERFD_ALL_OK`, `WASM64_COMPILE_OK`); CI [`46263827679`](https://github.com/HighCWu/distro/actions/runs/46263827679) **`success`**; `sources/distro` fast-forwarded to `fc19c33`.
  - **Chrome `153.0.8010.36` Hardware Verification & Diagnostics**:
    - Check 1 (Clipboard `wl_data_device` probe): Identified timing issue in Playwright (`__fexClipboard.writeText` called before `display_init` arrived) and `fex_wl_clipboard_set_text` not yet exported in `libwayland-client-guest.map` (queued for Wave 11).
    - Check 2 (`/usr/bin/zenity --info` GTK4 probe): All 7 `libgtk-4.so.1` Vulkan imports resolved cleanly (`GTK4_MISSING_VK: []`); pinned next 5 missing `libwayland-client.so` imports (`wl_display_create_queue`, `wl_display_prepare_read_queue`, `wl_event_queue_destroy`, `wl_proxy_get_class`, `wl_proxy_set_queue`) queued for Wave 11.
    - Check 3 (Mesa Zink `es2_info` probe): `es2_info` exited 255 (`Error: couldn't open display :0`, X11-only binary); queued `es2gears_wayland` / `Xwayland` + `glxinfo` over Zink for Wave 11.
    - Check 4 (Wine 9.0 `1024 MiB` L3 `wine9.ext4` OPFS first boot): `assemble-wine-rootfs.py` assembled `1073741824`-byte `wine9.ext4` (`28` debs + all 7 host/guest thunks) and kernel attached `[vda] 2097152 512-byte logical blocks (1.07 GB/1.00 GiB)`; pinned `I/O error, dev vda, sector 0 op 0x1:(WRITE)` on `1 GiB` OPFS mount (queued for Wave 11 `OpfsBlockDevice` fix).
    - Check 5 (Regression `/usr/bin/vkcube --wsi wayland --c 20`, `--naga-wasm`): **`FINAL_RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=218.4 (640x480)`, `nonZero=307200`, `distinctColors=2000`, `envReport={"severity": "ok", "warnings": []}`, `PAGE_ERRORS: []`.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`1.08 sec`), Node tests **`72/72`** (`1132.15 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, pruned Wave 10 temp worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_COUNT=0`), separation audit **`CLEAN`**, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 11 (`fex-wasm-jit` octopus `da9bd26`; `HighCWu/distro` `459069f`) — Worker `SyncAccessHandle` 1 GiB OPFS, GTK4 Wayland Queues, Mesa Zink Extensions & Phase 6 Baseline**:
  - `@mntns-ioctl` (`8c435c7`): Added `runtime/private-display/OpfsBlockWorker.js` (`createSyncAccessHandle()` RPC `open`/`read`/`write`/`flush`/`close`) and wired `OpfsBlockDevice.js` (`backend: "worker-sync-access-handle"`), plus `:i386`/virtual filtering and `.so.N` symlinks in `scripts/assemble-wine-rootfs.py` (`test/opfs-block-device.test.mjs` + `test/wine-rootfs-assembler.test.mjs` `9/9`).
  - `@code-cache` (`a0ef6f2`): Implemented & exported the 5 missing GTK4 `libwayland-client.so` symbols (`wl_display_create_queue`, `wl_display_prepare_read_queue`, `wl_event_queue_destroy`, `wl_proxy_get_class`, `wl_proxy_set_queue`), exported `fex_wl_clipboard_set_text`, and wired `wl_data_device::set_selection` + `wl_data_source::send` -> `fex_disp_v1.clipboard_set` (`WaylandThunkBridge` `1/1`).
  - `@remap-alias` (`9089d54`): Added `pendingClipboardText` pre-`display_init` buffering in `test/fex-browser-runner.html` and COOP/COEP/CORP + `.js`/`.mjs` MIME headers in `scripts/serve-fex-browser.py` (`test/display-imports.test.mjs` `6/6`).
  - `@x87-fwait` (`42a7095`): Added Mesa 25.2 Zink Vulkan 1.1/1.2/1.3 device extensions + `ExtendedDynamicState2FeaturesEXT` `pNext` + `vkCmdBindVertexBuffers2{,EXT}` & `vkCmdSet*` entrypoints in `libvulkan` (`VulkanThunkBridge` `1/1`).
  - `@public-ntfs` (`459069f` on `HighCWu/distro`): Updated dual-arch `distro/pipe2-splice-tee-runtime/` (`PIPE2_SPLICE_TEE_ALL_OK`, `WASM64_COMPILE_OK`); CI **`success`**; `sources/distro` fast-forwarded to `459069f`.
  - Plus coordinator wiring: added `"OpfsBlockWorker"` to `DISP_SOURCES` in `scripts/build-private-code-arena-runtime.py`.
  - **Chrome `153.0.8010.36` Hardware Verification & Phase 6 Baseline**:
    - Check 1 (Clipboard `wl_data_device`): Guest -> Host (`GUEST_TO_HOST_W11` -> `__fexClipboard.getText()`) passed end-to-end with `PAGE_ERRORS: []`; Host -> Guest returned `GUEST_READ=NO_OFFER` (pinned missing `PROXY_DATA_DEVICE` hook in `wl_proxy_add_listener` for Wave 12).
    - Check 2 (GTK4 `/usr/bin/zenity --info`): Zero missing Vulkan/Wayland symbols; `/usr/bin/zenity` stayed alive 12s (`ZENITY_STILL_RUNNING=1`) when keeping real `libX11.so.6`; pinned missing `/usr/share/X11/xkb` for `xkbcommon`.
    - Check 3 (Mesa Zink `/usr/bin/es2gears_wayland`): Pinned missing `wl_list_init` for host `libdecor-0.so.0` (queued for Wave 12).
    - Check 4 (Wine 9.0 `1024 MiB` `wine9-w11.ext4` OPFS): Chrome 153 mounted `EXT4-fs (vda)` r/w and unmounted cleanly with **zero `I/O error, dev vda`** (`backend: "worker-sync-access-handle"`, `reads: 41`, `writes: 2`, `flushes: 4`, `bytesRead: 226304`, `bytesWritten: 8192`); pinned missing `usr/bin/wine64` symlink in Noble debs (`/usr/lib/wine/wine64`).
    - Check 5 (Phase 6 Baseline `.swarm-tmp/bench-baseline-w11.json`): `wasm_js_boundary_latency = 13.71 ns/call`, `opfs_block_device_io = 731.85 MiB/s`, `gpu_command_ring_throughput = 1.51B packets/s`, `naga_spirv_bridge_compile = 16.16 us/op`, `display_imports_blit = 8680.91 GiB/s`.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`1.16 sec`), Node tests **`75/75`** (`943.07 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, pruned Wave 11 temp worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_EXT4_COUNT=0`), separation audit **`CLEAN`**, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 12 (`fex-wasm-jit` octopus `7a23cf9`; `HighCWu/distro` `3b73585`) — GTK4 `zenity` PASS, Real `libasound` Audio PASS, `wl_list_*` + Wine Symlinks, & Phase 6 Multi-Track Optimizations**:
  - `@code-cache` (`17171dd`): Hooked `PROXY_DATA_DEVICE` in `wl_proxy_add_listener`, implemented & exported `wl_list_*` + `wl_array_*` (zero `libstdc++`), and added Phase 6 Track 2 `g_clipboard_scratch` reuse + idle poll throttling in `WaylandBridgeRuntime.cpp` (`WaylandThunkBridge` `1/1`).
  - `@mntns-ioctl` (`3d30c4b`): Added Debian `update-alternatives` Wine launcher symlinks (`usr/bin/wine64 -> ../lib/wine/wine64`, etc.), `etc/ld.so.conf`, and exact SONAME guest thunk staging in `assemble-wine-rootfs.py`, plus Phase 6 Track 1 sequential read-ahead prefetch + contiguous dirty-page write coalescing in `OpfsBlockDevice.js` (`opfs-block-device` + `wine-rootfs-assembler` `11/11`).
  - `@x87-fwait` (`23386a4`): Phase 6 Track 1 & 2 GPU optimization — cached `ringView`/`stagingView` in `GpuImports.js` and `GPURenderPipeline`/`GPUBindGroup` caches + `getStats()` in `VulkanWebGPUExecutor.js` (`30/30`).
  - `@remap-alias` (`d5fbba3`): Phase 6 Track 3 Wasm64 backend/emitter optimization — `CodeBuffer::PatchByte` + `local.set X; local.get X` -> `local.tee X` peephole folding and Wasm64 `v128` SIMD emission tests in `TestEmitter.cpp` (`Emitter` `1/1`), plus `opfs_coalesced_write_io` and `vulkan_bindgroup_cache_hit` in `scripts/bench-fex-wasm.mjs`.
  - `@public-ntfs` (`3b73585` on `HighCWu/distro`): Added dual-arch `distro/eventfd-epoll-runtime/` (`EVENTFD_EPOLL_ALL_OK`, `WASM64_COMPILE_OK`).
  - **Chrome `153.0.8010.36` Hardware Verification**:
    - Check 2 (GTK4 `/usr/bin/zenity --info` with `/usr/share/X11/xkb`): **`::vm-test::pass`** (`FEX guest: exact output and exit status 0 verified`, `ZENITY_STILL_RUNNING=1`, `CANVAS_BOX: {"x": 8, "y": 1516.1875, "width": 302, "height": 152}`, `PAGE_ERRORS: []`).
    - Check 4 (Real `libasound` + `fex_audio_v1` audio): **`RESULT: PASS`** (`AUDIO_PCM_OK=1 FRAMES=4096`, `PAGE_ERRORS: []`).
    - Check 1 (Clipboard): Guest -> Host (`GUEST_TO_HOST_W12`) passed; Host -> Guest `GUEST_READ=NO_OFFER` pinned Playwright `page.goto()` -> `setText()` race before `globalThis.__fexClipboard` mount.
    - Check 3 (Mesa Zink `es2gears_wayland`): `wl_list_init` resolved cleanly (`libdecor-0.so.0` loaded), exited with signal (`ZINK_EXITED=-1`, queued for Wave 13 with `/usr/share/X11/xkb` + signal/stderr capture).
    - Check 5 (Wine 9.0 `wine64 cmd.exe` on 1 GiB `wine9-w12.ext4`): `usr/bin/wine64 -> ../lib/wine/wine64` symlink verified; Wine prefix cold-init exceeded 180s watchdog (queued for Wave 13 with `--version` + pre-seeded prefix / 300s diagnostic).
  - **Phase 6 Benchmark Before -> After (`.swarm-tmp/bench-baseline-w11.json` -> `.swarm-tmp/bench-w12.json`)**:
    - `wasm_js_boundary_latency`: `13.71 ns/call` -> **`8.43 ns/call`** (`-38.5%`)
    - `opfs_block_device_io`: `731.85 MiB/s` -> **`830.48 MiB/s`** (`+13.5%`)
    - `gpu_command_ring_throughput`: `1.51B packets/s` -> **`1.72B packets/s`** (`+14.0%`)
    - `naga_spirv_bridge_compile`: `16.16 us/op` -> **`9.96 us/op`** (`-38.3%`)
    - `display_imports_blit`: `8680.91 GiB/s` -> **`8958.00 GiB/s`** (`+3.2%`)
    - New metrics: `opfs_coalesced_write_io = 713.88 MiB/s`, `vulkan_bindgroup_cache_hit = 194368 batches/s` (`bindGroupCreates: 1`).
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`1.05 sec`), Node tests **`79/79`** (`902.36 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, pruned Wave 12 temp worktrees/branches & `.swarm-tmp/{thunk-tools,latest-thunks}` (`CPIO_EXT4_COUNT=0`), separation audit **`CLEAN`**, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 13 (`fex-wasm-jit` octopus `48b34b5`; `HighCWu/distro` `91ea9d1`) — Mesa Zink PASS, Xwayland+xterm PASS, Soft-TLB Micro-Cache, Persistent Code Cache & Display/Audio Buffer Reuse**:
  - `@code-cache` (`da7226a`): Added 1-entry last-page micro-TLB (`LastEntry`, `MicroTlbHits`) in `Source/FEXWasm/GuestMemoryCache.h` with multi-threaded epoch invalidation (`GuestMemoryCache` `1/1`).
  - `@remap-alias` (`12b40e8`): Added `Source/Interface/Utils/PersistentCodeCache.mjs` (FNV-1a hash + LRU + IndexedDB/Node fallback) wired into `GeneratedCodeArena.mjs` + `code_arena_module_cache` benchmark (`68661.44 publishes/s`, `199/200` hits) (`test/code-arena-cache.test.mjs` + `generated-code-arena.test.mjs` `9/9`).
  - `@x87-fwait` (`5945d24`): Reused per-surface `rgbaBuffer` scratch + cached `memory.buffer` views in `DisplayImports.js` and `pcmScratch` slab + cached views in `AudioImports.js` (`display-imports` + `audio-imports` `10/10`).
  - `@mntns-ioctl` (`f06cd25`): Added `--clipboard TEXT` (`?clipboard=`) in `serve-fex-browser.py` + `fex-browser-runner.html`, and `--preseed-prefix DIR` + `usr/local/bin/wine-fast-run` in `assemble-wine-rootfs.py` (`wine-rootfs-assembler` `5/5`).
  - `@public-ntfs` (`91ea9d1` on `HighCWu/distro`): Added dual-arch `distro/unix-scm-rights-runtime/` (`UNIX_SCM_RIGHTS_ALL_OK`, `WASM64_COMPILE_OK`).
  - **Chrome `153.0.8010.36` Hardware Verification**:
    - Check 2 (`Xwayland :0 -noreset` + `/usr/bin/xterm -fa "DejaVu Sans Mono"`): **`XWAYLAND_UP=1` + `XTERM_STILL_RUNNING=1`**, `PAGE_ERRORS: []`.
    - Check 3 (Mesa Zink `/usr/bin/es2gears_wayland` with `/usr/share/X11/xkb`): **`RESULT: PASS`** (`ZINK_STILL_RUNNING=1`, `PAGE_ERRORS: []`).
    - Check 4 (`vkcube` `dlopen` diagnostic): Pinned exact `libvulkan.so.1` link gap (`undefined symbol: fex_vkCmdSetPatchControlPointsEXT` missing from `libvulkan_interface.cpp` thunkgen declarations, queued for Wave 14).
    - Check 1 (Clipboard): Guest -> Host (`GUEST_TO_HOST_W13`) passed; Host -> Guest `GUEST_READ=NO_OFFER` queued for Wave 14 `worker.js` `fex_disp_v1.clipboard_get` wiring check.
    - Check 5 (Wine 9.0): Cold prefix init exceeded 260s watchdog; queued for Wave 14 with `--preseed-prefix` + `wineserver -k`.
  - **Phase 6 Benchmark Highlights (`.swarm-tmp/bench-baseline-w11.json` -> `.swarm-tmp/bench-w13.json`)**:
    - `code_arena_module_cache`: **`68661.44 publishes/s`** (`hits: 199`, `misses: 1`, `bytesSaved: 17512`).
    - `naga_spirv_bridge_compile`: `16.16 us/op` -> **`9.98 us/op`** (`-38.23%`).
    - `gpu_command_ring_throughput`: `1.51B` -> **`1.62B packets/s`** (`+6.89%`).
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`1.43 sec`), Node tests **`84/84`** (`882.07 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, `CPIO_EXT4_COUNT=0`, separation audit **`CLEAN`**, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 14 (`fex-wasm-jit` octopus `5cf2b0e`; `HighCWu/distro` `b49cce2`) — `vkcube --wsi wayland` PASS Restored, Eager `display_init`, `TailCache` MRU & Phase 6 Median-of-5 Benchmarks**:
  - `@x87-fwait` (`b1a3f8c`): Added the 6 missing `fex_vk*` thunkgen declarations & host bindings in `libvulkan_interface.cpp` + `libvulkan_Host.cpp` (`fex_vkCmdBindVertexBuffers2`, `fex_vkCmdSetPatchControlPointsEXT`, `fex_vkCmdSetRasterizerDiscardEnable`, `fex_vkCmdSetDepthBiasEnable`, `fex_vkCmdSetLogicOpEXT`, `fex_vkCmdSetPrimitiveRestartEnable`), eliminating all undefined `fex_vk*` symbols (`ZERO_UNDEF_FEX_VK`).
  - `@mntns-ioctl` (`a4446fe`): Wired `PersistentCodeCache` into `ARENA_SOURCES` and called `ensureDisplayBridge()` eagerly in `build-private-code-arena-runtime.py` (`display-imports` `8/8`).
  - `@code-cache` (`c30d456`): Added 1-entry MRU `LastEntry` + `FastHits` fast-path in `Source/FEXWasm/TailCache.h` (`TailCache` `1/1`).
  - `@remap-alias` (`2d81190` + `import.meta.url` fix in `test/bench-fex-wasm.test.mjs`): Added `--samples N` median sampling (1 warmup + `N` measured runs) and `display_buffer_reuse` benchmark to `scripts/bench-fex-wasm.mjs`.
  - `@public-ntfs` (`b49cce2` on `HighCWu/distro`): Added dual-arch `distro/futex-pi-robust-runtime/` (`FUTEX_ROBUST_ALL_OK`, `WASM64_COMPILE_OK`).
  - **Chrome `153.0.8010.36` Hardware Verification**:
    - Check 2 (`/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`): **`RESULT: PASS`** (`PAGE_ERRORS: []`).
    - Check 1 (Clipboard): Guest -> Host (`GUEST_TO_HOST_W14`) passed; Host -> Guest `GUEST_READ=NO_OFFER` queued for Wave 15 `WaylandBridgeRuntime.cpp` `fex_disp_clipboard_get` import audit.
    - Check 3 (Wine 9.0 pre-seeded 1 GiB OPFS `ext4`): Host pre-seeding + `--preseed-prefix` staged `root/.wine` + `tmp/wineprefix`; Chrome 153 timed out at 220s on `wine64 --version` + `cmd.exe` (queued for Wave 15 isolated `wine64 --version` + live `#log` capture).
  - **Phase 6 Median-of-5 Before -> After (`.swarm-tmp/bench-baseline-w11.json` -> `.swarm-tmp/bench-w14.json`)**:
    - `wasm_js_boundary_latency`: `13.71 ns/call` -> **`5.49 ns/call`** (`-59.92%`)
    - `opfs_block_device_io`: `731.85 MiB/s` -> **`948.52 MiB/s`** (`+29.61%`)
    - `gpu_command_ring_throughput`: `1.51B` -> **`3.52B packets/s`** (`+132.63%`)
    - `naga_spirv_bridge_compile`: `16.16 us/op` -> **`2.55 us/op`** (`-84.23%`)
    - `display_imports_blit`: `8680.91 GiB/s` -> **`114345.63 GiB/s`** (`+1217.21%`)
    - `code_arena_module_cache`: **`100688.96 publishes/s`** (`199/200` hits), `vulkan_bindgroup_cache_hit`: **`512193.54 batches/s`** (`bindGroupCreates: 1`), `opfs_coalesced_write_io`: **`842.79 MiB/s`**.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`1.23 sec`), Node tests **`86/86`** (`1356.11 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, `CPIO_EXT4_COUNT=0`, separation audit **`CLEAN`**, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 15 (`fex-wasm-jit` octopus merge + duplicate `fex_wl_clipboard_set_text` fix; `HighCWu/distro` `7a7697c`) — Wine 9.0 `wine64 --version` PASS in Chrome 153 on 1 GiB OPFS, Clipboard `wl_data_device` Listener Fire, `FusedCompareCond` & Naga LRU Cache**:
  - `@code-cache` (`33b1ab7` + coordinator duplicate-definition cleanup in `libwayland-client_Guest.cpp`): Registered `fex_wl_clipboard_{set,get}_text` as `fexgen::custom_host_impl` thunks (`libwayland-client_interface.cpp`, `libwayland-client_Host.cpp`, `libwayland-client_Guest.cpp`), achieving `ZERO_UNDEF_FEX_WL`.
  - `@mntns-ioctl` (`d2a0010`): Exposed `globalThis.__fexConsoleLog` (last 500 `hvc0` lines) in `test/fex-browser-runner.html` and added `scripts/build-l2-wineserver-wasm64.py` (`--dry-run` + `--wine-source`) (`wine-rootfs-assembler` `6/6`).
  - `@x87-fwait` (`0d3f970`): Added `FusedCompareCond` / `TryEmitFusedCompareCondition` / `TryEmitFusedCompareAndBranch` in `Source/Interface/Core/JIT/ArithmeticFlags.h` (`ConditionalFlagBranch` `1/1`).
  - `@remap-alias` (`40b6381`): Added 64-bit FNV-1a binary hash + 256-entry LRU cache to `SpirvToWgsl.js` and `NagaSpirvBridge.js` (`15/15` passed).
  - `@public-ntfs` (`7a7697c` on `HighCWu/distro`): Added dual-arch `distro/shm-memfd-seal-runtime/` (`SHM_MEMFD_SEAL_ALL_OK`, `WASM64_COMPILE_OK`); CI green (`success`).
  - **Chrome `153.0.8010.36` Hardware Verification**:
    - Check 2a (Wine 9.0 `1024 MiB` `wine9-w15.ext4` OPFS): **`wine-9.0 (Ubuntu 9.0~repack-4build3)` + `WINE_VERSION_EXIT=0` + `MOUNT_VDA_EXT4_OK=1`** (`backend: "worker-sync-access-handle"`, `reads: 103`, `writes: 21`, `flushes: 9`, `readAheadHits: 4`, `coalescedWrites: 1`, `bytesRead: 3412992`, `bytesWritten: 86016`; `::vm-test::fail` only because `--prepare-only` omitted `--expected-stdout`).
    - Check 1 (Clipboard): Guest -> Host (`GUEST_TO_HOST_W15`) passed; Host -> Guest `wl_data_device` offer & selection listener now fired (`GUEST_READ=` empty instead of `NO_OFFER`; queued for Wave 16 `wl_data_offer_receive` pipe write fix when `offer_px->handle == nullptr`).
    - Check 3 (L2 native wasm64 `wineserver` `--dry-run`): `compilerFound: true`, `allHeadersFound: false` (`includeDirs: []` — queued for Wave 16 `wasm-linux-dlopen-cc` sysroot header probe).
  - **Phase 6 Median-of-5 Before -> After (`.swarm-tmp/bench-baseline-w11.json` -> `.swarm-tmp/bench-w15.json`)**:
    - `wasm_js_boundary_latency`: `13.71 ns/call` -> **`5.76 ns/call`** (`-58.00%`)
    - `opfs_block_device_io`: `731.85 MiB/s` -> **`959.81 MiB/s`** (`+31.15%`)
    - `gpu_command_ring_throughput`: `1.51B` -> **`3.42B packets/s`** (`+126.12%`)
    - `naga_spirv_bridge_compile`: `16.16 us/op` -> **`3.08 us/op`** (`-80.91%`)
    - `display_imports_blit`: `8680.91 GiB/s` -> **`114313.90 GiB/s`** (`+1216.84%`)
    - `code_arena_module_cache`: **`93749.97 publishes/s`**, `vulkan_bindgroup_cache_hit`: **`484355.79 batches/s`**, `opfs_coalesced_write_io`: **`687.98 MiB/s`**.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`2.99 sec`), Node tests **`89/89`** (`5282.36 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, `CPIO_EXT4_COUNT=0`, separation audit **`CLEAN`** (`PUBLIC_LEAK_HITS=0`), all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 16 (`fex-wasm-jit` octopus `e69af63`; `HighCWu/distro` `9862ccc`) — Bidirectional Clipboard PASS, L2 `wineserver` Dry-Run Ready, Wasm64 Zero-Const Peepholes, Display `Uint32Array` Swizzle & `vkcube` PASS**:
  - `@code-cache` (`ace81e5`): Fixed `PROXY_DATA_OFFER` `opcode == 1u` (`receive`) in `ThunkLibs/libwayland-client/libwayland-client_Guest.cpp` to stream `fexfn_pack_fex_wl_clipboard_get_text` into `fd` when `px->handle == nullptr` (`WaylandThunkBridge` `1/1`, zero `libstdc++`).
  - `@mntns-ioctl` (`d5bb44b`): Added executable compiler preprocessor probe in `scripts/build-l2-wineserver-wasm64.py`, `--download-dxvk` (`dxvk-2.4.1.tar.gz`) + preseed `system32` staging + `wine-fast-run` defaults in `scripts/assemble-wine-rootfs.py` (`wine-rootfs-assembler` `8/8`).
  - `@x87-fwait` (`536020d`): Added `CodeBuffer::Truncate` + zero-constant peephole folding (`I32Const(0); I32Eq -> I32Eqz`, `I64Const(0); I64Eq -> I64Eqz`, `I32Const(0); I32Add` / `I64Const(0); I64Add -> no-op`) in `CodeEmitter/include/CodeEmitter/{Buffer,Emitter}.h` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`8c41a3f`): Added `Uint32Array` 32-bit fast-path for `ARGB8888`/`XRGB8888 -> RGBA8888` in `runtime/private-display/DisplayImports.js` and `display_swizzle_throughput` + symmetric `display_buffer_reuse` in `scripts/bench-fex-wasm.mjs` (`10/10`).
  - `@public-ntfs` (`9862ccc` on `HighCWu/distro`): Added dual-arch `distro/unix-dgram-ancillary-runtime/` (`UNIX_DGRAM_ANCILLARY_ALL_OK`, `WASM64_COMPILE_OK`).
  - **Chrome `153.0.8010.36` & SDK Verification**:
    - Check 1a (Bidirectional Clipboard): Round 1 read `GUEST_READ=HOST_TO_GUEST_W16` (`::vm-test::pass` on Round 1) and persisted `HOST_CLIPBOARD=GUEST_TO_HOST_W16` into Round 2 (`GUEST_READ=GUEST_TO_HOST_W16`), `PAGE_ERRORS: []`.
    - Check 1b (`Xwayland :0 -noreset -ac` + `/usr/bin/xterm`): Xwayland + xterm started with `XWAYLAND_UP=1` (`PAGE_ERRORS: []`); Playwright key typing timed out before xterm window mapping.
    - Check 2 (Wine 9.0 + DXVK 2.4.1 `cmd.exe` on `1280 MiB` pre-seeded `wine9-w16.ext4` OPFS): `EXT4-fs (vda)` mounted cleanly (`worker-sync-access-handle`); `wine64 cmd.exe` with `WINEDEBUG=-all` timed out at 185s (queued for Wave 17 `WINEDEBUG=+loaddll,+process` trace & L2 native wasm64 `wineserver`).
    - Check 3 (`build-l2-wineserver-wasm64.py --dry-run` in `bwrap`): exited **`0`** with **`ready: true`**, **`allHeadersFound: true`**, **`scmRightsFound: true`**.
    - Check 4 (`/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`): **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=233.5 (640x480)`, `PAGE_ERRORS: []`.
  - **Phase 6 Median-of-5 Before -> After (`.swarm-tmp/bench-baseline-w11.json` -> `.swarm-tmp/bench-w16.json`)**:
    - `wasm_js_boundary_latency`: `13.71 ns/call` -> **`5.52 ns/call`** (`-59.73%`)
    - `opfs_block_device_io`: `731.85 MiB/s` -> **`925.83 MiB/s`** (`+26.51%`)
    - `gpu_command_ring_throughput`: `1.51B` -> **`3.64B packets/s`** (`+140.58%`)
    - `naga_spirv_bridge_compile`: `16.16 us/op` -> **`2.94 us/op`** (`-81.78%`)
    - `display_imports_blit`: `8680.91 GiB/s` -> **`110009.96 GiB/s`** (`+1167.26%`)
    - `display_buffer_reuse`: **`1.74x`**, `display_swizzle_throughput`: **`4023.93 MiB/s`**, `code_arena_module_cache`: **`97766.28 publishes/s`**, `vulkan_bindgroup_cache_hit`: **`514809.53 batches/s`**.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`3.56 sec`), Node tests **`92/92`** (`7525.60 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, `CPIO_EXT4_COUNT=0`, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 17 (`fex-wasm-jit` octopus `5e5b451`; `HighCWu/distro` `e3eea3a`) — Wine 9.0 `wineserver` + `wineboot.exe` + `ntdll.dll` Live Execution in Chrome 153, L2 `hostTools` OK, 2-Entry Micro-TLB, Peephole Elision & `5.27B packets/s`**:
  - `@mntns-ioctl` (`a1ae723`): Added `--download-wine-source` and two-stage out-of-tree cross-build (`hostTools` + `wasm64Server`) to `scripts/build-l2-wineserver-wasm64.py` (`wine-rootfs-assembler` `9/9`).
  - `@code-cache` (`34d81b1`): Upgraded `WasmMemoryPageCache` in `Source/FEXWasm/GuestMemoryCache.h` to a 2-entry MRU micro-TLB (`LastEntry0`, `LastEntry1`) (`GuestMemoryCache` `1/1`, `>= 99%` 2-page hit rate).
  - `@x87-fwait` (`5dfb2f1`): Extended `FunctionEmitter` zero-const peephole elision (`EmitBinaryOrElideZero`) in `CodeEmitter/include/CodeEmitter/Emitter.h` to 12 `I32`/`I64` `Sub`/`Or`/`Xor`/`Shl`/`ShrU`/`ShrS` identity ops (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`ab702d7`): Cached `ctx.copyStagingFn` in `GpuImports.js`, packed integer/template cache keys + hit counters in `VulkanWebGPUExecutor.js`, and added `gpu_submit_batch_latency` (`2.82 us/batch`) in `scripts/bench-fex-wasm.mjs` (`32/32`).
  - `@public-ntfs` (`e3eea3a` on `HighCWu/distro`): Added dual-arch `distro/signalfd-epoll-edge-runtime/` (`SIGNALFD_EPOLL_EDGE_ALL_OK`, `WASM64_COMPILE_OK`).
  - **Chrome `153.0.8010.36` & L2 Cross-Build Verification**:
    - Check 1 (Wine 9.0 diagnostic trace on `1280 MiB` `wine9-w17.ext4` OPFS): Proved **`wineserver`**, **`wineboot.exe`** (`NtCreateUserProcess L"\\??\\C:\\windows\\system32\\wineboot.exe" pid 0028 tid 002c`), **`ntdll.dll`**, **`apisetschema.dll`**, PEB/TEB setup, and `wineserver` `create_file`/`create_mapping`/`map_image_view`/`init_process_done`/`select` IPC running inside Chrome 153 (`PAGE_ERRORS: []`, timed out at 60s watchdog during `wineboot.exe` boot).
    - Check 2 (L2 native wasm64 `wineserver` cross-build): Stage 1 `hostTools` succeeded (`"status": "ok"`); Stage 2 `wasm64Server` pinned exact `configure` blocker (`checking for working -mabi=ms... no` under `--host=x86_64-unknown-linux-musl`, queued for Wave 18).
    - Check 4 (`/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`): **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=232.1 (640x480)`, `PAGE_ERRORS: []`.
  - **Phase 6 Median-of-5 Before -> After (`.swarm-tmp/bench-baseline-w11.json` -> `.swarm-tmp/bench-w17.json`)**:
    - `wasm_js_boundary_latency`: `13.71 ns/call` -> **`5.29 ns/call`** (`-61.43%`)
    - `opfs_block_device_io`: `731.85 MiB/s` -> **`1041.57 MiB/s`** (`+42.32%`)
    - `gpu_command_ring_throughput`: `1.51B` -> **`5.27B packets/s`** (`+248.59%`)
    - `naga_spirv_bridge_compile`: `16.16 us/op` -> **`3.13 us/op`** (`-80.65%`)
    - `display_imports_blit`: `8680.91 GiB/s` -> **`108360.68 GiB/s`** (`+1148.26%`)
    - `display_buffer_reuse`: **`1.86x`**, `display_swizzle_throughput`: **`4080.27 MiB/s`**, `code_arena_module_cache`: **`108744.06 publishes/s`**, `gpu_submit_batch_latency`: **`2.82 us/batch`**.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`3.13 sec`), Node tests **`94/94`** (`8461.45 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, `CPIO_EXT4_COUNT=0`, 4-repo audit **`CLEAN`**, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 18 (`fex-wasm-jit` octopus `29e65cd`; `HighCWu/distro` `10fa05c`) — `OPFS` 10 MiB/20 MiB RW Verified (`mruPageHits=200`), 2-Entry TailCache, Direct Zero-Branch Elision, `5.68B packets/s` & `vkcube` PASS**:
  - `@mntns-ioctl` (`c466857`): Updated `stage_preseed_prefix()` in `scripts/assemble-wine-rootfs.py` to write `.update-timestamp = "disable\n"` and added `--wineserver-wasm64`, plus `configure-wasm64` `-mabi=ms` patch in `scripts/build-l2-wineserver-wasm64.py` (`wine-rootfs-assembler` `10/10`).
  - `@code-cache` (`8480d3b` + coordinator 3rd-collision assertion in `unittests/TestTailCache.cpp`): Upgraded `WasmTailCache` in `Source/FEXWasm/TailCache.h` to a 2-entry MRU (`LastEntry0`, `LastEntry1`) (`TailCache` `1/1`).
  - `@x87-fwait` (`4438834`): Added `IsZeroConstantForWidth` direct zero-branch elision in `Source/Interface/Core/JIT/BranchOps.cpp` (`32-bit NEQ 0` -> bare `i32` saving 3 bytes, `EQ 0` -> `I32Eqz`/`I64Eqz`) (`ConditionalFlagBranch` `1/1`).
  - `@remap-alias` (`41f8371`): Added 1-page MRU fast-path (`lastPageIndex`, `lastPageBuf`, `mruPageHits`) in `runtime/private-display/OpfsBlockDevice.js` (`opfs-block-device` `8/8`).
  - `@public-ntfs` (`10fa05c` on `HighCWu/distro`): Added dual-arch `distro/futex-wake-op-runtime/` (`FUTEX_WAKE_OP_ALL_OK`, `WASM64_COMPILE_OK`).
  - **Chrome `153.0.8010.36` & L2 Cross-Build Verification**:
    - Check 1 (Wine 9.0 `cmd.exe` on `1280 MiB` `wine9-w18.ext4` OPFS): Verified heavy `worker-sync-access-handle` I/O (`mruPageHits: 200`, `bytesRead: 9917440`, `bytesWritten: 19603456`); pinned `002c:err:heap:unsafe_heap_from_handle Invalid handle 0000000000000000!` inside `wineboot.exe` before 120s watchdog.
    - Check 2 (L2 native wasm64 `wineserver`): `hostTools` `ok`; `configure-wasm64` pinned missing `--srcdir=<wine_src>` flag (queued for Wave 19).
    - Check 3 (`Xwayland :0 -noreset -ac` + `/usr/bin/xterm`): `presents=1`, `XWAYLAND_UP=1`, `PAGE_ERRORS: []`.
    - Check 4 (`/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`): **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=239.7 (640x480)`, `PAGE_ERRORS: []`.
  - **Phase 6 Median-of-5 Before -> After (`.swarm-tmp/bench-baseline-w11.json` -> `.swarm-tmp/bench-w18.json`)**:
    - `gpu_command_ring_throughput`: `1.51B` -> **`5.68B packets/s`** (`+275.54%`)
    - `display_imports_blit`: `8680.91 GiB/s` -> **`115467.29 GiB/s`** (`+1230.13%`)
    - `opfs_block_device_io`: `731.85 MiB/s` -> **`979.49 MiB/s`** (`+33.84%`)
    - `opfs_coalesced_write_io`: **`787.01 MiB/s`**, `code_arena_module_cache`: **`110741.79 publishes/s`**, `display_buffer_reuse`: **`1.75x`**, `display_swizzle_throughput`: **`4093.30 MiB/s`**, `gpu_submit_batch_latency`: **`2.89 us/batch`**.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`3.17 sec`), Node tests **`96/96`** (`4835.28 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, `CPIO_EXT4_COUNT=0`, all 5 resident swarm workers alive in `waiting`.
- **2026-11-29 Wave 19 (`fex-wasm-jit` octopus `e8d7b1f`; `HighCWu/distro` `653d914`) — Wine `EXCEPTION_BREAKPOINT` Root Cause Pinned, L2 `wineserver` `configure` Passed, `GuestAddressSpace` 1-Entry Cache & Audio `2685 MiB/s`**:
  - `@mntns-ioctl` (`69da0f8`): Passed `--srcdir=<wine_src>` + minimal POSIX-only configure flags to `configure-wasm64` in `scripts/build-l2-wineserver-wasm64.py` (`wine-rootfs-assembler` `10/10`).
  - `@code-cache` (`23c9a62`): Audited `GuestAddressSpace.{h,cpp}` for `RtlCreateHeap` subrange commit/guard-page invariants, added `g_LastMappingCache` + `SnapshotSeq` + `LastMappingCacheHits`, and added Wine-heap-pattern test in `unittests/TestGuestAddressSpaceLazyReserve.cpp` (`2/2`).
  - `@x87-fwait` (`fb375a3`): Added compile-time `Op_Constant` masking in `MoveOps.cpp`, full-width `Bfe`/`Sbfe` direct copy, identity `and -1`/`or 0`/`xor 0`/`shift 0` elision in `ALUOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`0294cc9`): Cached typed-array views + contiguous/wrapped S16LE/F32LE/S32LE fast-paths in `runtime/private-audio/AudioImports.js` and added `audio_pcm_ring_throughput` (`2685.23 MiB/s`) to `scripts/bench-fex-wasm.mjs` (`5/5`).
  - `@public-ntfs` (`653d914` on `HighCWu/distro`): Added dual-arch `distro/timerfd-epoll-cancel-runtime/` (`TIMERFD_EPOLL_CANCEL_ALL_OK`, `WASM64_COMPILE_OK`).
  - **Chrome `153.0.8010.36` & L2 Cross-Build Verification**:
    - Check 1 (L2 native wasm64 `wineserver`): `configure-wasm64` **succeeded**; `make -C server wineserver` compiled `server/*.c` with `wasm-linux-dlopen-cc` and pinned the exact 2 wasm64 sysroot gaps: undeclared `fork()` in `server/request.c:890` and missing `struct user::u_debugreg` in `server/ptrace.c:553`.
    - Check 2 (Wine 9.0 `+heap,+seh,err+all` trace in Chrome 153): Pinned an infinite `EXCEPTION_BREAKPOINT` (`0x80000003`) recursion at `ip=6fffffca57f6` inside `ntdll` `dispatch_exception` (`rax=-22/-EINVAL`, `rsp` recursing down by `0x700` per frame).
    - Check 3 (`/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`): **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=235.6 (640x480)`, `PAGE_ERRORS: []`.
  - **Phase 6 Median-of-5 Before -> After (`.swarm-tmp/bench-baseline-w11.json` -> `.swarm-tmp/bench-w19.json`)**:
    - `wasm_js_boundary_latency`: `13.71 ns/call` -> **`5.73 ns/call`** (`-58.19%`)
    - `opfs_block_device_io`: `731.85 MiB/s` -> **`947.09 MiB/s`** (`+29.41%`)
    - `gpu_command_ring_throughput`: `1.51B` -> **`5.36B packets/s`** (`+254.75%`)
    - `naga_spirv_bridge_compile`: `16.16 us/op` -> **`3.01 us/op`** (`-81.35%`)
    - `display_imports_blit`: `8680.91 GiB/s` -> **`117341.87 GiB/s`** (`+1251.72%`)
    - `audio_pcm_ring_throughput`: **`2685.23 MiB/s`**, `gpu_submit_batch_latency`: **`2.71 us/batch`**, `display_buffer_reuse`: **`1.78x`**, `display_swizzle_throughput`: **`4081.80 MiB/s`**.
  - **Final Checks & Cleanup**: Host CTest **`27/27`** (`2.02 sec`), Node tests **`97/97`** (`3874.07 ms`, `0` fail), `libstdc++` audit **`CLEAN`** across 11 guest `.so` files, `CPIO_EXT4_COUNT=0`, 4-repo audit **`CLEAN`**, all 5 resident swarm workers alive in `waiting`.


## Wave 20 — L2 Native wasm64 `wineserver` Linked, `PR_SET_SYSCALL_USER_DISPATCH`, `VectorOps` `v128` & `vkcube` 250.8 fps
- **Commits**: `fex-wasm-jit` octopus `8c95568` (`7b679ee`, `770a4e7`, `46b913a`, `75a2739`) + `IsSameVectorNode` fix, `HighCWu/distro` `2c3e5d0`, `FEX-wasm` minimal Rule-21 `#if ARCHITECTURE_wasm64` gate in `Thread.cpp`/`Syscalls.cpp`.
- **Verification**:
  - **Host CTest**: **`28/28`** Passed (`0.14 sec`), including new `GuestSyscallUserDispatch`.
  - **Node tests**: **`98/98`** Passed (`2050.50 ms`, `0` fail), including `l2-wineserver-wasm64.test.mjs` and `--summary-markdown`.
  - **L2 Native wasm64 `wineserver`**: `scripts/build-l2-wineserver-wasm64.py --download-wine-source` **`buildSucceeded: true`** (`hostTools: ok`, `wasm64Server: ok`, `1.3 MiB` `WebAssembly (wasm) binary module version 0x1 (MVP)`).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=250.8 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 `cmd.exe` (`+virtual,+heap,+seh,err+all`)**: Captured full `+virtual` view map (`0x7ffffe000000`–`0x7ffffe310fff`, `ntdll.dll` `0x6fffffc50000`); confirmed `rax=0xffffffffffffffea` (`-EINVAL`) + `002c` `dispatch_exception` loop still triggers because `0x7ffe0308` (`KUSER_SHARED_DATA->SystemCall`) is 0 and `PR_SET_SYSCALL_USER_DISPATCH` was not active for `002c` (queued for Wave 21 `0x7ffe0000` + `prctl(59)` trace).
  - **Phase 6 Median-of-5 (`bench-baseline-w11.json` -> `bench-w20.json`)**: `vulkan_bindgroup_cache_hit` **`527693.90 batches/s`** (`+7.86%` vs W19), `display_imports_blit` **`115241.20 GiB/s`** (`+1227.52%`), `gpu_command_ring_throughput` **`5.25B packets/s`** (`+247.29%`), `naga_spirv_bridge_compile` **`3.05 us/op`** (`-81.09%`), `opfs_block_device_io` **`947.41 MiB/s`** (`+29.45%`), `wasm_js_boundary_latency` **`5.90 ns/call`** (`-56.97%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 21 — Cross-Process `MAP_SHARED` IPC Sync (`0x7ffe0308` Fixed!), `BranchOps` Opt & `vkcube` 283.2 fps
- **Commits**: `fex-wasm-jit` octopus (`94d7e71`, `3e81e31`, `b965c4d`, `138212a`) + `SoftwareMapFile.cpp:308` fix; `HighCWu/distro` `7a596c5` (`7965502`).
- **Worker Deliverables**:
  - `@code-cache` (`94d7e71` + `SoftwareMapFile.cpp:308` fix): Added `FEXWasmSyncSharedMappingsForIpcSend` / `FEXWasmRefreshSharedMappingsAfterIpcRecv` in `GuestMappingSync.{h,cpp}`, wired into `GuestMessage.cpp`, `GuestIO.cpp`, `GuestSocket.cpp`, `SoftwareMapFile.cpp` + `unittests/TestSharedFileIpcSync.cpp` (`SharedFileIpcSync` `1/1`).
  - `@x87-fwait` (`3e81e31`): Optimized `BranchOps.cpp` (`CondClass::AL` early return, direct stack NZCV single-bit extraction, non-overflow `MI`/`PL` stack evaluation, `Op_CondJump` `Select` folding).
  - `@mntns-ioctl` (`b965c4d`): Added `ensure_dxvk_user_reg_overrides()` (`d3d9`/`d3d10core`/`d3d11`/`dxgi` = `native,builtin`) in `scripts/assemble-wine-rootfs.py` + `test/wine-rootfs-assembler.test.mjs` (`10/10`).
  - `@remap-alias` (`138212a`): Single-page fast paths & zero-copy buffer reuse in `OpfsBlockDevice.js`; cached `sliceStagingFn`/slab/array reuse in `GpuImports.js` (`40/40`).
  - `@public-ntfs` (`7965502` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/shm-cross-proc-ipc-runtime/` (`SHM_CROSS_PROC_IPC_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`29/29`** Passed (`0.38 sec`); **Node tests**: **`98/98`** Passed (`2.53 sec`).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=283.2 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`1920 MiB` OPFS)**: Major breakthrough — cross-process `MAP_SHARED` IPC sync completely eliminated the Wave 19/20 `0xffffffea` (`-EINVAL`) / `0x7ffe0308` / `EXCEPTION_BREAKPOINT` infinite loop (`wineserver`, `wineboot`, `services.exe`, `rpcss.exe` all ran cleanly with `PAGE_ERRORS: []`). Preseeded Wine `cmd.exe`/`reg.exe` hit 120s watchdog because `FEXWasmRefreshSharedMappingsAfterIpcRecv` currently `pread`s all mapped `MAP_SHARED` files (including read-only `.so`/`.dll`/`.nls`) on every `read`/`recvmsg` IPC call — queued for O(1) dirty-generation / writable-shm filtering in Wave 22.
  - **Phase 6 Median-of-5 (`bench-baseline-w11.json` -> `bench-w21.json`)**: `vulkan_bindgroup_cache_hit` **`543572.20 batches/s`**, `display_imports_blit` **`82595.69 GiB/s`** (`+851.46%`), `gpu_command_ring_throughput` **`4.13B packets/s`** (`+173.12%`), `naga_spirv_bridge_compile` **`3.09 us/op`** (`-80.88%`), `opfs_block_device_io` **`877.15 MiB/s`** (`+19.85%`), `audio_pcm_ring_throughput` **`2696.17 MiB/s`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 22 — O(1) `MAP_SHARED` IPC Sync, `MemoryOps` Opt, `DisplayImports` 4.81 GiB/s & `vkcube` 277.3 fps
- **Commits**: `fex-wasm-jit` octopus (`a2f2f80`, `49fac2a`, `ec3408d`, `46ec08a`); `HighCWu/distro` `89122fc` (`b1a2343`).
- **Worker Deliverables**:
  - `@code-cache` (`a2f2f80`): Restricted `GuestIO.cpp` IPC sync to `S_ISSOCK || S_ISFIFO`; skipped `PROT_EXEC` and added thread-safe per-`(st_dev, st_ino)` stat cache in `GuestMappingSync.cpp` + `TestSharedFileIpcSync.cpp` (`SharedFileIpcSync` `1/1`).
  - `@x87-fwait` (`49fac2a`): Folded constant/zero offsets and power-of-2 `OffsetScale` shifts in `MemoryOps.cpp` `EmitMemoryAddress`, removing `WasmScratchLocal0` spills (`Emitter` `1/1`).
  - `@mntns-ioctl` (`ec3408d`): Updated `scripts/assemble-wine-rootfs.py` (`-O ^metadata_csum`, deduplicated `--preseed-prefix`, `/usr/bin/dash`, `lib64/ld-linux-x86-64.so.2`) + `test/wine-rootfs-assembler.test.mjs` (`11/11`).
  - `@remap-alias` (`46ec08a`): Added `Uint32Array` fast blit/swizzle paths & cached view reuse in `DisplayImports.js` + `test/display-imports.test.mjs` (`10/10`).
  - `@public-ntfs` (`b1a2343` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/mremap-shared-file-runtime/` (`MREMAP_SHARED_FILE_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`29/29`** Passed (`1.12 sec`); **Node tests**: **`99/99`** Passed (`2.47 sec`).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=277.3 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 + DXVK (`1920 MiB` OPFS, live `stderr`)**: Mounted cleanly (`uid=0`, zero `EXT4-fs` csum errors), `W22_START_CMD` printed live, and pinned exact next blocker in `services.exe` (`003c`): `Auto-start service L"MountMgr"/"wineusb"/"winebus"/"PlugPlay"/"Eventlog"/"nsiproxy"/"NDIS" failed to start: 8` (`ERROR_NOT_ENOUGH_MEMORY`) before 120s watchdog.
  - **Phase 6 Median-of-5 (`bench-baseline-w11.json` -> `bench-w22.json`)**: `display_swizzle_throughput` **`4809.65 MiB/s`** (`+17.9%` vs W21), `display_imports_blit` **`86442.99 GiB/s`** (`+895.78%`), `opfs_block_device_io` **`999.70 MiB/s`** (`+36.60%`), `wasm_js_boundary_latency` **`5.85 ns/call`** (`-57.35%`), `gpu_command_ring_throughput` **`4.30B packets/s`** (`+184.23%`), `gpu_submit_batch_latency` **`2.37 us/batch`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 23 — Multithreaded `posix_spawn`, `ALUOps` Opt, `SpirvToWgsl` `1.00 us/op` (`-93.81%`), DXVK Probe & `vkcube` 267.2 fps
- **Commits**: `fex-wasm-jit` octopus (`2e9deec`, `50a229b`, `f54a6e3`, `0e487fa`); `HighCWu/distro` `ad27550` (`daaef5b`).
- **Worker Deliverables**:
  - `@code-cache` (`2e9deec`): Unlocked multithreaded `posix_spawn` (`CLONE_VM | CLONE_VFORK`) in `Source/Interface/HLE/GuestFork.cpp` (`LaunchBorrowedChild` & 64-bit legacy `clone` with stack).
  - `@x87-fwait` (`50a229b`): Constant folding, identity elision (`add 0`/`sub 0`/`mul 1`/`shl 0`/`or -1`), and `mul 2^k -> shl` strength reduction in `Source/Interface/Core/JIT/ALUOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@mntns-ioctl` (`f54a6e3`): Added pure-Python L3 Win64 PE32+ DXVK probe generator `scripts/build-dxvk-probe.py` (zero Wine source/headers) + `test/wine-dxvk-probe.test.mjs` (`1/1`).
  - `@remap-alias` (`0e487fa`): Zero-copy 32-bit FNV-1a word hashing + 1-entry MRU cache in `runtime/private-gpu/SpirvToWgsl.js` + `test/spirv-wgsl.test.mjs` (`7/7`).
  - `@public-ntfs` (`daaef5b` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/mt-posix-spawn-runtime/` (`MT_POSIX_SPAWN_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`29/29`** Passed; **Node tests**: **`100/100`** Passed (`1.98 sec`).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=267.2 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 + DXVK (`1920 MiB` OPFS)**: `services.exe` (`003c`) still logs `Auto-start service ... failed to start: 8` (`ERROR_NOT_ENOUGH_MEMORY`) — indicating `services.exe` either uses `clone` without `CLONE_VFORK | CLONE_VM` (e.g. `fork()`) or hits an address-space/virtual-memory limit when spawning `winedevice.exe` (to inspect in Wave 24).
  - **Phase 6 Median-of-5 (`bench-baseline-w11.json` -> `bench-w23.json`)**: `naga_spirv_bridge_compile` **`1.00 us/op`** (`-93.81%` vs W11!), `opfs_block_device_io` **`1164.03 MiB/s`** (`+59.05%`), `display_imports_blit` **`104063.48 GiB/s`** (`+1098.76%`), `wasm_js_boundary_latency` **`5.65 ns/call`** (`-58.77%`), `display_swizzle_throughput` **`4803.69 MiB/s`**, `vulkan_bindgroup_cache_hit` **`527586.16 batches/s`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 24 — Private-Copy Borrowed MT `fork()`, `MoveOps` Opt, `NagaSpirvBridge` `0.62 us/op` (`-96.16%`) & `vkcube` 247.9 fps
- **Commits**: `fex-wasm-jit` octopus (`3aeee3e`, `e1909bc`, `aafb188`, `53b40e0`) + `GuestFork.cpp:609` fix; `HighCWu/distro` `b25d052` (`4d264ce`).
- **Worker Deliverables**:
  - `@code-cache` (`3aeee3e` + `GuestFork.cpp:609` fix): Implemented `WasmGuestAddressSpace::ClonePrivateCopyForBorrowedFork` (`GuestAddressSpace.{h,cpp}`) and private-copy multithreaded borrowed `fork()` / nested double-fork (`GuestFork.cpp`) + `unittests/TestBorrowedPrivateFork.cpp` (`BorrowedPrivateFork` `1/1`).
  - `@x87-fwait` (`e1909bc`): Compile-time `Op_EntrypointOffset` masking, 64-bit self-load/store/copy elision, constant `Op_Copy` folding, and `i16Bit` `Op_ByteSwap` mask elision in `Source/Interface/Core/JIT/MoveOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@mntns-ioctl` (`aafb188`): Added `--dxvk-probe PATH` staging `tmp/wineprefix/drive_c/dxvk_probe.exe` in `scripts/assemble-wine-rootfs.py` + `test/wine-rootfs-assembler.test.mjs` (`12/12`).
  - `@remap-alias` (`53b40e0`): Zero-copy 32-bit FNV-1a word hashing, 1-entry MRU cache, and `ensureMemoryViews` reuse in `runtime/private-gpu/NagaSpirvBridge.js` + `test/naga-spirv-bridge.test.mjs` (`10/10`).
  - `@public-ntfs` (`4d264ce` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/mt-double-fork-exec-runtime/` (`MT_DOUBLE_FORK_EXEC_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`101/101`** Passed (`2.04 sec`).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=247.9 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 + DXVK (`1920 MiB` OPFS)**: `services.exe` (`003c`) still logs `Auto-start service ... failed to start: 8` (`ERROR_NOT_ENOUGH_MEMORY`) — confirming error `8` is NOT `posix_spawn`/`fork()` rejection; next step is inspecting `CreateProcessW`/`NtCreateUserProcess` / `services.exe` `fork`/memory limit in Wave 25.
  - **Phase 6 Median-of-5 (`bench-baseline-w11.json` -> `bench-w24.json`)**: `naga_spirv_bridge_compile` **`0.62 us/op`** (`-96.16%` vs W11!), `display_imports_blit` **`115759.29 GiB/s`** (`+1233.49%`), `display_swizzle_throughput` **`4854.36 MiB/s`**, `code_arena_module_cache` **`122500.15 publishes/s`**, `opfs_block_device_io` **`1109.84 MiB/s`** (`+51.65%`), `wasm_js_boundary_latency` **`5.38 ns/call`** (`-60.77%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 25 — `FEX_WASM_TRACE_FORK` Pinpoints `errno=95`, `BitOps` Opt, `GpuDisplayPresenter` `2.19x` & `vkcube` 274.7 fps
- **Commits**: `fex-wasm-jit` octopus (`f107ab0`, `19b9c52`, `6047ca6`, `338cb29`); `HighCWu/distro` `23e8589` (`8c3b137`).
- **Worker Deliverables**:
  - `@code-cache` (`f107ab0`): Added opt-in `FEX_WASM_TRACE_FORK=1` diagnostics and expanded `spawni_child` allowlist in `Source/Interface/HLE/GuestFork.cpp`.
  - `@x87-fwait` (`19b9c52`): Compile-time constant folding and direct `clz`/`ctz`/`popcnt` scratch-local elimination in `Source/Interface/Core/JIT/BitOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@mntns-ioctl` (`6047ca6`): Added `FEX_USE_WASM64_WINESERVER=1` toggling in `wine-fast-run` and `usr/lib/wine` + `usr/share/wine/nls` path handling in `scripts/assemble-wine-rootfs.py` (`13/13`).
  - `@remap-alias` (`338cb29`): 1-entry MRU surface lookup, steady-state WebGL2 binding cache, and cached Canvas2D `ImageData` in `runtime/private-display/GpuDisplayPresenter.js` (`10/10`).
  - `@public-ntfs` (`8c3b137` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/mt-vfork-exec-runtime/` (`MT_VFORK_EXEC_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`102/102`** Passed (`2.42 sec`).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=274.7 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 1a (`FEX_WASM_TRACE_FORK=1`)**: Pinned the exact smoking gun for `services.exe` (`003c`) error `8`: `[fex-fork] TryWasmGuestFork: type=0 flags=0x1200000 -> borrowed(private-copy)` immediately followed by `[fex-fork] LaunchBorrowedChild(private=1): failed errno=95` (`EOPNOTSUPP`, i.e. `SeccompEmulator.HasFilter` or `CloneWasmSharedVFork` in `GuestFork.cpp`)!
  - **Chrome 153 Check 1b (L2 `wineserver-wasm64`)**: `wineserver-wasm64` launched natively on Linux-Wasm (`[fex-fork] TryWasmGuestFork: clone3 flags=0x100004100 -> borrowed(vfork)`) and reported `wineserver: failed to load l_intl.nls` at `/mnt/data/usr/lib/wine/../../share/wine/nls/l_intl.nls` (trivial symlink/path staging fix for Wave 26).
  - **Phase 6 Median-of-5 (`bench-baseline-w11.json` -> `bench-w25.json`)**: `display_buffer_reuse` **`2.19x`**, `display_imports_blit` **`116216.45 GiB/s`** (`+1238.76%`), `naga_spirv_bridge_compile` **`0.64 us/op`** (`-96.07%`), `gpu_submit_batch_latency` **`2.02 us/batch`**, `opfs_block_device_io` **`1077.29 MiB/s`** (`+47.20%`), `wasm_js_boundary_latency` **`5.76 ns/call`** (`-57.97%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 26 — MT/Nested `vfork` Unlocked (`errno=95` Gone), Wine 9.0 `cmd.exe` + `reg.exe` Persistence & L2 `wineserver-wasm64` Pass in Chrome 153
- **Commits**: `fex-wasm-jit` `c685776` (octopus of `90cb714`, `94ea231`, `4d026c0`, `d5a56a7`); `HighCWu/distro` `3d6fa52` (`eb3a272`).
- **Worker Deliverables**:
  - `@public-ntfs` (`eb3a272` on `HighCWu/distro`): Unlocked multithreaded, secondary-pthread, and nested `dynamic vfork` in `packages/kernel/src/{dynamic-vfork,worker}.ts` + `test/dynamic-vfork.test.ts` (`20/20`).
  - `@code-cache` (`90cb714`): Hardened `RunBorrowedChild` `WasmAddressSpace` re-binding and allowlist (`madvise`, `arch_prctl`, `rt_sigreturn`, `getrlimit`/`setrlimit`) in `Source/Interface/HLE/GuestFork.cpp`.
  - `@x87-fwait` (`94ea231`): Eliminated scratch local spills and redundant `f32` wraps in `Source/Interface/Core/JIT/ScalarFloatOps.cpp`.
  - `@mntns-ioctl` (`4d026c0`): Linked `usr/local/share/wine -> ../../share/wine` and enforced real `usr/lib/wine` dir in `scripts/assemble-wine-rootfs.py`.
  - `@remap-alias` (`d5a56a7`): Optimized `MultiWindowCompositor.js` MRU surface lookup and contiguous `set()` full-frame blit.
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`102/102`** Passed.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 1a (`cmd.exe` + `reg.exe` persistence on `1920 MiB` OPFS `ext4`)**: **`::vm-test::pass`** (`WINE_CMD_W26_OK`, `W26_CMD_RC=0`, `W26_REG_ADD_RC=0`, `W26_REG_QRY1_RC=0`, `W26_REG_QRY2_RC=0`, `PAGE_ERRORS: []`). `LaunchBorrowedChild(private=1): failed errno=95` is completely eliminated!
  - **Chrome 153 Wine 9.0 Check 1b (B3 L2 native `wineserver-wasm64`)**: **`::vm-test::pass`** (`WINE_L2_SERVER_OK`, `W26_L2_CMD_RC=0`, `l_intl.nls` resolved cleanly, `PAGE_ERRORS: []`).
  - **Exposed Wave 27 Targets**:
    1. `[fex-fork] RunBorrowedChild: ClonePrivateCopyForBorrowedFork failed (-22)` (`-EINVAL`) in `services.exe` autostart;
    2. `dxvk_probe.exe` `Unhandled page fault on execute access to 00007FFFFE1FFF48` (PE32+ entry/IAT/stack);
    3. `notepad.exe` needs `WAYLAND_DISPLAY=wayland-0` + `XDG_RUNTIME_DIR=/tmp` (using Wine 9.0's `winewayland.so`) after fixing `-22`.
  - **Phase 6 Median-of-5 (`bench-w26.json`)**: `opfs_block_device_io` **`1211.55 MiB/s`** (`+65.55%`), `naga_spirv_bridge_compile` **`0.63 us/op`** (`-96.11%`), `wasm_js_boundary_latency` **`5.59 ns/call`** (`-59.21%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 27 — `PrivateCopy` `-22` Fixed, DXVK v2.4.1 Loaded (`DXVK_D3D11_LOADED`), `VectorMoveOps` Opt, `VulkanWebGPUExecutor` MRU & `vkcube` 290.0 fps
- **Commits**: `fex-wasm-jit` octopus (`d26f7fd`, `b341cd0`, `1b51d1e`, `4e8a9c1`); `HighCWu/distro` `bf930ce` (`85a1ab6`).
- **Worker Deliverables**:
  - `@code-cache` (`d26f7fd`): Cleared all file/shared-backing metadata (`FileSource`, `FileOffset`, `PrivateFileState`, `PrivateFileImageOffset`, `SharedFileChunk`, `SharedAnonymousSource`, `SharedAnonymousOffset`) on private-copied mappings in `WasmGuestAddressSpace::ClonePrivateCopyForBorrowedFork()` (`Source/Interface/HLE/GuestAddressSpace.cpp`) + `unittests/TestBorrowedPrivateFork.cpp` (`BorrowedPrivateFork` `1/1`).
  - `@mntns-ioctl` (`b341cd0`): Fixed `rax` clobber (`mov rdi, rax` + `call rdi`) in `scripts/build-dxvk-probe.py`; automated `zlib1.dll` copy, `"Graphics"="wayland,x11"` in `user.reg`, and `/usr/lib/wine/wineserver64` default in `scripts/assemble-wine-rootfs.py` (`15/15`).
  - `@x87-fwait` (`1b51d1e`): Eliminated `WasmMemoryVectorLocal`/`WasmSystemVectorLocal` spills and redundant 19-byte `EmitMaskLow64` in `Source/Interface/Core/JIT/VectorMoveOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`4e8a9c1`): Added 1-entry MRU handle lookup caches (`getBufferFast`, `getPipelineFast`, `getBindGroupFast`, `getImageFast`, `getImageViewFast`, `getSwapchainFast`) and hoisted constant tables in `runtime/private-gpu/VulkanWebGPUExecutor.js` (`20/20`).
  - `@public-ntfs` (`85a1ab6` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/mt-private-file-fork-runtime/` (`MT_PRIVATE_FILE_FORK_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`0.95 sec`); **Node tests**: **`103/103`** Passed (`2.51 sec`, `0` fail).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=290.0 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2b (`dxvk_probe.exe`)**: Completely eliminated `ClonePrivateCopyForBorrowedFork failed (-22)` and `0x7FFFFE1FFF48` fault! DXVK v2.4.1 loaded cleanly (`Vulkan: Found vkGetInstanceProcAddr in winevulkan.dll`, `DXVK_D3D11_LOADED`, `PAGE_ERRORS: []`), pinning two exact targets for Wave 28:
    1. `[fex-fork] TryWasmBorrowedForkSyscall(private=1): syscall 273 rejected (-EOPNOTSUPP)` (`set_robust_list` in `GuestFork.cpp`);
    2. `0024:err:vulkan:init_vulkan Failed to load Wine graphics driver supporting Vulkan` / `Required Vulkan extension VK_KHR_surface not supported` (diagnose `winewayland.so` / `VK_KHR_wayland_surface` / `Xwayland` initialization).
  - **Phase 6 Median-of-5 (`bench-baseline-w11.json` -> `bench-w27.json`)**: `gpu_command_ring_throughput` **`4.17B packets/s`** (`+175.63%`), `naga_spirv_bridge_compile` **`0.62 us/op`** (`-96.16%`), `display_imports_blit` **`114855.67 GiB/s`** (`+1223.08%`), `opfs_block_device_io` **`1027.29 MiB/s`** (`+40.37%`), `wasm_js_boundary_latency` **`5.65 ns/call`** (`-58.77%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 28 — 100% `libwayland-client.so.0` Symbol Parity, `GuestFork` `set_robust_list` + POSIX Passthrough, `VectorShuffleOps` Opt & `GeneratedCodeArena` MRU
- **Commits**: `fex-wasm-jit` octopus (`0ad9026`, `474b5ca`, `7bd31f4`, `cfbc181`); `HighCWu/distro` `4b1fe6f` (`4a5a24b`).
- **Worker Deliverables**:
  - `@code-cache` (`0ad9026`): Implemented and exported all 12 remaining `libwayland-client.so.0` symbols (`wl_display_connect_to_fd`, `wl_display_get_error`, `wl_display_get_protocol_error`, `wl_display_roundtrip_queue`, `wl_proxy_create`, `wl_proxy_create_wrapper`, `wl_proxy_wrapper_destroy`, `wl_proxy_add_dispatcher`, `wl_proxy_marshal_array*`) in `ThunkLibs/libwayland-client/libwayland-client_Guest.cpp` & `.map` (`MISSING_WL=0`, zero `libstdc++`, `WaylandThunkBridge` `1/1`).
  - `@mntns-ioctl` (`474b5ca`): Returned `0` for `set_robust_list`/`get_robust_list`/`rseq` and added 23 safe POSIX passthroughs in `Source/Interface/HLE/GuestFork.cpp`; exported `FONTCONFIG_FILE=/etc/fonts/fonts.conf` in `wine-fast-run` (`assemble-wine-rootfs.py`, `14/14`).
  - `@x87-fwait` (`7bd31f4`): Added 6-byte `EmitClearUpper64` and elided trivial `I8x16Shuffle` extracts in `Source/Interface/Core/JIT/VectorShuffleOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`cfbc181`): Added 1-entry MRU lease lookup cache and pre-built frozen `#importObject` in `Source/Interface/Utils/GeneratedCodeArena.mjs` (`10/10`).
  - `@public-ntfs` (`4a5a24b` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/robust-list-fork-runtime/` (`ROBUST_LIST_FORK_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`104/104`** Passed (`2.63 sec`, `0` fail); **Guest thunks**: `MISSING_WL=0`, `LIBSTDCPP_CNT=0`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=281.3 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2b/2a**: Eliminated `syscall 273 rejected` and Fontconfig spam; `notepad.exe` (`tid 0060`) ran without crashes (`::vm-test::pass`), pinning that `winewayland.so` was not activated yet (`+waylanddrv` did not emit — diagnose `WINEDEBUG=+loaddll,+user,+driver,+waylanddrv` / `Xwayland` fallback in Wave 29).
  - **Phase 6 Median-of-5 (`bench-w28.json` vs `bench-baseline-w11.json`)**: `wasm_js_boundary_latency` **`5.49 ns/call`** (`-59.91%`), `naga_spirv_bridge_compile` **`0.62 us/op`** (`-96.17%`), `vulkan_bindgroup_cache_hit` **`549257.10 batches/s`**, `opfs_coalesced_write_io` **`535.91 MiB/s`**, `gpu_command_ring_throughput` **`3.41B packets/s`** (`+125.40%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 29 — Nested `vfork` Replay Snapshot Reuse (`errno=95` Eliminated!), `wp_viewporter` + `wl_output` v4, `VectorCompareOps` Opt & `GeneratedCodeImports` MRU
- **Commits**: `fex-wasm-jit` octopus (`3158339`, `369e116`, `42143f0`, `f1b4eb2`); `HighCWu/distro` `e4232c9` (`eba9d9f`).
- **Worker Deliverables**:
  - `@public-ntfs` (`eba9d9f` on `HighCWu/distro`): Reused `publication?.snapshot ?? context.dynamic?.worker_snapshot` for nested `dynamicVfork` in `packages/kernel/src/worker.ts` + `test/dynamic-vfork.test.ts` (`20/20`).
  - `@code-cache` (`3158339`): Advertised `wp_viewporter` v1, `xdg_wm_base` v3, `wl_output` v4 (with `name`/`description`/`geometry`/`mode`/`scale`/`done`), and `PROXY_VIEWPORTER`/`PROXY_VIEWPORT` in `ThunkLibs/libwayland-client/libwayland-client_Guest.cpp` (`MISSING_WL=0`, zero `libstdc++`, `WaylandThunkBridge` `1/1`).
  - `@mntns-ioctl` (`369e116`): Preserved `#arch=win64` and added Wine registry timestamps (`1700000000`) for `[Software\\Wine\\DllOverrides]` and `[Software\\Wine\\Drivers]` + `/usr/lib/x86_64-linux-gnu/wine/x86_64-unix` in `wine-fast-run` (`scripts/assemble-wine-rootfs.py`, `14/14`).
  - `@x87-fwait` (`42143f0`): Replaced 19-byte `V128Const(Low64Mask); V128And()` with 6-byte `EmitClearUpper64` and 18-byte `V128Const(ZeroVector)` with 4-byte `I64Const(0); I64x2Splat()` in `Source/Interface/Core/JIT/VectorCompareOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`f1b4eb2`): Added 1-entry MRU arena & generation lease caches in `Source/Interface/Utils/GeneratedCodeImports.mjs` (`11/11`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`105/105`** Passed (`3.69 sec`, `0` fail); **Guest thunks**: `MISSING_WL=0`, `LIBSTDCPP_CNT=0`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=284.8 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2b (`dxvk_probe.exe`)**: Nested `vfork` replay snapshot reuse completely eliminated `errno=95` in `services.exe`; all 7 child services forked (`MountMgr`, `wineusb`, `winebus`, `PlugPlay`, `Eventlog`, `nsiproxy`, `NDIS`), pinning `RunBorrowedChild: FatalSignal=11` in `PrivateCopy` children (`GuestFork.cpp`) and `init_vulkan: Failed to load Wine graphics driver` (`Xwayland` + `winex11` or `winewayland` diagnostic queued for Wave 30).
  - **Phase 6 Median-of-5 (`bench-w29.json` vs `bench-baseline-w11.json`)**: `gpu_command_ring_throughput` **`4.25B packets/s`** (`+180.91%`), `display_imports_blit` **`115726.77 GiB/s`** (`+1233.12%`), `opfs_block_device_io` **`1180.90 MiB/s`** (`+61.36%`), `naga_spirv_bridge_compile` **`0.63 us/op`** (`-96.13%`), `wasm_js_boundary_latency` **`5.49 ns/call`** (`-59.91%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 30 — `vkCreateXcbSurfaceKHR`, `GuestFork` Fault+POSIX Passthrough, `--include-xwayland`, `VectorMinMaxOps` Opt & `PersistentCodeCache` `178k/s`
- **Commits**: `fex-wasm-jit` octopus (`2be8e4d`, `4b5c251`, `53bfd40`, `fc07e1c`); `HighCWu/distro` `c5c49a7` (`54ca448`).
- **Worker Deliverables**:
  - `@code-cache` (`2be8e4d`): Implemented and exported `vkCreateXcbSurfaceKHR` and `vkGetPhysicalDeviceXcbPresentationSupportKHR` in `ThunkLibs/libvulkan/` + `unittests/TestVulkanThunkBridge.cpp` (`VulkanThunkBridge` `1/1`, zero `libstdc++`).
  - `@mntns-ioctl` (`4b5c251`): Added `[fex-fork] BorrowedFault` diagnostic and 19 socket/path passthroughs in `Source/Interface/HLE/GuestFork.cpp`; added `--include-xwayland` (`xwayland`, `x11-xkb-utils`) and `"Graphics"="x11,wayland"` in `scripts/assemble-wine-rootfs.py` (`15/15`).
  - `@x87-fwait` (`53bfd40`): Replaced 19-byte `V128Const(Low64Mask); V128And()` with 6-byte `I64Const(0); I64x2ReplaceLane(1)` and elided `min(x,x)`/`max(x,x)` in `Source/Interface/Core/JIT/VectorMinMaxOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`fc07e1c`): Replaced per-byte `BigInt` FNV-1a with dual-lane 32-bit `Math.imul` + 1-entry MRU cache in `Source/Interface/Utils/PersistentCodeCache.mjs` (`11/11`).
  - `@public-ntfs` (`54ca448` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/nested-vfork-exec-runtime/` (`NESTED_VFORK_EXEC_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`106/106`** Passed (`3.06 sec`, `0` fail); **Guest thunks**: `vkCreateXcbSurfaceKHR` exported, `MISSING_WL=0`, `LIBSTDCPP_CNT=0`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=233.8 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 + Xwayland Check 2b**: `Xwayland :0` started (`W30_XWAYLAND_UP=1`) and pinned exact missing symlink `libEGL.so.1 -> libEGL-guest.so` (`libepoxy`: `Couldn't open libEGL.so.1`); also observed intermittent `read_nls_file` on `/mnt/data/usr/lib/wine/../../share/wine/nls/l_intl.nls` -> stage `libEGL.so.1 -> libEGL-guest.so` + `/usr/lib/wine` / `WINELOADER` path fix in Wave 31.
  - **Phase 6 Median-of-5 (`bench-w30.json` vs `bench-baseline-w11.json`)**: `code_arena_module_cache` **`178522.33 publishes/s`** (`+60.7%` vs W29), `wasm_js_boundary_latency` **`5.41 ns/call`** (`-60.50%`), `gpu_command_ring_throughput` **`4.12B packets/s`** (`+172.32%`), `naga_spirv_bridge_compile` **`0.63 us/op`** (`-96.11%`), `opfs_block_device_io` **`1160.70 MiB/s`** (`+58.60%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 31 — `libEGL` Core Exports (`eglGetError`), `OpfsBlockDevice` >1 GiB Reset Fix, `VectorNarrowOps` Opt & Wine Check 2a Root-Cause Pinning
- **Commits**: `fex-wasm-jit` octopus (`0b298e6`, `64671d6`, `8b57b21`, `63a2e0a`); `HighCWu/distro` `99d153b` (local merged, push hit transient `gnutls_handshake()`).
- **Worker Deliverables**:
  - `@mntns-ioctl` (`0b298e6`): Added `"libEGL": "libEGL.so.1"` + `libEGL.so -> libEGL.so.1` in `scripts/assemble-wine-rootfs.py` (`16/16`).
  - `@code-cache` (`64671d6`): Implemented and exported 10 core EGL 1.4/1.5 symbols (`eglGetError`, `eglQueryAPI`, `eglGetCurrent*`, `eglWait*`, `eglReleaseThread`, `eglGetConfigs`) in `ThunkLibs/libEGL/libEGL_Guest.cpp`.
  - `@x87-fwait` (`8b57b21`): Optimized `Source/Interface/Core/JIT/VectorNarrowOps.cpp` (`I8x16Shuffle` compaction, `Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`63a2e0a`): Fixed `OpfsBlockDevice.js` >1 GiB `reset: true` seeding (`truncate(0)` before `truncate(capacity)`, await `inFlightPrefetches`, clear `prefetchedPages`/`dirtySectors` in `close()`, `9/9`).
  - `@public-ntfs` (`99d153b` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/large-file-mmap-runtime/`.
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`108/108`** Passed (`2.23 sec`, `0` fail); **Guest thunks**: `eglGetError` exported, `MISSING_WL=0`, `LIBSTDCPP_CNT=0`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `279.6 fps`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2a (`wine9-w31.ext4` 1920 MiB + `Xwayland :0` + `notepad.exe`)**: Ran to completion (`::vm-test::pass`), pinning two exact root causes for Wave 32:
    1. `scripts/assemble-wine-rootfs.py` extracted Ubuntu `.deb`s *after* `stage_rootfs()`, so `.deb` symlinks (`libwayland-client.so.0`, `libEGL.so.1`, etc.) overwrote our guest thunks, causing `Xwayland` to hit the real Ubuntu `libwayland-client.so.0` (`could not connect to wayland server`);
    2. `ContextRuntime.cpp:75` unconditionally overwrote `Thread->CurrentFrame->WasmAddressSpace = &GetWasmAddressSpace();` inside `GetWasmCodeManager`, clobbering `PrivateCopy=1` `ChildAddressSpace` back to the parent's address space and causing `services.exe` children to fault (`BorrowedFault: sig=11 rip=0xffffff54431f addr=0x8`).
  - **Phase 6 Median-of-5 (`bench-w31.json`)**: `gpu_command_ring_throughput` **`4.30B packets/s`**, `code_arena_module_cache` **`176211.14 publishes/s`**, `display_imports_blit` **`114218.83 GiB/s`**, `opfs_block_device_io` **`1155.09 MiB/s`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 33 — `libX11.so.6` Real X11 Preserved, `wl_buffer.release`, `VectorBitMaskOps` Opt, `AudioImports` MRU & `vkcube` 370.4 fps
- **Commits**: `fex-wasm-jit` octopus (`79c9b59`, `acee16f`, `9e9e76f`, `6d413a4`); `HighCWu/distro` `0a84f9a` (local merged).
- **Worker Deliverables**:
  - `@mntns-ioctl` (`acee16f`): Preserved Ubuntu's real `libX11.so.6` when `--include-xwayland` / `libX11.so.6.*` exists, added `0o1777` `xkb/compiled` & `var/lib/xkb` dirs, and defaulted `"Graphics"="x11,wayland"` (`17/17`).
  - `@code-cache` (`79c9b59`): Added `wl_buffer.release` delivery on `wl_surface.commit` in `ThunkLibs/libwayland-client/libwayland-client_Guest.cpp` (`WaylandThunkBridge` `1/1`, `MISSING_WL=0`, `LIBSTDCPP_CNT=0`).
  - `@x87-fwait` (`9e9e76f`): Kept `i256Bit` low bitmask on Wasm operand stack and elided 128-bit `ResultMask` in `Source/Interface/Core/JIT/VectorBitMaskOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`6d413a4`): Added 1-entry MRU stream lookup cache & cached `sampleBytes` in `runtime/private-audio/AudioImports.js` (`5/5`).
  - `@public-ntfs` (`0a84f9a` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/popen-subshell-pipe-runtime/` (`POPEN_SUBSHELL_PIPE_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`111/111`** Passed (`2.69 sec`, `0` fail).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=370.4 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2a (`wine9-w33.ext4` + `Xwayland :0 -noreset -ac -shm -geometry 800x600`)**: `Xwayland` passed Wayland connect and XKB init (`Xwayland wl/xdg/libdecor imports: 48, missing: []`), pinning exact stack trace `Xwayland+0x4c60d -> wl_proxy_marshal_flags -> libwayland-client_Guest -> Xwayland+0x4eaf8` (`Segmentation fault at address 0xffffffffffffffe8`, `-24` `container_of` on a NULL/unmatched proxy) for Wave 34.
  - **Phase 6 Median-of-5 (`bench-w33.json` vs `bench-baseline-w11.json`)**: `opfs_block_device_io` **`1237.87 MiB/s`** (`+69.14%`), `gpu_command_ring_throughput` **`4.23B packets/s`** (`+179.76%`), `naga_spirv_bridge_compile` **`0.62 us/op`** (`-96.19%`), `wasm_js_boundary_latency` **`5.65 ns/call`** (`-58.75%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 34 — Chrome 153 `Xwayland :0` + Wine 9.0 `notepad.exe` Live Rendering (`nonZero: 6357`), Non-Reentrant `wl_surface.commit` & `vkcube` `401.0 fps`
- **Commits**: `fex-wasm-jit` octopus (`a43e373`, `56a2a05`, `d297b4e`, `18c37d6`); `HighCWu/distro` `748e377`.
- **Worker Deliverables**:
  - `@code-cache` (`a43e373`): Removed re-entrant `FlushPendingGuestEvents` inside `wl_surface.commit` (`PROXY_SURFACE` opcode `6u`) and added `SyncWakePipeByRealDisplay()` wake-pipe arming in `ThunkLibs/libwayland-client/libwayland-client_Guest.cpp` (`WaylandThunkBridge` `1/1`), eliminating the `Xwayland` `0xffffffffffffffe8` (`-24`) segfault.
  - `@mntns-ioctl` (`56a2a05`): Recorded `preseededHasKernel32` and added `x86_64-windows` to `WINEDLLPATH` in `scripts/assemble-wine-rootfs.py` (`18/18`).
  - `@x87-fwait` (`d297b4e`): Added dead-result (`!DestinationLocal`) fast-path in `Source/Interface/Core/JIT/VectorBroadcastOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`18c37d6`): Added 1-entry MRU surface lookup cache (`getSurfaceFast`) and zero-alloc `retire()` in `runtime/private-display/DisplayImports.js` (`10/10`).
  - `@public-ntfs` (`748e377` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/unix-stream-poll-runtime/` (`UNIX_STREAM_POLL_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`113/113`** Passed (`2.74 sec`, `0` fail); **Guest thunks**: `libstdc++ check: CLEAN across 11 guest .so files`, `Xwayland wl/xdg/libdecor missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=401.0 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2a (`wine9-w34.ext4` + `Xwayland :0 -noreset -ac -shm -geometry 800x600` + `wine64 notepad.exe`)**:
    - **`W34_XWAYLAND_UP=1 W34_XWAYLAND_ALIVE=1`**, `xkbcomp` succeeded, ZERO `BorrowedFault: sig=11`, ZERO `Xwayland` segfault!
    - **`CANVAS_ACTIVE`**: `{'w': 640, 'h': 480, 'mw': 0, 'ds': 'surface #1: 640x480 (presents=2, fps=6.6, windows=1) scanout=canvas2d', 'nonZero': 6357}`, `PAGE_ERRORS: []`!
  - **Chrome 153 Wine 9.0 Check 2b (`dxvk_probe.exe`)**: Hit `failed to load /mnt/data/usr/lib/wine/../../share/wine/nls/l_intl.nls` & `XKB` on the second `opfsReset=1` invocation -> diagnose in Wave 35 alongside `xterm`/`zenity` & Phase 6 optimizations.
  - **Phase 6 Median-of-5 (`bench-w34.json` vs `bench-baseline-w11.json`)**: `naga_spirv_bridge_compile` **`0.61 us/op`** (`-96.23%`), `vulkan_bindgroup_cache_hit` **`504092.73 batches/s`**, `opfs_block_device_io` **`1035.61 MiB/s`** (`+41.51%`), `gpu_command_ring_throughput` **`3.46B packets/s`** (`+129.25%`), `wasm_js_boundary_latency` **`6.10 ns/call`** (`-55.48%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 35 — Vulkan 1.1/1.2 Extension Parity, Upgraded `dxvk_probe.exe`, `OpfsBlockWorker` RPC Serialization, `VectorUnaryOps` Opt & `vkcube` `402.5 fps`
- **Commits**: `fex-wasm-jit` octopus (`50ec6b9`, `c4d8642`, `2273ba1`, `d34ee3f`); `HighCWu/distro` `50e3ba3`.
- **Worker Deliverables**:
  - `@code-cache` (`50ec6b9`): Added `VK_KHR_maintenance1`, `VK_KHR_sampler_mirror_clamp_to_edge`, `VK_KHR_shader_draw_parameters`, and `VK_KHR_depth_stencil_resolve` to `fex_vkEnumerateDeviceExtensionProperties` (`ThunkLibs/libvulkan/VulkanBridgeRuntime.cpp`, `TestVulkanThunkBridge.cpp` `1/1`).
  - `@mntns-ioctl` (`c4d8642`): Upgraded `scripts/build-dxvk-probe.py` to invoke `D3D11CreateDevice` (`DXVK_D3D11_DEVICE_OK` / `ERR` + `Release()`) and `Direct3DCreate9` (`DXVK_D3D9_OK` / `NULL` + `Release()`, `1/1`).
  - `@x87-fwait` (`2273ba1`): Replaced 19B `Low64Mask` with 6B `I64Const(0); I64x2ReplaceLane(1)`, 18B `ZeroVector` with 4B `EmitZeroVector`, and deduplicated `VAbs` in `Source/Interface/Core/JIT/VectorUnaryOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`d34ee3f`): Serialized `OpfsBlockWorker.js` `onmessage` RPCs + `reset` `truncate(0)` ordering, and added multi-page span eviction protection in `OpfsBlockDevice.js` (`10/10`).
  - `@public-ntfs` (`50e3ba3` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/ext4-large-read-coherence-runtime/` (`EXT4_LARGE_READ_COHERENCE_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`114/114`** Passed (`2.32 sec`, `0` fail); **Guest thunks**: `libstdc++ CLEAN` across 11 guest `.so`s, `Xwayland wl/xdg/libdecor missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=402.5 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2b/2a**: Pinned exact OPFS >1.85 GiB block read issue (`W35_NLS_STAT rc=-1 errno=2` inside guest even though `debugfs -R "stat usr/share/wine/nls/l_intl.nls"` confirmed `Inode: 7835`, `EXTENTS: (0-1):485671-485672` at ~1.85 GiB in `wine9-w35.ext4` -> inspect `mke2fs` image size / `OpfsBlockWorker` >1.8 GiB seeding in Wave 36).
  - **Phase 6 Median-of-5 (`bench-w35.json` vs `bench-baseline-w11.json`)**: `opfs_block_device_io` **`1220.83 MiB/s`** (`+66.81%`), `vulkan_bindgroup_cache_hit` **`506967.76 batches/s`**, `audio_pcm_ring_throughput` **`2725.36 MiB/s`**, `naga_spirv_bridge_compile` **`0.63 us/op`** (`-96.07%`), `wasm_js_boundary_latency` **`5.87 ns/call`** (`-57.21%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 36 — Vulkan 1.2/1.3 `pNext` Hardening, `libvulkan1` Apt Filter + `--prune-work-after-ext4`, `OpfsBlockWorker` Short-Write Guard, 4 GiB OPFS Cap & Chrome OPFS `FILE_ERROR_NO_SPACE` Root Cause
- **Commits**: `fex-wasm-jit` octopus (`6d20fa9`, `c904a72`, `d9694ad`, `06cccf8`) + 4 GiB OPFS cap follow-up; `HighCWu/distro` `fa60129`.
- **Worker Deliverables**:
  - `@code-cache` (`6d20fa9`): Hardened `HardenGuestFeatures2` & `HardenGuestProperties2` with `pNext` chain walking for Vulkan 1.2/1.3, Extended Dynamic State, Robustness2, and CustomBorderColor (`ThunkLibs/libvulkan/libvulkan_Guest.cpp`, `TestVulkanThunkBridge.cpp` `1/1`).
  - `@mntns-ioctl` (`c904a72`): Filtered `libvulkan1` in `resolve_apt_packages()` and added `--prune-work-after-ext4` in `scripts/assemble-wine-rootfs.py` (`19/19`).
  - `@x87-fwait` (`d9694ad`): Optimized `Source/Interface/Core/JIT/VectorSaturatingOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`06cccf8`): Added short-write exception guard on `syncHandle.write()` in `OpfsBlockWorker.js` and `assertFullWrite()` in `OpfsBlockDevice.js` (`11/11`); follow-up raised `MAX_DISK_BYTES` / `MAX_OPFS_DISK_BYTES` from 2 GiB to 4 GiB (`bundle_manifest.py`, `OpfsBlockDevice.js`, `fex-browser-runner.html`).
  - `@public-ntfs` (`fa60129` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/sparse-write-short-guard-runtime/`.
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`1.49 sec`); **Node tests**: **`116/116`** Passed (`2.61 sec`, `0` fail); **Guest thunks**: `libstdc++ check: CLEAN across 11 guest .so files`, `Xwayland wl/xdg/libdecor missing: []`, `gl/glX missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2b (`wine9-w36.ext4` `2112 MiB` with `dxvk-2.4.1`, `wineserver-wasm64`, `PRESEED_KERNEL32_OK`)**: `@remap-alias`'s new short-write guard caught the exact root cause of Wave 35's `l_intl.nls` issue: **`OpfsBlockWorker short write at 1946157056: wrote 4294967288 of 4194304 bytes`** (`4294967288 = 0xFFFFFFF8 = -8 = FILE_ERROR_NO_SPACE` from Chrome headless's ephemeral `user_data_dir` OPFS origin quota at `~1.81 GiB`) -> fix via `--user-data-dir` / `--unlimited-storage` or sparse-zero OPFS seeding in Wave 37.
  - **Phase 6 Median-of-5 (`bench-w36.json` vs `bench-baseline-w11.json`)**: `display_imports_blit` **`66385.32 GiB/s`** (`+664.73%`), `gpu_command_ring_throughput` **`3.67B packets/s`** (`+142.88%`), `naga_spirv_bridge_compile` **`0.63 us/op`** (`-96.12%`), `opfs_block_device_io` **`1066.57 MiB/s`** (`+45.74%`), `vulkan_bindgroup_cache_hit` **`538804.43 batches/s`**, `wasm_js_boundary_latency` **`5.86 ns/call`** (`-57.23%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, `LGPL_HITS=NONE`, all 5 resident swarm workers alive in `waiting`.

## Wave 32 — `PrivateCopy` `BorrowedFault` Eliminated (`0` Faults!), `Xwayland` Connected (`W32_XWAYLAND_ALIVE=1`), `VectorShiftOps` Opt & `GpuImports` MRU
- **Commits**: `fex-wasm-jit` octopus (`9016ed5`, `a0b2abd`, `6077a27`, `72d67b1`); `HighCWu/distro` `e5ad563` (local merged).
- **Worker Deliverables**:
  - `@code-cache` (`9016ed5`): Guarded `Thread->CurrentFrame->WasmAddressSpace` in `ContextImpl::GetWasmCodeManager` (`Source/Interface/Context/ContextRuntime.cpp`) so `PrivateCopy=1` borrowed fork children keep their isolated `ChildAddressSpace` across compiled Wasm blocks; added `as`/`parent_as` to `[fex-fork] BorrowedFault` (`GuestFork.cpp`) and regression tests (`TestBorrowedPrivateFork.cpp`).
  - `@mntns-ioctl` (`a0b2abd`): Extracted `stage_thunks()` in `scripts/assemble-wine-rootfs.py` and ran it AFTER `.deb` extraction, unlinking `.deb` SONAME symlinks before copying guest thunks (`libwayland-client.so.0`, `libvulkan.so.1`, `libEGL.so.1`, `libX11.so.6`, `libGL.so.1`), plus dev symlinks and `"Graphics"="wayland,x11"` default (`17/17`).
  - `@x87-fwait` (`6077a27`): Replaced 19B `V128Const(Low64Mask); V128And()` with 6B `EmitClearUpper64`, 18B `V128Const(ZeroVector)` with 4B `EmitZeroVector`, and elided shift-by-0 self-moves in `Source/Interface/Core/JIT/VectorShiftOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`72d67b1`): Added 1-entry MRU resource & context lookup caches and numeric `uniformLocations` keys in `runtime/private-gpu/GpuImports.js` (`12/12`).
  - `@public-ntfs` (`e5ad563` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/double-fork-exec-runtime/` (`DOUBLE_FORK_EXEC_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`110/110`** Passed (`2.54 sec`, `0` fail).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=276.8 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2a (`wine9-w32.ext4` + `Xwayland :0 -noreset -ac -shm` + `notepad.exe`)**:
    - **ZERO `[fex-fork] BorrowedFault: sig=11`** across all `services.exe` children!
    - **`W32_XWAYLAND_UP=1 W32_XWAYLAND_ALIVE=1`** (`Xwayland` connected cleanly to our `libwayland-client.so.0` guest thunk!), pinning the final `Xwayland` startup blocker: `XKB: Failed to compile keymap` / `Fatal server error: Failed to activate virtual core keyboard: 2` (`xkbcomp` execution / `-xkbdir` / `/var/lib/xkb` or missing `libX11` symbol for `xkbcomp`) -> fix in Wave 33.
  - **Phase 6 Median-of-5 (`bench-w32.json` vs `bench-baseline-w11.json`)**: `code_arena_module_cache` **`182919.19 publishes/s`**, `wasm_js_boundary_latency` **`5.36 ns/call`** (`-60.90%`), `naga_spirv_bridge_compile` **`0.62 us/op`** (`-96.17%`), `gpu_command_ring_throughput` **`3.68B packets/s`** (`+143.75%`), `display_imports_blit` **`75427.92 GiB/s`** (`+768.89%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 33 — `libX11.so.6` Real X11 Preserved, `wl_buffer.release`, `VectorBitMaskOps` Opt, `AudioImports` MRU & `vkcube` 370.4 fps
- **Commits**: `fex-wasm-jit` octopus (`79c9b59`, `acee16f`, `9e9e76f`, `6d413a4`); `HighCWu/distro` `0a84f9a` (local merged).
- **Worker Deliverables**:
  - `@mntns-ioctl` (`acee16f`): Preserved Ubuntu's real `libX11.so.6` when `--include-xwayland` / `libX11.so.6.*` exists, added `0o1777` `xkb/compiled` & `var/lib/xkb` dirs, and defaulted `"Graphics"="x11,wayland"` (`17/17`).
  - `@code-cache` (`79c9b59`): Added `wl_buffer.release` delivery on `wl_surface.commit` in `ThunkLibs/libwayland-client/libwayland-client_Guest.cpp` (`WaylandThunkBridge` `1/1`, `MISSING_WL=0`, `LIBSTDCPP_CNT=0`).
  - `@x87-fwait` (`9e9e76f`): Kept `i256Bit` low bitmask on Wasm operand stack and elided 128-bit `ResultMask` in `Source/Interface/Core/JIT/VectorBitMaskOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`6d413a4`): Added 1-entry MRU stream lookup cache & cached `sampleBytes` in `runtime/private-audio/AudioImports.js` (`5/5`).
  - `@public-ntfs` (`0a84f9a` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/popen-subshell-pipe-runtime/` (`POPEN_SUBSHELL_PIPE_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`111/111`** Passed (`2.69 sec`, `0` fail).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=370.4 (640x480)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2a (`wine9-w33.ext4` + `Xwayland :0 -noreset -ac -shm -geometry 800x600`)**: `Xwayland` passed Wayland connect and XKB init (`Xwayland wl/xdg/libdecor imports: 48, missing: []`), pinning exact stack trace `Xwayland+0x4c60d -> wl_proxy_marshal_flags -> libwayland-client_Guest -> Xwayland+0x4eaf8` (`Segmentation fault at address 0xffffffffffffffe8`, `-24` `container_of` on a NULL/unmatched proxy) for Wave 34.
  - **Phase 6 Median-of-5 (`bench-w33.json` vs `bench-baseline-w11.json`)**: `opfs_block_device_io` **`1237.87 MiB/s`** (`+69.14%`), `gpu_command_ring_throughput` **`4.23B packets/s`** (`+179.76%`), `naga_spirv_bridge_compile` **`0.62 us/op`** (`-96.19%`), `wasm_js_boundary_latency` **`5.65 ns/call`** (`-58.75%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 34 — Chrome 153 `Xwayland :0` + Wine 9.0 `notepad.exe` Live Rendering (`nonZero: 6357`), Non-Reentrant `wl_surface.commit` & `vkcube` `401.0 fps`
- **Commits**: `fex-wasm-jit` octopus (`a43e373`, `56a2a05`, `d297b4e`, `18c37d6`); `HighCWu/distro` `748e377`.
- **Worker Deliverables**:
  - `@code-cache` (`a43e373`): Removed re-entrant `FlushPendingGuestEvents` inside `wl_surface.commit` (`PROXY_SURFACE` opcode `6u`) and added `SyncWakePipeByRealDisplay()` wake-pipe arming in `ThunkLibs/libwayland-client/libwayland-client_Guest.cpp` (`WaylandThunkBridge` `1/1`), eliminating the `Xwayland` `0xffffffffffffffe8` (`-24`) segfault.
  - `@mntns-ioctl` (`56a2a05`): Recorded `preseededHasKernel32` and added `x86_64-windows` to `WINEDLLPATH` in `scripts/assemble-wine-rootfs.py` (`18/18`).
  - `@x87-fwait` (`d297b4e`): Added dead-result (`!DestinationLocal`) fast-path in `Source/Interface/Core/JIT/VectorBroadcastOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`18c37d6`): Added 1-entry MRU surface lookup cache (`getSurfaceFast`) and zero-alloc `retire()` in `runtime/private-display/DisplayImports.js` (`10/10`).
  - `@public-ntfs` (`748e377` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/unix-stream-poll-runtime/` (`UNIX_STREAM_POLL_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`113/113`** Passed (`2.74 sec`, `0` fail); **Guest thunks**: `libstdc++ check: CLEAN across 11 guest .so files`, `Xwayland wl/xdg/libdecor missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=401.0 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2a (`wine9-w34.ext4` + `Xwayland :0 -noreset -ac -shm -geometry 800x600` + `wine64 notepad.exe`)**:
    - **`W34_XWAYLAND_UP=1 W34_XWAYLAND_ALIVE=1`**, `xkbcomp` succeeded, ZERO `BorrowedFault: sig=11`, ZERO `Xwayland` segfault!
    - **`CANVAS_ACTIVE`**: `{'w': 640, 'h': 480, 'mw': 0, 'ds': 'surface #1: 640x480 (presents=2, fps=6.6, windows=1) scanout=canvas2d', 'nonZero': 6357}`, `PAGE_ERRORS: []`!
  - **Chrome 153 Wine 9.0 Check 2b (`dxvk_probe.exe`)**: Hit `failed to load /mnt/data/usr/lib/wine/../../share/wine/nls/l_intl.nls` & `XKB` on the second `opfsReset=1` invocation -> diagnose in Wave 35 alongside `xterm`/`zenity` & Phase 6 optimizations.
  - **Phase 6 Median-of-5 (`bench-w34.json` vs `bench-baseline-w11.json`)**: `naga_spirv_bridge_compile` **`0.61 us/op`** (`-96.23%`), `vulkan_bindgroup_cache_hit` **`504092.73 batches/s`**, `opfs_block_device_io` **`1035.61 MiB/s`** (`+41.51%`), `gpu_command_ring_throughput` **`3.46B packets/s`** (`+129.25%`), `wasm_js_boundary_latency` **`6.10 ns/call`** (`-55.48%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 35 — Vulkan 1.1/1.2 Extension Parity, Upgraded `dxvk_probe.exe`, `OpfsBlockWorker` RPC Serialization, `VectorUnaryOps` Opt & `vkcube` `402.5 fps`
- **Commits**: `fex-wasm-jit` octopus (`50ec6b9`, `c4d8642`, `2273ba1`, `d34ee3f`); `HighCWu/distro` `50e3ba3`.
- **Worker Deliverables**:
  - `@code-cache` (`50ec6b9`): Added `VK_KHR_maintenance1`, `VK_KHR_sampler_mirror_clamp_to_edge`, `VK_KHR_shader_draw_parameters`, and `VK_KHR_depth_stencil_resolve` to `fex_vkEnumerateDeviceExtensionProperties` (`ThunkLibs/libvulkan/VulkanBridgeRuntime.cpp`, `TestVulkanThunkBridge.cpp` `1/1`).
  - `@mntns-ioctl` (`c4d8642`): Upgraded `scripts/build-dxvk-probe.py` to invoke `D3D11CreateDevice` (`DXVK_D3D11_DEVICE_OK` / `ERR` + `Release()`) and `Direct3DCreate9` (`DXVK_D3D9_OK` / `NULL` + `Release()`, `1/1`).
  - `@x87-fwait` (`2273ba1`): Replaced 19B `Low64Mask` with 6B `I64Const(0); I64x2ReplaceLane(1)`, 18B `ZeroVector` with 4B `EmitZeroVector`, and deduplicated `VAbs` in `Source/Interface/Core/JIT/VectorUnaryOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`d34ee3f`): Serialized `OpfsBlockWorker.js` `onmessage` RPCs + `reset` `truncate(0)` ordering, and added multi-page span eviction protection in `OpfsBlockDevice.js` (`10/10`).
  - `@public-ntfs` (`50e3ba3` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/ext4-large-read-coherence-runtime/` (`EXT4_LARGE_READ_COHERENCE_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`114/114`** Passed (`2.32 sec`, `0` fail); **Guest thunks**: `libstdc++ CLEAN` across 11 guest `.so`s, `Xwayland wl/xdg/libdecor missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=402.5 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2b/2a**: Pinned exact OPFS >1.85 GiB block read issue (`W35_NLS_STAT rc=-1 errno=2` inside guest even though `debugfs -R "stat usr/share/wine/nls/l_intl.nls"` confirmed `Inode: 7835`, `EXTENTS: (0-1):485671-485672` at ~1.85 GiB in `wine9-w35.ext4` -> inspect `mke2fs` image size / `OpfsBlockWorker` >1.8 GiB seeding in Wave 36).
  - **Phase 6 Median-of-5 (`bench-w35.json` vs `bench-baseline-w11.json`)**: `opfs_block_device_io` **`1220.83 MiB/s`** (`+66.81%`), `vulkan_bindgroup_cache_hit` **`506967.76 batches/s`**, `audio_pcm_ring_throughput` **`2725.36 MiB/s`**, `naga_spirv_bridge_compile` **`0.63 us/op`** (`-96.07%`), `wasm_js_boundary_latency` **`5.87 ns/call`** (`-57.21%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, all 5 resident swarm workers alive in `waiting`.

## Wave 36 — Vulkan 1.2/1.3 `pNext` Hardening, `libvulkan1` Apt Filter + `--prune-work-after-ext4`, `OpfsBlockWorker` Short-Write Guard, 4 GiB OPFS Cap & Chrome OPFS `FILE_ERROR_NO_SPACE` Root Cause
- **Commits**: `fex-wasm-jit` octopus (`6d20fa9`, `c904a72`, `d9694ad`, `06cccf8`) + 4 GiB OPFS cap follow-up; `HighCWu/distro` `fa60129`.
- **Worker Deliverables**:
  - `@code-cache` (`6d20fa9`): Hardened `HardenGuestFeatures2` & `HardenGuestProperties2` with `pNext` chain walking for Vulkan 1.2/1.3, Extended Dynamic State, Robustness2, and CustomBorderColor (`ThunkLibs/libvulkan/libvulkan_Guest.cpp`, `TestVulkanThunkBridge.cpp` `1/1`).
  - `@mntns-ioctl` (`c904a72`): Filtered `libvulkan1` in `resolve_apt_packages()` and added `--prune-work-after-ext4` in `scripts/assemble-wine-rootfs.py` (`19/19`).
  - `@x87-fwait` (`d9694ad`): Optimized `Source/Interface/Core/JIT/VectorSaturatingOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@remap-alias` (`06cccf8`): Added short-write exception guard on `syncHandle.write()` in `OpfsBlockWorker.js` and `assertFullWrite()` in `OpfsBlockDevice.js` (`11/11`); follow-up raised `MAX_DISK_BYTES` / `MAX_OPFS_DISK_BYTES` from 2 GiB to 4 GiB (`bundle_manifest.py`, `OpfsBlockDevice.js`, `fex-browser-runner.html`).
  - `@public-ntfs` (`fa60129` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/sparse-write-short-guard-runtime/`.
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`1.49 sec`); **Node tests**: **`116/116`** Passed (`2.61 sec`, `0` fail); **Guest thunks**: `libstdc++ check: CLEAN across 11 guest .so files`, `Xwayland wl/xdg/libdecor missing: []`, `gl/glX missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 Check 2b (`wine9-w36.ext4` `2112 MiB` with `dxvk-2.4.1`, `wineserver-wasm64`, `PRESEED_KERNEL32_OK`)**: `@remap-alias`'s new short-write guard caught the exact root cause of Wave 35's `l_intl.nls` issue: **`OpfsBlockWorker short write at 1946157056: wrote 4294967288 of 4194304 bytes`** (`4294967288 = 0xFFFFFFF8 = -8 = FILE_ERROR_NO_SPACE` from Chrome headless's ephemeral `user_data_dir` OPFS origin quota at `~1.81 GiB`) -> fix via `--user-data-dir` / `--unlimited-storage` or sparse-zero OPFS seeding in Wave 37.
  - **Phase 6 Median-of-5 (`bench-w36.json` vs `bench-baseline-w11.json`)**: `display_imports_blit` **`66385.32 GiB/s`** (`+664.73%`), `gpu_command_ring_throughput` **`3.67B packets/s`** (`+142.88%`), `naga_spirv_bridge_compile` **`0.63 us/op`** (`-96.12%`), `opfs_block_device_io` **`1066.57 MiB/s`** (`+45.74%`), `vulkan_bindgroup_cache_hit` **`538804.43 batches/s`**, `wasm_js_boundary_latency` **`5.86 ns/call`** (`-57.23%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, `LGPL_HITS=NONE`, all 5 resident swarm workers alive in `waiting`.

## Wave 37 — Zero-Chunk OPFS Seeding + Detached-`ArrayBuffer` Fix, `--slim-rootfs` (`1600 MiB`), `VK_KHR_driver_properties`, `VectorMinMaxOps` Opt & Wine 9.0 `Xwayland` + `notepad.exe` + `vkcube` `331.1 fps`
- **Commits**: `fex-wasm-jit` octopus (`a3d8043`, `ae3668c`, `d56a850`, `b9c80db`) + detached-`ArrayBuffer` OPFS fix; `HighCWu/distro` `799ce3e`.
- **Worker Deliverables**:
  - `@remap-alias` (`a3d8043` + coordinator detached-`ArrayBuffer` fix): Skipped all-zero 4 MiB chunks in `OpfsBlockDevice.js` (`seedSkippedZeroChunks`), decoded `0xFFFFFFF8` as `FILE_ERROR_NO_SPACE (-8)` in `OpfsBlockWorker.js`, and captured `byteLength` BEFORE `ArrayBuffer` transfer in `workerCall` (`13/13`).
  - `@mntns-ioctl` (`ae3668c`): Added `--slim-rootfs` (pruning `doc`/`man`/`info`/`lintian` + hardlink-deduping identical `system32` DLLs while preserving DXVK DLLs) in `scripts/assemble-wine-rootfs.py` (`20/20`).
  - `@code-cache` (`d56a850`): Added `VK_KHR_driver_properties` to `fex_vkEnumerateDeviceExtensionProperties` (`ThunkLibs/libvulkan/VulkanBridgeRuntime.cpp`, `TestVulkanThunkBridge.cpp` `1/1`).
  - `@x87-fwait` (`b9c80db`): Generalized `IsDeadMinMaxResult`, replaced 18B `V128Const` bias with `I64Const; I64x2Splat`, and moved `EmitClearUpper64` to output in `Source/Interface/Core/JIT/VectorMinMaxOps.cpp` (`Emitter` + `ConditionalFlagBranch` `2/2`).
  - `@public-ntfs` (`799ce3e` on `HighCWu/distro`): Added pure generic Linux dual-arch `distro/sparse-zero-seek-runtime/` (`SPARSE_ZERO_SEEK_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`119/119`** Passed (`0` fail); **Guest thunks**: `libstdc++ CLEAN` across 11 `.so`s, `Xwayland wl/xdg/libdecor missing: []`, `gl/glX missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=331.1 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w37.ext4` `1600 MiB` on OPFS `worker-sync-access-handle`, `seedSkippedZeroChunks: 90`)**:
    - `W37_NLS_STAT rc=0 size=5546 errno=0`, `W37_XWAYLAND_UP=1 W37_XWAYLAND_ALIVE=1`, `xkbcomp` succeeded, ZERO `BorrowedFault`.
    - **Check 2a (`notepad.exe`)**: **`CANVAS_ACTIVE`** `{'w': 640, 'h': 480, 'nonZero': 4491}` (`presents=2, fps=9.9, windows=1`), `PAGE_ERRORS: []`.
    - **Check 2b (`dxvk_probe.exe`)**: Pinned two items for Wave 38: (1) `system.reg` had truncated lines from Pass 1 `wineboot --init` exiting before `wineserver64 -w`; (2) `munmap_chunk(): invalid pointer` during `dxvk_probe.exe`.
  - **Phase 6 Median-of-5 (`bench-w37.json` vs `bench-baseline-w11.json`)**: `display_imports_blit` **`70245.06 GiB/s`** (`+709.19%`), `gpu_command_ring_throughput` **`3.34B packets/s`** (`+121.11%`), `naga_spirv_bridge_compile` **`0.68 us/op`** (`-95.82%`), `opfs_block_device_io` **`1041.76 MiB/s`** (`+42.35%`), `vulkan_bindgroup_cache_hit` **`531808.53 batches/s`**, `wasm_js_boundary_latency` **`5.51 ns/call`** (`-59.78%`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, `LGPL_HITS=NONE`, all 5 resident swarm workers alive in `waiting`.

## Wave 38 — `IsSameOperand` Physical-Register Aliasing Fix, Clean `system.reg` Preseed, `vkcube` PASS (`433.3 fps`) & Wine 9.0 `notepad.exe` + `dxvk_probe` Triage
- **Commits**: `fex-wasm-jit` octopus `8e287c9` (`0f91b51`, `f2f184a`, `700e8e3`, `694a182`) + `IsSameOperand` fix (`IRCompiler.h`, `VectorCompareOps.cpp`, `VectorMinMaxOps.cpp`, `ALUOps.cpp`); `HighCWu/distro` `7db41ac`.
- **Root Cause & Fix (`IsSameOperand`)**: `OrderedNodeWrapper::ID()` (`NodeOffset / 20`) aliased up to 20 distinct `PhysicalRegister`s when `IsImmediate()` was set after register allocation, miscompiling `pcmpeqb`, `pminub`, and `sub` across distinct registers. Added `IsSameOperand(A, B)` in `IRCompiler.h` (checking `!IsInvalid()`, `GetImmediate()` when `IsImmediate()`, else `ClearKill()` + `operator==`) and updated `VectorCompareOps.cpp`, `VectorMinMaxOps.cpp`, and `ALUOps.cpp`.
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`0.08s`); **Node tests**: **`121/121`** Passed (`3.01s`, `0` fail); **Guest thunks**: `libstdc++ CLEAN` across 11 `.so`s, `Xwayland wl/xdg/libdecor missing: []`, `gl/glX missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:swiftshader+WebKit WebGL shader=naga presents=40 fps=433.3 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w38.ext4` `1600 MiB` on OPFS, `preseededSystemRegHasHeader: true`, `l_intl.nls` `5546` B)**:
    - `W38_NLS_STAT rc=0 size=5546 errno=0`, `W38_XWAYLAND_UP=1 W38_XWAYLAND_ALIVE=1`, ZERO `system.reg: Malformed value`, ZERO `munmap_chunk()`, ZERO `BorrowedFault`.
    - **Check 2a (`notepad.exe` + `KeyA`)**: **`CANVAS` `640x480` `nonZero=1`**, `MALFORMED_COUNT: 0`, `PAGE_ERRORS: []`.
    - **Check 2b-1 (`dxvk-wasm64`) & Check 2b-2 (`dxvk-x86`)**: Both exited `W38_DXVK_EXIT=53` (`wine: could not load kernel32.dll, status c0000135`, matching `preseededHasKernel32: false`) -> Wave 39 will seed `system32` PE DLLs / `WINEDLLPATH` lookup in `wineboot --init` + `assemble-wine-rootfs.py`.
  - **Phase 6 (`bench-w38.json`)**: `display_imports_blit` **`69393.18 GiB/s`**, `gpu_command_ring_throughput` **`3.76B packets/s`**, `naga_spirv_bridge_compile` **`0.61 us/op`**, `opfs_block_device_io` **`1136.53 MiB/s`**, `wasm_js_boundary_latency` **`5.59 ns/call`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation audit `CLEAN`, `LGPL_HITS=NONE`, all 5 resident swarm workers alive in `waiting`.

## Wave 39 — `kernel32.dll` 2-Pass Preseed (`preseededHasKernel32: true`), DXVK 2.x Vulkan Parities, `VectorOps` `IsSameOperand`, `vkcube` `293.3 fps` & `dxvk_probe.exe` Loading DXVK v2.4.1
- **Commits**: `fex-wasm-jit` octopus (`bf555be`, `d9c198c`, `b684b93`, `61852b0`) + `VectorOps.cpp` dedup `IsSameOperand` fix; `HighCWu/distro` `2268a6d` (`distro/unix-dgram-ancillary-runtime`).
- **Worker Deliverables**:
  - `@mntns-ioctl` (`bf555be`): Gated `.update-timestamp = "disable\n"` in `stage_preseed_prefix()` on BOTH `kernel32.dll` + valid `system.reg` header (`preseededDisableTimestamp` in manifest), verified Pass 1 staging without `--output-ext4` and DXVK `system32/` copy (`22/22` in `wine-rootfs-assembler.test.mjs`).
  - `@code-cache` (`d9c198c`): Added DXVK 2.x `Features2`/`Properties2` `pNext` (`VK_EXT_robustness2`, `VK_EXT_custom_border_color`, `VK_EXT_transform_feedback`, `VK_KHR_depth_stencil_resolve`, `VK_KHR_maintenance4`) + `VK_KHR_imageless_framebuffer` (`VulkanThunkBridge` `1/1`).
  - `@remap-alias` (`b684b93`): Added `VK_FORMAT_B10G11R11_UFLOAT_PACK32` (`rg11b10ufloat`) and `GPUBindGroupLayout`/`GPUPipelineLayout` cache (`pipelineLayoutCacheHits`/`Misses`) in `VulkanWebGPUExecutor.js` (`22/22`).
  - `@x87-fwait` (`61852b0` + dedup): Replaced `IsSameVectorNode` with `IsSameOperand`, folded same-operand `VXor`/`VSub`/`VAndn`/`VAnd`/`VOr`/`VBSL`, added `IsDeadVectorResult` + `EmitLaneVectorInput` in `Source/Interface/Core/JIT/VectorOps.cpp` (`0` `ID()` refs).
  - `@public-ntfs` (`2268a6d` on `HighCWu/distro`): Updated `distro/unix-dgram-ancillary-runtime/runtime.c` (`FIONREAD`, `getsockname`/`getpeername`, `shutdown(SHUT_WR)`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`1.90s`); **Node tests**: **`123/123`** Passed (`0` fail); **Guest thunks**: `libstdc++ CLEAN across 11 guest .so files`, `Xwayland wl/xdg/libdecor missing: []`, `gl/glX missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=293.3 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w39.ext4` `1600 MiB` on OPFS, `preseededHasKernel32: true`, `preseededSystemRegBytes: 1821284`, `preseededDisableTimestamp: true`, `l_intl.nls` `5546` B, `d3d11.dll` `4055054` B)**:
    - **Check 2b-1 (`dxvk-wasm64`)**: `wineserver-wasm64` + `wineboot` + `dxvk_probe.exe` loaded **`DXVK v2.4.1`** (`DXVK_D3D11_LOADED`, `Vulkan: Found vkGetInstanceProcAddr in winevulkan.dll @ 0x6ffffd944000`, `DXVK_D3D9_LOADED`), `PAGE_ERRORS: []`. Pinned `W39_XWAYLAND_UP=0 W39_XWAYLAND_ALIVE=0` -> `0024:err:vulkan:init_vulkan Failed to load Wine graphics driver supporting Vulkan.` / `Required Vulkan extension VK_KHR_surface not supported` -> Wave 40.
    - **Check 2b-2 (`dxvk-x86`) & Check 2a (`notepad.exe`)**: Also hit `W39_XWAYLAND_UP=0 W39_XWAYLAND_ALIVE=0`, `MALFORMED_COUNT: 0`, `PAGE_ERRORS: []`.
  - **Phase 6 (`bench-w39.json`)**: `wasm_js_boundary_latency` **`5.66 ns/call`**, `naga_spirv_bridge_compile` **`0.68 us/op`**, `gpu_command_ring_throughput` **`3.19B packets/s`**, `opfs_block_device_io` **`1022.50 MiB/s`**, `display_imports_blit` **`67683.15 GiB/s`**, `vulkan_bindgroup_cache_hit` **`509798.84 batches/s`**.
- **Cleanup & Isolation**: Restored persistent `96c859e` SDK closure in `.swarm-tmp/sdk-96c859e-store` (`gui-smoke-runtime` `vmlinux.wasm` valid), `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`, all 5 resident swarm workers alive in `waiting`.

## Wave 40 — Persistent `dabbc19` Kernel + `96c859e` SDK Alignment, `Xwayland` + `notepad.exe` Restored (`4833` px), `d3d11-present` Generator & `init_vulkan` Root Cause Pinned
- **Commits**: `fex-wasm-jit` octopus (`1e8de65`, `c21351f`, `37d77d5`, `58a69a0`). (`@public-ntfs` hit two 10m API stream timeouts and was cleanly paused/cancelled without `kill`.)
- **Worker Deliverables**:
  - `@mntns-ioctl` (`1e8de65`): Added `--mode d3d11-present` (`256x256` Win32 window + `D3D11CreateDeviceAndSwapChain` + `ClearRenderTargetView` + 6x `Present`, strictly L3 standalone) to `scripts/build-dxvk-probe.py` + `test/dxvk-probe.test.mjs` (`3/3`).
  - `@code-cache` (`c21351f`): Added `VK_FORMAT_R8G8B8A8_UNORM` (`37u`) to `fex_vkGetPhysicalDeviceSurfaceFormatsKHR` and hardened `fex_vkCreateSwapchainKHR` / `AcquireNextImageKHR` / `QueuePresentKHR` (`VulkanThunkBridge` `1/1`).
  - `@remap-alias` (`37d77d5`): Hardened `VulkanWebGPUExecutor.js` swapchain `VK_CMD_CLEAR_COLOR_IMAGE` / `BLIT_IMAGE` / `COPY_IMAGE` and `bgra8unorm`/`rgba8unorm` present paths (`23/23`).
  - `@x87-fwait` (`58a69a0`): Added `IsDeadVectorFloatResult`, removed redundant `EmitClearUpper64`, and eliminated scratch spills in `Source/Interface/Core/JIT/VectorFloatOps.cpp` (`0` `ID()` refs).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`1.03s`); **Node tests**: **`126/126`** Passed (`2.65s`, `0` fail); **Guest thunks**: rebuilt against `96c859e` SDK (`libstdc++ CLEAN across 11 guest .so files`, `Xwayland wl/xdg/libdecor missing: []`, `gl/glX missing: []`).
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=337.6 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w40.ext4` `1600 MiB`, `preseededHasKernel32: true`, `l_intl.nls` `5546` B, `dabbc19` `vmlinux.wasm`)**:
    - **Check 2a (`notepad.exe` + `KeyA`)**: **`W40_XWAYLAND_UP=1 W40_XWAYLAND_ALIVE=1`**, **`CANVAS` `640x480` `nonZero=4833`** (`sum=4235692`, `sample=[0, 28, 124, 255]`), `MALFORMED_COUNT: 0`, `PAGE_ERRORS: []`.
    - **Check 2b-1 (`dxvk-wasm64`)**: `W40_XWAYLAND_UP=1 W40_XWAYLAND_ALIVE=1`, `DXVK_D3D11_LOADED`, `DXVK v2.4.1`, `Found vkGetInstanceProcAddr in winevulkan.dll @ 0x6ffffd944000`, `DXVK_D3D9_LOADED`, `PAGE_ERRORS: []`; pinned exact blocker: **`0024:err:vulkan:init_vulkan Failed to load Wine graphics driver supporting Vulkan.`** -> `Required Vulkan extension VK_KHR_surface not supported` (`WINEDEBUG=+vulkan,+x11drv,+waylanddrv` + `user32` pre-init queued for Wave 41).
  - **Phase 6 (`bench-w40.json`)**: `wasm_js_boundary_latency` **`5.32 ns/call`**, `code_arena_module_cache` **`183381.76 publishes/s`**, `gpu_command_ring_throughput` **`3.60B packets/s`**, `opfs_block_device_io` **`1135.10 MiB/s`**, `display_imports_blit` **`69428.26 GiB/s`**, `vulkan_bindgroup_cache_hit` **`519716.21 batches/s`**.
- **Cleanup & Isolation**: Persistent `dabbc19` base kernel + `96c859e` SDK store in `.swarm-tmp/`, `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`.

## Wave 41 — `libX11` Visual/Error-Handler Exports, `--mode pe32-console`, `DisplayImports` Zero-Alloc & `dxvk_present.exe` Win32 Window Creation (`nonZero=4833`)
- **Commits**: `fex-wasm-jit` octopus (`1ed067a`, `8e0012c`, `cbd83b2`, `0d3574d`) + `ThunkLibs/libX11/libX11-guest.map`; `HighCWu/distro` `b98e6e9` (`distro/epoll-timer-pipe-stress-runtime`).
- **Worker Deliverables**:
  - `@mntns-ioctl` (`1ed067a`): Added `--mode pe32-console` (`0x014C` i386 PE32, `W41_PE32_WOW64_OK`) to `scripts/build-dxvk-probe.py` (`4/4` in `dxvk-probe.test.mjs`).
  - `@code-cache` (`8e0012c` + `libX11-guest.map`): Implemented & exported `XMatchVisualInfo`, `XVisualIDFromVisual`, `XDefaultVisual`, `XDisplayString`, `XScreenNumberOfScreen`, `XGetWindowAttributes`, `XSetErrorHandler`, `XSetIOErrorHandler` in `libX11_Guest.cpp` (`X11ThunkBridge` `1/1`).
  - `@remap-alias` (`cbd83b2`): Added `WeakMap` view caches and pre-allocated `rgbaBuffer`/`rgbaU32`/`rgbaSubarray` reuse in `runtime/private-display/DisplayImports.js` (`11/11`).
  - `@x87-fwait` (`0d3574d`): Added `IsDeadVectorFloatConvertResult` dead-store elision in `Source/Interface/Core/JIT/VectorFloatConvertOps.cpp` (`0` `ID()` refs).
  - `@public-ntfs` (`b98e6e9` on `HighCWu/distro`): Added dual-arch `distro/epoll-timer-pipe-stress-runtime/` (`EPOLL_TIMER_PIPE_STRESS_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`1.09s`); **Node tests**: `0` fail; **Guest thunks**: `libstdc++ CLEAN`, `Xwayland wl/xdg/libdecor missing: []`, `gl/glX missing: []`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=335.8 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w41.ext4` `1600 MiB`, `preseededHasKernel32: true`)**:
    - **Check 2b (`dxvk-present-wasm64`)**: `W41_XWAYLAND_UP=1 W41_XWAYLAND_ALIVE=1`, Win32 `CreateWindowExA` + `ShowWindow` rendered live X11 window (`CANVAS` `640x480` `nonZero=4833`, `sample=[0, 28, 124, 255]`), ZERO `init_vulkan` errors, `PAGE_ERRORS: []`; `dxvk_present.exe` exited `DXVK_PRESENT_FAIL` (`W41_DXVK_EXIT=1`) without DXVK init logs -> Wave 42 will print exact `HRESULT`/step in `dxvk_present.exe` + check `dxvk_probe.exe` `D3D11CreateDevice` with `CreateWindowExA` & `libX11` `XOpenDisplay`+`winex11`!
    - **Check 1c (`pe32-wasm64`)**: Booted Wine (`0058`/`0060`) cleanly, hit 180s watchdog right after `services.exe` (`>220s` needed or run `pe32_console.exe` directly after `wineboot` in Wave 42).
  - **Phase 6 (`bench-w41.json`)**: `gpu_command_ring_throughput` **`4.13B packets/s`**, `vulkan_bindgroup_cache_hit` **`528621.69 batches/s`**, `code_arena_module_cache` **`184475.81 publishes/s`**, `naga_spirv_bridge_compile` **`0.64 us/op`**, `audio_pcm_ring_throughput` **`2713.33 MiB/s`**, `opfs_block_device_io` **`1087.30 MiB/s`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`.

## Wave 42 — `vkEnumeratePhysicalDeviceGroups`, `OpfsBlockDevice` Batch/Fast-Path (`976.11 MiB/s`), `VectorFloatCompareOps` Opt & `dxvk_present` / `pe32` Root Causes Pinned
- **Commits**: `fex-wasm-jit` octopus (`be3adac`, `f8b6e5a`, `94f44f9`, `c43c7b3`); `HighCWu/distro` `d62cb5c` (`distro/futex-robust-list-runtime`).
- **Worker Deliverables**:
  - `@mntns-ioctl` (`be3adac`): Added step-by-step `DXVK_PRESENT_STEP*` + `GetLastError()`/`HRESULT` hex markers to `scripts/build-dxvk-probe.py` (`4/4` in `dxvk-probe.test.mjs`).
  - `@code-cache` (`f8b6e5a`): Implemented `fex_vkEnumeratePhysicalDeviceGroups` (`VkPhysicalDeviceGroupProperties`) and registered `vkEnumeratePhysicalDeviceGroups{,KHR}` in `VulkanBridgeRuntime.{h,cpp}` (`VulkanThunkBridge` `1/1`).
  - `@remap-alias` (`94f44f9`): Added aligned single-page MRU fast-path and consecutive page `readSpanFromOpfs` batching (`batchedReads`) in `OpfsBlockDevice.js` (`14/14`).
  - `@x87-fwait` (`c43c7b3`): Added `IsDeadVectorFloatCompareResult` and shared stack-based `EmitLaneCompareResult` in `Source/Interface/Core/JIT/VectorFloatCompareOps.cpp` (`0` `ID()` refs).
  - `@public-ntfs` (`d62cb5c` on `HighCWu/distro`): Added dual-arch `distro/futex-robust-list-runtime/` (`FUTEX_ROBUST_LIST_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: **`128/128`** Passed (`0` fail); **Guest thunks**: `libstdc++ CLEAN`, `Xwayland` missing `[]`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=286.3 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w42.ext4` `1600 MiB`, `preseededHasKernel32: true`)**:
    - **Check 2b (`dxvk-present-wasm64`)**: `W42_XWAYLAND_UP=1 W42_XWAYLAND_ALIVE=1`, desktop canvas `640x480` `nonZero=4833`, `PAGE_ERRORS: []`; pinned exact `CreateWindowExA` failure: **`DXVK_PRESENT_STEP1_HWND_ERR 0x00000583`** (`ERROR_CLASS_DOES_NOT_EXIST` in `build-dxvk-probe.py` `RegisterClassExA` -> switch to `"STATIC"` class or fix `WNDCLASSEXA` in Wave 43).
    - **Check 1c (`pe32-wasm64`)**: Wine invoked `experimental wow64 mode` (`0074:err:environ:init_peb starting L"C:\\pe32_console.exe" in experimental wow64 mode`) and pinned missing `i386-windows` WoW64 PE DLLs (`ShellExecuteEx failed:Internal error.`) -> Wave 43.
  - **Phase 6 (`bench-w42.json`)**: `code_arena_module_cache` **`210818.58 publishes/s`**, `opfs_coalesced_write_io` **`976.11 MiB/s`**, `gpu_command_ring_throughput` **`4.12B packets/s`**, `display_imports_blit` **`69604.21 GiB/s`**, `opfs_block_device_io` **`1005.85 MiB/s`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`.

## Wave 43 — `"STATIC"` Class Fix, `--include-wow64` Rootfs Support, WebGPU Swapchain/Descriptor Cache, `VectorFloatMinMaxOps` Opt & `nodrv_CreateWindow` / Pass-2 WoW64 Pinned
- **Commits**: `fex-wasm-jit` octopus (`a9e5d29`, `62c1db3`, `0e178f6`, `c5f7ab4`) + `TestAlsaThunkBridge.cpp` `#undef NDEBUG`; `HighCWu/distro` `a085c68` (`distro/memfd-seal-truncate-runtime`).
- **Worker Deliverables**:
  - `@mntns-ioctl` (`a9e5d29`): Replaced fragile `RegisterClassExA` in `scripts/build-dxvk-probe.py` (`--mode d3d11-present`) with Win32 built-in `"STATIC"` class + `ShowWindow(hwnd, 5)` and 6 alternating cyan/magenta `ClearRenderTargetView` + `Present` calls (`4/4` in `dxvk-probe.test.mjs`).
  - `@code-cache` (`62c1db3`): Added `--include-wow64` and `stage_wow64_pe()` to `scripts/assemble-wine-rootfs.py` (`23/23` in `wine-rootfs-assembler.test.mjs`).
  - `@remap-alias` (`0e178f6`): Added per-frame swapchain texture/view cache and reused `encoderDesc`/`targetsCache`/`blitBindGroupLayouts` in `runtime/private-gpu/VulkanWebGPUExecutor.js` (`24/24` in `vulkan-executor.test.mjs`).
  - `@x87-fwait` (`c5f7ab4`): Added `IsDeadVectorFloatMinMaxResult`, eliminated `WasmScratchLocal2` spills, and kept `v128` accumulator on stack in `Source/Interface/Core/JIT/VectorFloatMinMaxOps.cpp` (`0` `ID()` refs).
  - `@public-ntfs` (`a085c68` on `HighCWu/distro`): Added dual-arch `distro/memfd-seal-truncate-runtime/` (`MEMFD_SEAL_TRUNCATE_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`0.63 sec`); **Node tests**: **`131/131`** Passed (`0` fail); **Guest thunks**: `libstdc++ CLEAN`, `Xwayland` missing `[]`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=323.3 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w43.ext4` `1600 MiB`, `preseededHasKernel32: true`)**:
    - **Check 1 (`notepad-wasm64`)**: `W43_XWAYLAND_UP=1 W43_XWAYLAND_ALIVE=1`, desktop canvas `640x480` `nonZero=4833` (`sum=766760`), `PAGE_ERRORS: []`; `KeyA` ran before `notepad.exe` window painted (Wait for `sum != 766760` in Wave 44).
    - **Check 2a (`dxvk-present-wasm64`, 420s)**: `W43_XWAYLAND_UP=1 W43_XWAYLAND_ALIVE=1`, pinned **`0024:err:winediag:nodrv_CreateWindow L"The explorer process failed to start."`** -> `DXVK_PRESENT_STEP1_HWND_ERR 0x00000000` (`W43_DXVK_EXIT=1`) -> Wave 44 will diagnose `explorer.exe`/`winex11.drv` (`WINEDEBUG=+loaddll,+winediag,+x11drv` & test `FEX_USE_WASM64_WINESERVER=0` vs `1`).
    - **Check 2b (`dxvk-probe-wasm64`)**: Loaded `DXVK v2.4.1`, pinned `need_x=0` in `w43-wine-runner.c` (no `Xwayland :0`), causing `init_vulkan Failed` -> fix in Wave 44 runner.
    - **Check 3 (`pe32-wasm64`)**: Pinned Pass 2 (`--local-debs`) in `assemble-wine-rootfs.py` skipped `stage_wow64_pe()` (`staged_wow64_files = []`) -> fix Pass 1 to cache `libwine_*_i386.deb` in `debs/` and Pass 2 to extract `i386-windows` in Wave 44.
  - **Phase 6 (`bench-w43.json`)**: `wasm_js_boundary_latency` `11.22 ns/call`, `opfs_block_device_io` `634.99 MiB/s`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`.

## Wave 44 — Pass-2 `--include-wow64` Fix (`wow64PeFilesCount: 18`), `Sleep(300)` Retry, `GpuImports` `ringU32` Fast Decode, `ScalarFloatCompareOps` Opt & Wine `explorer.exe`/`winex11` Triage
- **Commits**: `fex-wasm-jit` octopus (`9e85251`, `ff76fee`, `d52cb84`, `2e74549`); `HighCWu/distro` `875f773` (`distro/eventfd-semaphore-runtime`).
- **Worker Deliverables**:
  - `@code-cache` (`9e85251`): Fixed Pass 2 `--local-debs --include-wow64` in `scripts/assemble-wine-rootfs.py` by downloading `libwine:i386` directly into `debs_dir` (`24/24` in `wine-rootfs-assembler.test.mjs`).
  - `@mntns-ioctl` (`ff76fee`): Added `Sleep(300)` 5x retry around `CreateWindowExA` in `scripts/build-dxvk-probe.py` (`4/4` in `dxvk-probe.test.mjs`).
  - `@remap-alias` (`d52cb84`): Cached `ctx.ringU32`, `slab.dv`, and `NOP` fast-skip in `runtime/private-gpu/GpuImports.js` (`13/13` in `gpu-imports.test.mjs`).
  - `@x87-fwait` (`2e74549`): Added `IsDeadScalarFloatCompareResult` and eliminated `WasmSystemVectorLocal` spills in `Source/Interface/Core/JIT/ScalarFloatCompareOps.cpp` (`0` `ID()` refs).
  - `@public-ntfs` (`875f773` on `HighCWu/distro`): Added dual-arch `distro/eventfd-semaphore-runtime/` (`EVENTFD_SEMAPHORE_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: 100% pass (`0` fail); **Guest thunks**: `libstdc++ CLEAN`, `Xwayland` missing `[]`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=304.7 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w44.ext4` `1600 MiB`, `includeWow64: True`, `wow64PeFilesCount: 18`)**:
    - **Check 1 (`notepad-wasm64`)**: `W44_XWAYLAND_UP=1 W44_XWAYLAND_ALIVE=1`, desktop canvas `640x480` `nonZero=4833` (`sum=766760`), `PAGE_ERRORS: []`.
    - **Check 2a/2b (`dxvk-present-wasm64` & `dxvk-probe-wasm64`)**: `W44_XWAYLAND_UP=1 W44_XWAYLAND_ALIVE=1`, loaded `DXVK v2.4.1` (`winevulkan.dll @ 0x6ffffd944000`), pinned `0024:err:winediag:nodrv_CreateWindow L"The explorer process failed to start."` and `0024:err:vulkan:init_vulkan Failed to load Wine graphics driver supporting Vulkan.` -> Wave 45 will isolate why `explorer.exe`/`winex11.drv` stopped starting after Wave 41/42 (`services.exe` timeout / `winex11.drv` load).
    - **Check 3 (`pe32-wasm64`)**: `wow64PeFilesCount: 18` staged in `i386-windows`, still hit `ShellExecuteEx failed:Internal error.` -> Wave 45 will check `i386-windows` vs `syswow64` DLL coverage (`18` core vs `explorer.exe` / `kernel32` deps).
  - **Phase 6 (`bench-w44.json`)**: `wasm_js_boundary_latency` **`5.79 ns/call`**, `opfs_block_device_io` **`1034.35 MiB/s`**, `gpu_command_ring_throughput` **`3.84B packets/s`**, `naga_spirv_bridge_compile` **`0.76 us/op`**, `display_buffer_reuse` **`2.03 x`**, `display_swizzle_throughput` **`4591.84 MiB/s`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`.

## Wave 45 — 5 `dlopen` X11 Libs for `winex11.so`, 32-File WoW64 PE Staging, `NagaSpirvBridge` Fast-Path, `VectorFloatRoundOps` Opt & `signalfd-mask-runtime`
- **Commits**: `fex-wasm-jit` octopus (`c3c7707`, `83cf315`, `43c8a83`, `4b4a1ba`); `HighCWu/distro` `a09f88c` (`distro/signalfd-mask-runtime`).
- **Worker Deliverables**:
  - `@code-cache` (`c3c7707`): Added `libxcomposite1`, `libxcursor1`, `libxfixes3`, `libxi6`, `libxinerama1` under `--include-xwayland`, raised `WOW64_MAX_FULL_BYTES` to `450 MiB` + expanded `WOW64_CORE_PE_FILES` + added `/usr/lib/i386-linux-gnu/wine/i386-windows` to `WINEDLLPATH` (`24/24` in `wine-rootfs-assembler.test.mjs`).
  - `@mntns-ioctl` (`83cf315`): Preserved `GetLastError()` across `Sleep(300)` retry loop in `scripts/build-dxvk-probe.py` (`4/4`).
  - `@remap-alias` (`43c8a83`): Tightened `hashSpirv53BitKey`, in-place `syncGlobalStats()`, and persistent `scratchPtr`/`Uint32Array` in `runtime/private-gpu/NagaSpirvBridge.js` (`9/9`).
  - `@x87-fwait` (`4b4a1ba`): Added `IsDeadVectorFloatRoundResult` and stack-only `EmitRoundOneLane`/`EmitSSEVectorFToI` in `Source/Interface/Core/JIT/VectorFloatRoundOps.cpp` (`0` `ID()` refs).
  - `@public-ntfs` (`a09f88c` on `HighCWu/distro`): Added dual-arch `distro/signalfd-mask-runtime/` (`SIGNALFD_MASK_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: 100% pass (`0` fail); **Guest thunks**: `libstdc++ CLEAN`, `Xwayland` missing `[]`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=197.8 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w45.ext4` `1600 MiB`, `includeWow64: True`, `wow64PeFilesCount: 32`)**:
    - **Check 1 (`notepad-wasm64`)**: `W45_XWAYLAND_UP=1 W45_XWAYLAND_ALIVE=1`, desktop canvas `640x480` `nonZero=4833` (`sum=766760`), `PAGE_ERRORS: []`.
    - **Check 2a/2b (`dxvk-present-wasm64` & `dxvk-probe-wasm64`)**: `W45_XWAYLAND_UP=1 W45_XWAYLAND_ALIVE=1`, still hit `0024:err:winediag:nodrv_CreateWindow L"The explorer process failed to start."` and `0024:err:vulkan:init_vulkan Failed to load Wine graphics driver supporting Vulkan.` even with all 5 X11 `dlopen` libs -> re-plan Wave 46 to isolate `explorer.exe`/`winex11` vs `winewayland` directly in native `bwrap` + `FEX` (`Wineserver` / `explorer.exe` / `WINEDLLOVERRIDES`).
    - **Check 3 (`pe32-wasm64`)**: Still hit `ShellExecuteEx failed:Internal error.` -> re-plan Wave 46 to test `pe32_console.exe` natively in `bwrap` with `wineboot --init` + `i386-windows`.
  - **Phase 6 (`bench-w45.json`)**: `wasm_js_boundary_latency` **`6.18 ns/call`**, `opfs_block_device_io` **`894.80 MiB/s`**, `gpu_command_ring_throughput` **`2.67B packets/s`**, `naga_spirv_bridge_compile` **`0.65 us/op`**, `display_buffer_reuse` **`2.06 x`**, `display_swizzle_throughput` **`4379.04 MiB/s`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`.

## Wave 46 — 32+64-Bit `zlib1.dll` Injection, 49-File WoW64 Staging, PE32 `.rdata` RW, `AudioImports` `hdrU32`, `VectorFloatIntegerOps` Opt & 3-Way Graphics Driver Triage
- **Commits**: `fex-wasm-jit` octopus (`c3fd28f`, `81d3cc8`, `1d77804`, `a772907`); `HighCWu/distro` `ac7f0df` (`distro/epoll-oneshot-wake-runtime`).
- **Worker Deliverables**:
  - `@code-cache` (`c3fd28f`): Updated `ensure_wine_zlib_dll()` and `wine-fast-run` to copy both 64-bit (`system32/zlib1.dll`) and 32-bit (`syswow64/zlib1.dll`), and expanded `is_core_wow64_pe()` (`api-ms-win-*`, `rundll32.exe`, `services.exe`, `winex11.drv`, `winewayland.drv`, `winevulkan.dll`, etc.; `24/24` in `wine-rootfs-assembler.test.mjs`).
  - `@mntns-ioctl` (`81d3cc8`): Updated `.rdata` characteristics to `0xC0000040` (`IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE`) in `scripts/build-dxvk-probe.py` (`4/4`).
  - `@remap-alias` (`1d77804`): Cached `stream.hdrU32` and power-of-2 bitmask wraparound in `runtime/private-audio/AudioImports.js` (`6/6`).
  - `@x87-fwait` (`a772907`): Added `IsDeadVectorFloatIntegerResult` and stack-only `EmitReplaceI32LaneOnStack` in `Source/Interface/Core/JIT/VectorFloatIntegerOps.cpp` (`0` `ID()` refs).
  - `@public-ntfs` (`ac7f0df` on `HighCWu/distro`): Added dual-arch `distro/epoll-oneshot-wake-runtime/` (`EPOLL_ONESHOT_WAKE_ALL_OK`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed; **Node tests**: 100% pass (`0` fail); **Guest thunks**: `libstdc++ CLEAN`, `Xwayland` missing `[]`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=219.6 (500x500)`, `PAGE_ERRORS: []`.
  - **Chrome 153 Wine 9.0 (`wine9-w46.ext4` `1600 MiB`, `includeWow64: True`, `wow64PeFilesCount: 49`)**:
    - **3-Way Graphics Comparison (`dxvk-present-wasm64` / `dxvk-present-x86ws` / `dxvk-present-wayland`)**: All 3 paths hit `0024:err:winediag:nodrv_CreateWindow L"The explorer process failed to start."`, proving the blocker is NOT `wineserver-wasm64` and NOT `Xwayland`, but a Wine `CreateProcess`/`explorer.exe` / `user32` initialization failure inside the assembled rootfs (`system32/zlib1.dll` or `explorer.exe` / `winex11` in `wineprefix`).
    - **`pe32-wasm64`**: Hit `ShellExecuteEx failed:Internal error.` (re-plan Wave 47 to inspect `explorer.exe` + `pe32_console.exe` directly).
  - **Phase 6 (`bench-w46.json`)**: `naga_spirv_bridge_compile` **`0.62 us/op`**, `display_buffer_reuse` **`2.06 x`**, `display_swizzle_throughput` **`4659.96 MiB/s`**, `audio_pcm_ring_throughput` **`2643.12 MiB/s`**, `vulkan_bindgroup_cache_hit` **`519407.94 batches/s`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`.

## Wave 47 — Native `pe32_console` PASS (`W41_PE32_WOW64_OK`), `DisplayImports` Fast Blit, `VectorFloatReciprocalOps` Opt, `prctl-name-subreaper-runtime` & `bench-w47`
- **Commits**: `fex-wasm-jit` octopus (`b5bf932`, `b78af5d`, `a3f97e8`, `5e0d855`); `HighCWu/distro` `7b841f9` (`distro/prctl-name-subreaper-runtime`).
- **Worker Deliverables**:
  - `@code-cache` (`b5bf932`): Ensured `ensure_wine_zlib_dll()` creates `system32`/`syswow64` and copies both 64+32-bit `zlib1.dll`, and guarded `cp -f` in `wine-fast-run` (`24/24` in `wine-rootfs-assembler.test.mjs`).
  - `@mntns-ioctl` (`b78af5d`): Increased `CreateWindowExA` retries to 20x500ms and appended `Direct3DCreate9(32)` (`DXVK_D3D9_OK`) in `scripts/build-dxvk-probe.py` (`4/4`).
  - `@remap-alias` (`a3f97e8`): Tightened `copyDirtyRectPixels` full-frame & aligned 32-bit `ABGR8888`/`ARGB8888`/`XRGB8888`/`RGBA8888` blits in `runtime/private-display/DisplayImports.js` (`11/11`).
  - `@x87-fwait` (`5e0d855`): Added `IsDeadVectorFloatReciprocalResult` and stack-only `v128` lowering in `Source/Interface/Core/JIT/VectorFloatReciprocalOps.cpp` (`0` `ID()` refs).
  - `@public-ntfs` (`7b841f9` on `HighCWu/distro`): Added dual-arch `distro/prctl-name-subreaper-runtime/` (`prctl-name-subreaper-runtime: ok`, `WASM64_COMPILE_OK`).
- **Verification**:
  - **Host CTest**: **`30/30`** Passed (`1.00s`); **Node tests**: 100% pass (`0` fail); **Guest thunks**: `libstdc++ CLEAN`, `Xwayland` missing `[]`.
  - **Chrome 153 `/usr/bin/vkcube --wsi wayland --c 20 --naga-wasm`**: **`RESULT: PASS`**, `gpu=webgpu:lovelace+WebKit WebGL shader=naga presents=40 fps=334.5 (500x500)`, `PAGE_ERRORS: []`.
  - **Native `bwrap` Preflight (`wine9-w47` rootfs)**: **`pe32_console.exe` -> `W41_PE32_WOW64_OK` (`NATIVE_PE32_RC=0`)**!
  - **Chrome 153 Wine 9.0 (`wine9-w47.ext4` `1600 MiB`, `includeWow64: True`, `wow64PeFilesCount: 49`)**:
    - **`pe32-wasm64`**: Using the identical ext4 that passed natively, FEX-Wasm64 hit `experimental wow64 mode` -> `ShellExecuteEx failed:Internal error.`, isolating the remaining WoW64 gap to FEX-Wasm64's x86-32 compatibility-mode segment switch (`CS=0x23` in `wow64cpu.dll`).
    - **`dxvk-present-wasm64` & `notepad-wasm64`**: `W47_XWAYLAND_UP=1`, `640x480` `nonZero=4833`; `services.exe` / `wineboot` was still running after the 60s `explorer.exe` prewarm (`0044:err:winediag:nodrv_CreateWindow` fired before `services.exe` finished).
  - **Phase 6 (`bench-w47.json`)**: `wasm_js_boundary_latency` **`5.35 ns/call`**, `opfs_block_device_io` **`1052.83 MiB/s`**, `gpu_command_ring_throughput` **`3.93B packets/s`**, `vulkan_bindgroup_cache_hit` **`524345.08 batches/s`**, `display_swizzle_throughput` **`4732.45 MiB/s`**, `gpu_submit_batch_latency` **`2.69 us/batch`**.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo audit `CLEAN`, `LGPL_HITS=NONE`.

### Wave 48 (2026-11-30) — Wine Autostart Service Trim, OPFS Scratch Optimization, `VectorFloatReductionOps` & `pipe2` Runtime
- **Octopus Merge**: `6cbe39e` (`fex-wasm-jit`), `868cc08` (`HighCWu/distro`).
  - `@public-ntfs` (`c1b8bb6`): `assemble-wine-rootfs.py` `disable_heavy_autostart_services()` rewriting `Start=dword:00000004` in `system.reg` + `winebus.sys,wineusb.sys,mountmgr.sys=` in `WINEDLLOVERRIDES` (`25/25` unit tests).
  - `@x87-fwait` (`2d9ad0d`): `build-dxvk-probe.py` `DXVK_PRESENT_STEP0_START` diagnostics.
  - `@code-cache` (`b3965b8`): `OpfsBlockWorker.js` growable scratch buffer (`15/15` unit tests).
  - `@remap-alias` (`6fc0f07`): `VectorFloatReductionOps.cpp` refactoring (`0` `ID()` refs, `IsSameOperand()`).
  - `@mntns-ioctl` (`868cc08`): `HighCWu/distro` `pipe2-nonblock-eagain-runtime`.
- **Verification**:
  - Host CTest `30/30`, Node `0` fail, 7 thunks `libstdc++ CLEAN`, `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w48.json` (5-round Node median vs `bench-baseline-w11.json`): `wasm_js_boundary_latency` `13.71 -> 5.97 ns/call` (`2.30x`), `opfs_block_device_io` `731.85 -> 943.95 MiB/s` (`1.29x`), `gpu_command_ring_throughput` `1.51B -> 4.23B packets/s` (`2.80x`), `naga_spirv_bridge_compile` `16.16 -> 0.68 us/op` (`23.7x`), `display_imports_blit` `8680.91 -> 70715.29 GiB/s` (`8.15x`).
  - Chrome 153 NVIDIA Lovelace: `vkcube` `PASS` (`293.5 fps`, `PAGE_ERRORS: []`); `dxvk-present-wasm64` & `notepad-wasm64` (`W48_XWAYLAND_UP=1 W48_XWAYLAND_ALIVE=1`, canvas `640x480` `nonZero=4833`, `sample=[0,28,124,255]`, `PAGE_ERRORS: []`, timed out at 300s during `wineboot --init`); `pe32-wasm64` hit `experimental wow64 mode` -> `ShellExecuteEx failed:Internal error.` (`W48_PE32_EXIT=1`, FEX-Wasm64 x86-32 `CS=0x23` segment switch boundary vs Native `bwrap` `W41_PE32_WOW64_OK` `PASS`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 49 (2026-11-30) — Service Autostart Fix (`preseededDisabledServices=13`), `vkcube` PASS, `wineserver-wasm64` `0.85s` Warmup & `pe32-wasm64` Trace
- **Octopus Merge**: `fex-wasm-jit` (`3a6cd12`, `42e81bf`, `1c8718d`, `0ab25f1` + `std::string_view` fix in `FloatIntegerOps.cpp`), `HighCWu/distro` `05219f3` (`fcntl-dupfd-cloexec-runtime`).
- **Verification**:
  - Host CTest `30/30`, Node `139/139` (`NAGA_SPV_WGSL_WASM`), 7 thunks `libstdc++ CLEAN`, `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w49.json` vs `bench-baseline-w11.json`: `display_imports_blit` `67828.005 GiB/s`, `gpu_command_ring_throughput` `4.35B packets/s`, `naga_spirv_bridge_compile` `0.726 us/op`, `opfs_block_device_io` `1061.832 MiB/s`, `wasm_js_boundary_latency` `5.671 ns/call`.
  - Chrome 153 Lovelace `vkcube --wsi wayland --c 20 --naga-wasm`: `PASS`, `Selected GPU 0: FEX WebGPU Bridge ICD, type: DiscreteGpu`, `PAGE_ERRORS: []`.
  - Native `bwrap` Preflight (`wine9-w49.ext4`, `preseededDisabledServices=13`): `W49_FAST_OK` + `W41_PE32_WOW64_OK`.
  - Chrome 153 Wine 9.0 (skipping `wineboot --init`): `wineserver-wasm64` warm in `0.85s`, `Xwayland :0` up in `3.32s`, `wineusb`/`winebus` fail-fast (`126`), `DXVK_PRESENT_STEP0_START` reached, `0024:err:winediag:nodrv_CreateWindow` (`The explorer process failed to start.`); `pe32-wasm64` trace pinned failure immediately after `load_wow64_ntdll loaded L"\??\C:\windows\syswow64\ntdll.dll" at 0x7bd10000` -> `ShellExecuteEx failed:Internal error.` (`W49_PE32_EXIT=1`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 50 (2026-11-30) — `wineUnixDrivers`, `DisplayImports` Rect Clamping, `FloatConditionOps` & `timerfd`
- **Octopus Merge**: `fex-wasm-jit` (`f173733`, `32754ba`, `97589cf`, `5a99254`), `HighCWu/distro` `7d1c980` (`timerfd-oneshot-runtime`).
- **Verification**:
  - Host CTest `30/30`, Node `0` fail, 7 thunks `libstdc++ CLEAN`, `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt, `bench-w50.json` generated.
  - Chrome 153 Lovelace (`wine9-w50.ext4`, `preseededDisabledServices=13`, `wineUnixDrivers=['winex11.so', 'winewayland.so']`): `wineserver-wasm64` `0.87s`, `Xwayland :0` `3.35s`, `DXVK_PRESENT_STEP0_START` reached, followed by `ShellExecuteEx failed: Not enough memory.` and `0034:err:winediag:nodrv_CreateWindow` (`The explorer process failed to start.`), with zero `+x11drv`/`+waylanddrv` trace lines.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 51 (2026-11-30) — Lean Daemon Overrides, `winex11.drv` + `XRandR 1.4` Live in Chrome 153
- **Octopus Merge**: `fex-wasm-jit` (`3a460e9`, `88e0621`, `c66c578`, `4a5573b` + `std::string_view` fix in `FusedFloatOps.cpp`), `HighCWu/distro` `2a6b447` (`sched-yield-affinity-runtime`).
- **Verification**:
  - Host CTest `30/30`, Node `0` fail, 7 thunks `libstdc++ CLEAN`, `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt, `bench-w51.json` generated.
  - Chrome 153 Lovelace: lean `WINEDLLOVERRIDES` (`services.exe,plugplay.exe,rpcss.exe,svchost.exe,winedevice.exe=`) eliminated `Not enough memory`. `winex11.drv` initialized cleanly on `Xwayland :0` (`XComposite`, `XRandR 1.4`, `Wine Adapter` `640x480`, `X11DRV_create_win_data` `win 0x5002a/400004` / `0x10032/400004`). `dxvk_present.exe` hit the 30s `nodrv_CreateWindow` timeout ~2s before `explorer.exe` finished initializing; `notepad-wasm64` had zero `nodrv_CreateWindow` errors.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 52 (2026-11-30) — `wine-desktop-warm`, `FlushFileBuffers`, `GpuImports` Guard, `ScalarFloatOps` & `clock_nanosleep`
- **Octopus Merge**: `fex-wasm-jit` (`d5d1d67`, `19c806a`, `5656fa0`, `cbd2b15`), `HighCWu/distro` `a2b11e1` (`clock-nanosleep-runtime`).
- **Verification**:
  - Host CTest `30/30`, Node `0` fail, 7 thunks `libstdc++ CLEAN`, `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt, `bench-w52.json` generated.
  - Chrome 153 Lovelace: `wineserver-wasm64` `0.88s`, `Xwayland :0` `3.59s`, `explorer.exe /desktop` 45s warmup -> `dxvk-present-wasm64` printed `DXVK_PRESENT_STEP0_START` then `0044:err:winediag:nodrv_CreateWindow` (`The explorer process failed to start.`); `notepad-wasm64` ran with zero `nodrv_CreateWindow` errors, canvas `640x480` `nonZero=4833`, `PAGE_ERRORS: []`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 53 (2026-11-30) — `wine-desktop-warm` Wrapper, `WS_VISIBLE`, `VulkanWebGPUExecutor` Clear Color, `ReducedFloatOps` & `RLIMIT_NOFILE`
- **Octopus Merge**: `fex-wasm-jit` (`3e42279`, `5fbd16e`, `84e46d5`, `aeb8e14` + `Context.IR.GetNode` fix in `ReducedFloatOps.cpp`), `HighCWu/distro` `2efcb2b` (`rlimit-nofile-runtime`).
- **Verification**:
  - Host CTest `30/30`, Node `0` fail, 7 thunks `libstdc++ CLEAN`, `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt, `bench-w53.json` generated.
- **Native `bwrap` Preflight**: `wine-desktop-warm cmd /c echo W53_DESKTOP_OK` -> `PASS`.
  - Chrome 153 Lovelace: `explorer.exe /desktop=shell,640x480` eliminated `nodrv_CreateWindow` completely in both `dxvk-present-wasm64` and `notepad-wasm64`; both reached `004c:err:explorer:initialize_display_settings Failed to initialize registry display settings for L"\\.\DISPLAY1".` (`nonZero=4833`, `PAGE_ERRORS: []`) and timed out at 240s before spawning child `dxvk_present.exe` / `notepad.exe`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 54 (2026-12-01) — `wine-wayland-run`, DXVK 60s Retry + Headless Fallback, `WaylandCompositor` Auto-Focus, `IntegerFloatOps` & `umask-chmod`
- **Octopus Merge**: `fex-wasm-jit` `e55868a` (`2dd2cf2`, `9aa2710`, `85b19b9`, `fcee0b1`), `HighCWu/distro` `77d0aca` (`umask-chmod-runtime`).
- **Verification**:
  - Host CTest `30/30` (`0.06 sec`), Node `147/147` (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`libstdc++ CLEAN`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w54.json` vs `bench-baseline-w11.json`: `display_imports_blit` `8680.91 -> 70209.15 GiB/s` (`+708.78%`), `gpu_command_ring_throughput` `1.51B -> 4.17B packets/s` (`+175.65%`), `naga_spirv_bridge_compile` `16.16 -> 0.69 us/op` (`-95.72%`), `opfs_block_device_io` `731.85 -> 977.52 MiB/s` (`+33.57%`), `wasm_js_boundary_latency` `13.71 -> 5.36 ns/call` (`-60.92%`).
  - Native `bwrap` Preflight (`wine9-w54.ext4`, `preseededDisabledServices=13`, `preseededSystemRegBytes=1821375`, `preseededHasKernel32=True`, `preseededDisableTimestamp=True`): `W54_FAST_OK`.
- **Chrome 153 Lovelace (`dxvk-wayland-wasm64`, `notepad-wayland-wasm64`, `dxvk-x11-x86ws`)**: `wineserver-wasm64` warmed in `0.85–0.86s`, `Xwayland :0` up in `2.27s`, `PAGE_ERRORS: []`. Pinned two fast-path bugs in `wine9-w54`: (1) `wine-wayland-run` invoked `grep` (missing in slimmed rootfs); (2) `wineserver: /tmp/wine-tSmIlO is not owned by you` (`mke2fs -d` packed `/tmp` under host UID `1000` instead of `0:0`, fixed by `chown("/tmp", 0, 0)` + root ownership in Wave 55).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 55 (2026-12-01) — `wine-wayland-run` POSIX Loop, `mke2fs -E root_owner=0:0`, `wl_output` v4, `ScalarFloatCompareOps` & `truncate-ftruncate`
- **Octopus Merge**: `fex-wasm-jit` `c5daa54` (`df7a369`, `b19d670`, `8b2e1fc`, `d843dc7`), `HighCWu/distro` `563a8cb` (`truncate-ftruncate-runtime`).
- **Verification**:
  - Host CTest `30/30`, Node `148/148` (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`THUNKS_7_LIBSTDCXX_CLEAN`, `Xwayland` `48/48` Wayland & `310/310` GL missing: `[]`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w55.json` vs `bench-baseline-w11.json`: `display_imports_blit` `8680.91 -> 68561.71 GiB/s` (`+689.80%`), `gpu_command_ring_throughput` `1.51B -> 4.05B packets/s` (`+168.14%`), `naga_spirv_bridge_compile` `16.16 -> 0.75 us/op` (`-95.33%`), `opfs_block_device_io` `731.85 -> 960.48 MiB/s` (`+31.24%`), `wasm_js_boundary_latency` `13.71 -> 5.56 ns/call` (`-59.42%`).
- Chrome 153 Lovelace (`wine9-w55.ext4`, `preseededDisabledServices=13`, `W55_OWNERS tmp_uid=0 prefix_uid=0`): `/tmp` ownership bug **FIXED** (`wineserver` started cleanly in all modes, `dxvk-x11-x86ws` reached `DXVK_PRESENT_STEP0_START` + `CANVAS 640x480 nonZero=4833`, `PAGE_ERRORS: []`). `dxvk-wayland-wasm64` and `notepad-wayland-wasm64` exited `127` at `/usr/local/bin/wine-wayland-run: 57: mv: not found` (only `mv` in `wine-wayland-run` remains to replace with POSIX `cat >` / `--graphics-drivers wayland` in Wave 56).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 56 (2026-12-01) — Zero-External-Cmd `wine-wayland-run`, 3-Retry DXVK Probe, `VulkanWebGPUExecutor` Clear-Only, `ScalarFloatMinMaxOps` & `symlink-readlink`
- **Octopus Merge**: `fex-wasm-jit` `578f3b0` (`6915d4c`, `2b408f2`, `018606e`, `bc8dd0b`), `HighCWu/distro` `a5ec082` (`symlink-readlink-runtime`).
- **Verification**:
  - Host CTest `30/30`, Node `149/149` (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`THUNKS_7_LIBSTDCXX_CLEAN`, `Xwayland` `48/48` Wayland & `310/310` GL missing: `[]`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w56.json` vs `bench-baseline-w11.json`: `display_imports_blit` `8680.91 -> 68630.24 GiB/s` (`+690.59%`), `gpu_command_ring_throughput` `1.51B -> 4.12B packets/s` (`+172.47%`), `naga_spirv_bridge_compile` `16.16 -> 0.79 us/op` (`-95.12%`), `opfs_block_device_io` `731.85 -> 994.71 MiB/s` (`+35.92%`), `wasm_js_boundary_latency` `13.71 -> 5.34 ns/call` (`-61.06%`).
  - Chrome 153 Lovelace (`wine9-w56.ext4`, `W56_OWNERS tmp_uid=0 prefix_uid=0`, `PAGE_ERRORS: []`):
    - `dxvk-wayland-wasm64`: `wine-wayland-run` executed cleanly with zero external commands; `004c` (`explorer.exe`) loaded `winewayland.drv` and bound all 8 Wayland globals (`wl_compositor` v4, `wl_shm` v1, `wl_seat` v5, `xdg_wm_base` v3, `wl_output` v4, `wl_subcompositor` v1, `wl_data_device_manager` v3, `wp_viewporter` v1), then `0024` (`dxvk_present.exe`) hit `nodrv_CreateWindow` (`DXVK_CREATEWIN_ERR=0x00000000`, `DXVK_D3D11_HEADLESS_ERR=0x80004005`, `W56_DXVK_EXIT=67` at `158.52s`).
    - `notepad-wayland-wasm64`: `004c` (`explorer.exe`) itself hit `004c:err:winediag:nodrv_CreateWindow` after `0054:err:ole:start_rpcss` (`W56_NOTEPAD_EXIT=1` at `175.93s`).
    - `dxvk-x11-x86ws`: `Xwayland :0` up in `2.29s`, `CANVAS 640x480 nonZero=4833`, `W56_DXVK_EXIT=67` at `160.48s` (`0024` hit `nodrv_CreateWindow` before `004c` finished `ole`/`x11drv` init).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 57 (2026-12-01) — `wine-desktop-warm` Wayland Support, DXVK Trace Markers, `VK_KHR_wayland_surface` Audit, `ScalarFloatRoundOps` & `link-unlink-rename`
- **Octopus Merge**: `fex-wasm-jit` `566571c` (`7ccb86a`, `6c8eed6`, `7c8bf60`, `58f234f`), `HighCWu/distro` `0fe0abc` (`link-unlink-rename-runtime`).
- **Verification**:
  - Host CTest `30/30`, Node `149/149` (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`THUNKS_7_LIBSTDCXX_CLEAN`, `Xwayland` `48/48` Wayland & `310/310` GL missing: `[]`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w57.json` vs `bench-baseline-w11.json`: `display_imports_blit` `8680.91 -> 71426.37 GiB/s` (`+722.80%`), `gpu_command_ring_throughput` `1.51B -> 3.95B packets/s` (`+161.29%`), `naga_spirv_bridge_compile` `16.16 -> 0.74 us/op` (`-95.45%`), `opfs_block_device_io` `731.85 -> 1163.18 MiB/s` (`+58.94%`), `wasm_js_boundary_latency` `13.71 -> 5.63 ns/call` (`-58.95%`).
  - Chrome 153 Lovelace (`wine9-w57.ext4`, `W57_OWNERS tmp_uid=0 prefix_uid=0`, `PAGE_ERRORS: []`):
    - Launching bare `explorer.exe` (`004c`) took `>120s` (`W57_EXPLORER_READY seen=0 t=121.23–121.27`), causing `004c` to spawn `0054` (`wayland_process_init` + 8 globals + `NtGdiCreateBitmap` x15) and `0064` (`winemenubuilder.exe`/`services.exe` error `8`), exhausting guest memory and hitting `nodrv_CreateWindow` (`W57_DXVK_EXIT=67` at `246.60s` / `W57_NOTEPAD_EXIT=1` at `210.01s`). Wave 58 will run `wine-desktop-warm` single-process `explorer.exe /desktop=shell,640x480 <app>` with `winemenubuilder.exe=` disabled so `wineboot` + `explorer` don't spawn extra processes.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 58 (2026-12-01) — `winemenubuilder` Disable, `--subsystem gui`, `wp_viewporter`/`wl_display_prepare_read` Audit, `ScalarFloatReciprocalOps` & `statfs-fstatfs`
- **Octopus Merge**: `fex-wasm-jit` `ba60867` (`340c65d`, `8edfa1a`, `fb463c9`, `f349a69` + `HasPendingGuestEventsLocked` fix in `libwayland-client_Guest.cpp`), `HighCWu/distro` `4b7deb8` (`statfs-fstatfs-runtime`).
- **Verification**:
  - Host CTest `30/30` (`0.06 sec`), Node `150/150` (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`THUNKS_7_LIBSTDCXX_CLEAN`, `Xwayland` `48/48` Wayland & `310/310` GL missing: `[]`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w58.json` vs `bench-baseline-w11.json`: `display_imports_blit` `8680.91 -> 70377.06 GiB/s` (`+710.71%`), `gpu_command_ring_throughput` `1.51B -> 3.58B packets/s` (`+136.68%`), `naga_spirv_bridge_compile` `16.16 -> 0.62 us/op` (`-96.14%`), `opfs_block_device_io` `731.85 -> 1048.47 MiB/s` (`+43.26%`), `wasm_js_boundary_latency` `13.71 -> 5.50 ns/call` (`-59.87%`).
  - Chrome 153 Lovelace (`wine9-w58.ext4`, `PAGE_ERRORS: []`, zero `ERROR_NOT_ENOUGH_MEMORY`):
    - `dxvk-wayland-desktop` and `notepad-wayland-desktop`: `004c` (`explorer.exe`) initialized `manage_desktop`, bound all 8 Wayland globals in `winewayland.drv`, spawned `C:\windows\system32\dxvk_present.exe` and `notepad.exe`, and entered `desktop message loop starting on hwnd 00000000C0000005`. Pinned exact blocker: right after `registry_handle_global` (`id=1..8`), `explorer` logged `004c:trace:explorer:load_graphics_driver display ... driver L"winex11.drv"` (meaning `winewayland.drv` returned failure from `wayland_process_init`, falling back to `winex11.drv` with `DISPLAY` unset -> `nodrv_CreateWindow` in `0058`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 59 (2026-12-01) — `wine-x11-run`, `DXVK_D3D9_CALL`, Xlib/Xcb Vulkan Tests & `ScalarIntegerFloatOps`
- **Octopus Merge**: `fex-wasm-jit` `be7731a` (`9bb72cd`, `544ad01`, `9f5e64a`, `0b3c44d`), `HighCWu/distro` `cbc64a9` (`distro/utimensat-mtime-runtime`).
- **Verification**:
  - Host CTest `30/30` (`0.07 sec`), Node full suite (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`THUNKS_7_LIBSTDCXX_CLEAN`, `Xwayland` `48/48` Wayland & `310/310` GL missing: `[]`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w59.json` vs `bench-baseline-w11.json`: `display_imports_blit` `8680.91 -> 63178.55 GiB/s` (`+627.79%`), `gpu_command_ring_throughput` `1.51B -> 4.05B packets/s` (`+168.02%`), `naga_spirv_bridge_compile` `16.16 -> 0.80 us/op` (`-95.03%`), `opfs_block_device_io` `731.85 -> 914.96 MiB/s` (`+25.02%`), `wasm_js_boundary_latency` `13.71 -> 6.16 ns/call` (`-55.07%`).
  - Chrome 153 Lovelace (`wine9-w59.ext4`, `preseededDisabledServices=13`, `wineUnixDrivers=['winex11.so', 'winewayland.so']`, `PAGE_ERRORS: []`):
    - `dxvk-x11-desktop`, `notepad-x11-desktop`, and `dxvk-x11-desktop-x86ws`: `004c` (`explorer.exe /desktop=shell,640x480`) successfully loaded `L"winex11.drv"`, initialized `XRandR 1.4` (`Wine Adapter` 640x480), mapped desktop window `0x10020/400006` (`640x480`, `MAX_CANVAS` `nonZero=4833`, `sample=[0,28,124,255]`), and created `0x30034/400008` + `0x1003a/400009`, then stalled at `sync_window_position win 0x30034/400008 pos 0,0,0x0 after 12 changes=4f serial=134` through the 240s timeout without spawning child `dxvk_present.exe` / `notepad.exe`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

### Wave 60 (2026-12-01) — `zxdg_output_manager_v1`, `libxkbcommon0`, 4000-Line Log, Timestamped Runner & `VectorFloatConvertOps`
- **Octopus Merge**: `fex-wasm-jit` `85ecd9a` (`1eb0a14`, `69a4151`, `ea0262c`, `45b75fe`), `HighCWu/distro` `288dbdf` (`distro/fchmodat-fchownat-runtime`).
- **Verification**:
  - Host CTest `30/30` (`0.07 sec`), Node full suite (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`THUNKS_7_LIBSTDCXX_CLEAN`, `Xwayland` `48/48` Wayland & `310/310` GL missing: `[]`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w60.json` vs `bench-baseline-w11.json`: `display_imports_blit` `8680.91 -> 67984.70 GiB/s` (`+683.15%`), `gpu_command_ring_throughput` `1.51B -> 3.44B packets/s` (`+127.82%`), `naga_spirv_bridge_compile` `16.16 -> 0.70 us/op` (`-95.67%`), `opfs_block_device_io` `731.85 -> 1120.45 MiB/s` (`+53.10%`), `wasm_js_boundary_latency` `13.71 -> 5.39 ns/call` (`-60.65%`).
  - Chrome 153 Lovelace (`wine9-w60.ext4`, `preseededDisabledServices=13`, `PAGE_ERRORS: []`):
    - `dxvk-wayland-direct` & `notepad-wayland-direct`: `explorer.exe` bound `zxdg_output_manager_v1` (id=`9`) and **loaded `L"winewayland.drv"` for the first time** (`[121.64]`, `[149.06]`), no longer falling back to `winex11.drv`; `0024` (`dxvk_present.exe`) still hit `nodrv_CreateWindow` because `0024` created its window `1.6s` after `004c` loaded `winewayland.drv`.
    - `dxvk-x11-desktop` & `notepad-x11-desktop`: `004c` (`explorer.exe /desktop=shell,640x480`) spawned `dxvk_present.exe` (`[156.81]`) and `notepad.exe`, entered `desktop message loop starting on hwnd 00000000C0000005` (`[162.86]` / `[198.70]`), yet child processes (`0058`, `0064`) still hit `nodrv_CreateWindow` (`L"The explorer process failed to start."`) and `init_vulkan` failed.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.


### Wave 61 (2026-12-01) — `wl_display_connect` Env Check, `wine-x11-run` `user.reg` Rewrite, WebGPU `high-performance` Probe & `FloatIntegerOps`
- **Octopus Merge**: `fex-wasm-jit` `5f9a0cf` (`08fc19a`, `8b04435`, `9bd744e`, `334c422`), `HighCWu/distro` `124d493` (`distro/truncate-ftruncate-runtime`).
- **Verification**:
  - Host CTest `30/30` (`1.16 sec`), Node full suite `152/152` (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`THUNKS_7_LIBSTDCXX_CLEAN`, `Xwayland` `48/48` Wayland & `310/310` GL missing: `[]`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w61.json` vs `bench-baseline-w11.json` (0 regressions): `display_imports_blit` `8680.91 -> 86280.06 GiB/s` (`+893.91%`), `gpu_command_ring_throughput` `1.51B -> 4.22B packets/s` (`+178.79%`), `naga_spirv_bridge_compile` `16.16 -> 0.76 us/op` (`-95.31%`), `opfs_block_device_io` `731.85 -> 1019.80 MiB/s` (`+39.35%`), `wasm_js_boundary_latency` `13.71 -> 10.06 ns/call` (`-26.65%`).
  - Chrome 153 Lovelace (`wine9-w61.ext4`, `preseededSystemRegBytes=91712`, `PAGE_ERRORS: []`):
    - **Hardware GPU Probe**: `GPU_STATUS` reported **`gpu=webgpu:lovelace (idle)`** across all 3 runs (`powerPreference: "high-performance"`).
    - **Pure X11 (`dxvk-x11-desktop`, `notepad-x11-desktop`)**: **ZERO** `0xfffffeb584b0` / `info[0]=8` faults (eliminated `winewayland.drv` hijacking), filled 640x480 canvas (`nonZero=307200`, `coloredCount=4833`), reached `load_graphics_driver driver L"winex11.drv"` -> `shellwindows_init` -> `start_rpcss`, then hit 280s watchdog (`W61_WINESERVER_WARM rc=127` fell back to x86 `wineserver64`).
    - **Wayland Root Cause (`dxvk-wayland-direct`)**: `+loaddll,+seh,+waylanddrv` pinned `0xffffff78255a` (`rdi=0`) immediately after `zxdg_output_manager_v1` `id=9` because `FlushPendingGuestEvents()` fired `wl_output.done()` before `zxdg_output` (`logical_position`/`logical_size`/`name`/`description`), causing `free_modref Unloaded module winewayland.drv` and dangling `0xfffffeb584b0`/`0xfffffeb63f60` (`info[0]=8`) pointers.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.


### Wave 62 (2026-12-01) — `zxdg_output` Ordering, `dxvk_present.exe` Staging, Vulkan WSI Hardening, `IntegerFloatConversion` & `preadv-pwritev`
- **Octopus Merge**: `fex-wasm-jit` `58d3118` (`b4ed5b3`, `3ab3a02`, `9b6a510`, `ce9dbab` + `<string>` include), `HighCWu/distro` `4c3f1eb` (`distro/preadv-pwritev-runtime`).
- **Verification**:
  - Host CTest `30/30` (`1.11 sec`), Node full suite `152/152` (`NAGA_SPV_WGSL_WASM`, `0` fail), 7 thunks rebuilt (`THUNKS_7_LIBSTDCXX_CLEAN`, `Xwayland` `48/48` Wayland & `310/310` GL missing: `[]`), `FEX`+`FEXServer` wasm64 & `gui-smoke-runtime` rebuilt.
  - `bench-w62.json` vs `bench-baseline-w11.json` (0 regressions): `display_imports_blit` `8680.91 -> 81067.95 GiB/s` (`+833.86%`), `gpu_command_ring_throughput` `1.51B -> 2.80B packets/s` (`+85.08%`), `naga_spirv_bridge_compile` `16.16 -> 0.97 us/op` (`-94.00%`), `opfs_block_device_io` `731.85 -> 971.63 MiB/s` (`+32.76%`), `wasm_js_boundary_latency` `13.71 -> 10.71 ns/call` (`-21.88%`).
  - Chrome 153 Lovelace (`wine9-w62.ext4`, `preseededSystemRegBytes=1821156`, `preseededDisabledServices=13`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`, `PAGE_ERRORS: []`):
    - **Pure X11 Breakthrough (`dxvk-x11-desktop`, `notepad-x11-desktop`)**: **ZERO** `0xfffffeb584b0` / `info[0]=8` faults; `004c` (`explorer.exe /desktop=shell,640x480`) loaded `winex11.drv`, mapped the 640x480 desktop (`desktop_wnd_proc`, `nonZero=307200`, `coloredCount=4833`), and **launched `dxvk_present.exe` (`pid 0058 tid 005c` at `285.45s`) and `notepad.exe` (`pid 0058 tid 005c` at `281.14s`)** right before hitting the `300s` `runtimeSeconds` cap (`wineboot --init` + verbose `+seh,+process` logging consumed `~276s`).
    - **`dxvk-wayland-direct` / `notepad-wayland-direct`**: `zxdg_output_manager_v1` `id=9` announced before `wl_output` `id=5`; `winewayland.so` still hit `0xffffff78255a` (`rdi=0`) after `wp_viewporter` `id=8`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo isolation `CLEAN`, `LGPL_HITS=NONE`.

## Wave 63 (Xwayland Focus/Swapchain Hardening & Chrome 153 `540s` X11 Root-Cause Pin)
- **Merged**: `fex-wasm-jit` `8858e00` (`@code-cache` `b78d1ed`, `@x87-fwait` `792f427`, `@public-ntfs` `1183188`, `@remap-alias` `6742c48`), `HighCWu/distro` `7b0ca58` (`@mntns-ioctl` `7b0ca58`, `fsync-fdatasync-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed (`1.20s`), Node full suite `154/154` passed (`0` fail), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round median Node benchmark (`bench-w63.json` vs `bench-baseline-w11.json`: `display_imports_blit` `+309.20%`, `gpu_command_ring_throughput` `+41.85%`, `naga_spirv_bridge_compile` `-92.60%`, `wasm_js_boundary_latency` `-18.86%`).
- **Chrome 153 NVIDIA Lovelace (`runtimeSeconds=540`, `wineserver-wasm64 -p 600`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - Built `/tmp/w63-wine-runner` with `--data-ext4` + `/mnt/data` `chroot` + `Xwayland :0` + `wine-desktop-warm` and verified BOTH `dxvk-x11-desktop` (`C:\windows\system32\dxvk_present.exe`) and `notepad-x11-desktop` (`notepad.exe`).
  - **Root-Cause Pin for 255s Hang After `t=285s`**: In BOTH runs, `wineboot` reported `002c:err:wineboot:process_run_key Error running cmd L"C:\\windows\\system32\\winemenubuilder.exe -a -r" (126)` and `002c:err:wineboot:start_services_process Couldn't start services.exe: error 126` (`~50–65s`), then `004c:err:system:NtUserChangeDisplaySettings Changing L"\\\\.\\DISPLAY1" display settings returned -2` + `004c:err:explorer:initialize_display_settings Failed to initialize registry display settings` (`284.79s` / `290.76s`), followed by complete stall at `surface #1: 640x480 (presents=1, windows=1) nonZero=4835 sum=769514` (`KEYA_CHANGED=False` at `+441.2s`). Error `126` (`ERROR_MOD_NOT_FOUND` on `winemenubuilder.exe`/`services.exe`) + `NtUserChangeDisplaySettings` `-2` (`DISP_CHANGE_BADMODE`) explains why desktop/app window creation stalled in Wave 63 (`--slim-rootfs` or missing `winedevice`/`explorer` display mode).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 64 (Wayland 20Hz `timerfd` + Vulkan 1.3 Upgrade + Direct `wine-x11-run` Chrome 153 Pin)
- **Merged**: `fex-wasm-jit` `09f0934` (`@code-cache` `9ab3637`, `@x87-fwait` `56f6759`, `@public-ntfs` `045b0ea`, `@remap-alias` `fb06635`), `HighCWu/distro` `6396c66` (`@mntns-ioctl` `6396c66`, `flock-lockf-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed (`1.16s`), Node full suite `155/155` passed (`0` fail), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle median Node benchmark (`bench-w64.json` vs `bench-baseline-w11.json`): **0 regressions** (`display_imports_blit` `+730.86%`, `gpu_command_ring_throughput` `+135.16%`, `naga_spirv_bridge_compile` `-93.33%`, `opfs_block_device_io` `+30.04%`, `wasm_js_boundary_latency` `-9.10%`).
- **Chrome 153 NVIDIA Lovelace (`runtimeSeconds=480`, `wineserver-wasm64 -p 600`, direct `wine-x11-run`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - `dxvk-x11-direct` reached `DXVK_PRESENT_STEP0_START` (`231.85s`), `DXVK: v2.4.1` (`320.12s`), `Vulkan: Found vkGetInstanceProcAddr in winevulkan.dll` (`324.13s`), `Built-in extension providers: Platform WSI / OpenVR / OpenXR` (`324.23s`), while both `dxvk-x11-direct` and `notepad-x11-direct` hit `nodrv_CreateWindow: Application tried to create a window, but no driver could be loaded / The explorer process failed to start` (`288.10s` / `332.13s`) due to `error 126` on `winemenubuilder.exe`/`services.exe` under `--slim-rootfs`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 65 (Vulkan 1.3 Device Queries, `winemenubuilder` Preseed Strip, Warm `explorer.exe` Timing Pin)
- **Merged**: `fex-wasm-jit` `9ccb15e` + `b323349` (`@x87-fwait` `cf9c86d`, `@public-ntfs` `741b693`, `@code-cache` `cfe59c7`, `@remap-alias` `33ba686`), `HighCWu/distro` `7520915` (`@mntns-ioctl` `7520915`, `getrlimit-setrlimit-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed (`1.15s` + `0.13s`), Node full suite `156/156` passed (`0` fail), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle median Node benchmark (`bench-w65.json` vs `bench-baseline-w11.json`): **0 regressions** (`display_imports_blit` `+481.96%`, `gpu_command_ring_throughput` `+13.43%`, `naga_spirv_bridge_compile` `-91.02%`, `opfs_block_device_io` `+17.19%`, `wasm_js_boundary_latency` `-22.28%`).
- **Chrome 153 NVIDIA Lovelace (`runtimeSeconds=580`, `wineserver-wasm64 -p 600`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - `winemenubuilder.exe` error `126` eliminated cleanly.
  - **Pinned exact timing race**: `explorer.exe /desktop=shell,640x480` took `~243–303s` to reach `manage_desktop` and `~261–321s` to load `winex11.drv`, whereas `w65-wine-runner`'s 240s warm timeout fired at `244s` (`EXPLORER_READY`), launching `dxvk_present.exe` and `notepad.exe` *before* `winex11.drv` initialized -> `nodrv_CreateWindow` + `init_vulkan: Failed to load Wine graphics driver supporting Vulkan`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 66 (`Xwayland` 100ms Timerfd + Vulkan Core Features/Extensions + `win32u` Desktop-Name Pin)
- **Merged**: `fex-wasm-jit` `07e5939` + `b39dd2f` (`@code-cache` `f98a77c`, `@x87-fwait` `a10db6d`, `@public-ntfs` `0935503`, `@remap-alias` `c54cd2d` reverted cleanly in `b39dd2f` after `SIGSEGV`), `HighCWu/distro` `334c1bb` (`@mntns-ioctl` `334c1bb`, `getrusage-times-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed (`1.27s` + `1.52s`), Node full suite `156/156` passed (`0` fail), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w66.json` vs `bench-baseline-w11.json`): `display_imports_blit` `+295.23%`, `gpu_command_ring_throughput` `+23.71%`, `naga_spirv_bridge_compile` `-92.07%`, `wasm_js_boundary_latency` `-17.44%`.
- **Chrome 153 NVIDIA Lovelace (`runtimeSeconds=600`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - **Root-Cause Pin**: `explorer.exe /desktop=shell,640x480` (`0044`) creates virtual desktop `"shell"`, so launching `dxvk_present.exe` (`0050`) separately via `wine-x11-run` targets `"Default"` desktop -> `0050:err:win:get_desktop_window failed to start explorer c00000e5` -> `nodrv_CreateWindow`. Running `explorer.exe /desktop=shell,640x480 <app>` (or `WINE_DESKTOP=shell`) puts the app directly on the `"shell"` desktop where `winex11.drv` is loaded.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 67 (`wl_shm_pool.resize` + `CLOCK_MONOTONIC` Callback + `Default` Desktop + Vulkan Limits/Formats)
- **Merged**: `fex-wasm-jit` `75f2709` (`@code-cache` `140c597`, `@public-ntfs` `351483c`, `@x87-fwait` `211e775`, `@remap-alias` `27513d7`), `HighCWu/distro` `3c49013` (`@mntns-ioctl` `3c49013`, `umask-stat-perm-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed (`1.36s`), Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w67.json` vs `bench-baseline-w11.json`): `display_imports_blit` `42255.108 GiB/s` (`+386.76%`), `gpu_command_ring_throughput` `2258.93M packets/s` (`+49.48%`), `naga_spirv_bridge_compile` `1.086 us/op` (`-93.28%`), `wasm_js_boundary_latency` `10.807 ns/call` (`-21.15%`).
- **Chrome 153 NVIDIA Lovelace (`runtimeSeconds=600`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - `dxvk-x11-desktop` and `notepad-x11-desktop` both mounted `ext4` cleanly (`preseededSystemRegBytes=1815502`, `preseededHasNotepad=true`), reached `surface #1: 640x480 (presents=1, fps=0.0, windows=1) scanout=canvas2d` (`nonZero=4833`, `sum=767573`, `hash=dc35d128`) at `+75s`, with `PAGE_ERRORS: []`.
  - **Diagnostic pin**: `w67_runner` stdout was not captured in `globalThis.__fexConsoleLog` after `EXT4-fs (vda)` (`presents=1` stayed static through `+585s`), so Wave 68 must route runner/app stdout explicitly to `/dev/hvc0` and diagnose why `Xwayland` / `wine-desktop-warm` stalled at `presents=1`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 68 (Live `stderr` Streaming, `MAP_SHARED` `wl_shm_pool`, `x11` Fast-Path, Vulkan WSI Audit & `WINE_DISABLE_BOOT` Pin)
- **Merged**: `fex-wasm-jit` `f58ea38` + `4d61f61` (`@code-cache` `77eccc0`, `@public-ntfs` `09d08ac`, `@x87-fwait` `3f6dc77`, `@remap-alias` `849e998`), `HighCWu/distro` `46ff0ee` (`@mntns-ioctl` `46ff0ee`, `getgroups-uid-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w68.json` vs `bench-baseline-w11.json`): `display_imports_blit` `39713.448 GiB/s` (`+357.48%`), `gpu_command_ring_throughput` `2249.88M packets/s` (`+48.89%`), `naga_spirv_bridge_compile` `1.204 us/op` (`-92.55%`), `wasm_js_boundary_latency` `10.343 ns/call` (`-24.54%`).
- **Chrome 153 NVIDIA Lovelace (`runtimeSeconds=600`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - Live `stderr` streaming via `globalThis.__fexConsoleLog` succeeded (`W68_RUNNER_START`, `W68_XWAYLAND_READY=1`, `[fex-wl] xdg_surface.configure id=13`, `wl_buffer.release id=20`, `wl_callback.done id=21 ts=50451`, `surface #1: 640x480 (presents=1, fps=0.0, windows=1) scanout=canvas2d`, `nonZero=5415`, `sum=839892`, `hash=b0306393`).
  - **Root-Cause Pin**: `WINE_DISABLE_BOOT=1` (setting `wineboot.exe=` in `WINEDLLOVERRIDES`) caused `[APP] 0024:err:environ:run_wineboot failed to start wineboot c0000135` at `+90s`, delaying `explorer.exe` (`003c`) until `+495s` (`NtUserChangeDisplaySettings -2` / `initialize_display_settings`) and starving `dxvk_present.exe` / `notepad.exe` before `585s`. Wave 69 must NOT set `WINE_DISABLE_BOOT=1` (preseeded `.update-timestamp = disable` already skips `wineboot` slow work while returning `0` cleanly!).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 69 (`1200s` Runner Cap, `250ms` Timerfd, Swapchain Caps & `900s` Wine Process Trace)
- **Merged**: `fex-wasm-jit` `ae391f8` (`@code-cache` `99946fa`, `@public-ntfs` `8db55cb`, `@x87-fwait` `26d2d84`, `@remap-alias` `4132069`), `HighCWu/distro` `22388f3` (`@mntns-ioctl` `22388f3`, `clock-nanosleep-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w69.json` vs `bench-baseline-w11.json`): `display_imports_blit` `35565.202 GiB/s` (`+309.69%`), `gpu_command_ring_throughput` `2099.43M packets/s` (`+38.93%`), `naga_spirv_bridge_compile` `1.241 us/op` (`-92.32%`), `wasm_js_boundary_latency` `11.783 ns/call` (`-14.03%`).
- **Chrome 153 NVIDIA Lovelace (`runtimeSeconds=900`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - `dxvk-x11-desktop` and `notepad-x11-desktop` both executed `wineboot --init` (`+90s..+300s`) -> `explorer.exe /desktop=Default,640x480` (`+375s`, `NtUserChangeDisplaySettings -2` at `+510s`) -> **spawned `C:\windows\system32\dxvk_present.exe` (`pid 0050 tid 0054`, `+615s`) and `C:\windows\system32\notepad.exe` (`pid 0050 tid 0054`, `+540s`)**.
  - `W69_WINESERVER_WARM=0` (`wineserver-wasm64` took >10s) and after spawning `dxvk_present.exe`/`notepad.exe`, no further `wl_surface_commit` or `DXVK_PRESENT_STEP0_START` appeared through `+870s`/`+720s` (`presents=1`, `nonZero=5415`, `hash=b0306393`). Wave 70 targets why `0054` (`dxvk_present.exe` / `notepad.exe`) stalls after `conhost.exe` (`0060`) and why `wineserver-wasm64` warm-up timed out at 10s.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 70 (Guest+Host `wl_shm_pool` Refcounting, Dual-Stream `dxvk_present.exe` & `wineboot` Wait Pin)
- **Merged**: `fex-wasm-jit` `c775737` (`@code-cache` `f4968a0`, `@x87-fwait` `0ac3d8c`, `@public-ntfs` `1bd8c44`, `@remap-alias` `1831c23`), `HighCWu/distro` `186caf6` (`@mntns-ioctl` `186caf6`, `sysinfo-uname-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w70.json` vs `bench-baseline-w11.json`): `display_imports_blit` `34796.225 GiB/s` (`+300.84%`), `gpu_command_ring_throughput` `2046.26M packets/s` (`+35.41%`), `naga_spirv_bridge_compile` `1.262 us/op` (`-92.19%`), `wasm_js_boundary_latency` `12.144 ns/call` (`-11.39%`).
- **Chrome 153 NVIDIA Lovelace (`runtimeSeconds=900`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - **Refcounting Verified**: `[XWAYLAND] [fex-wl] wl_surface_commit w=640 h=480 has_buf=1` (`+45s` / `+60s`, `surface #1: 640x480 (presents=1)`).
  - **Boot Bottleneck Pinned**: `W70_WINESERVER_WARM=0` (`wineserver-wasm64 -p 1200` still not ready in 20s) and `0024:err:environ:run_wineboot boot event wait timed out` burned **`480s` (`+0s..+480s`)** before `explorer.exe` (`0044`) loaded `winex11.drv` (`+750s`) and `uxtheme.dll` (`+840s`). Wave 71 must bypass the 480s `wineboot` wait (e.g. compare `FEX_USE_WASM64_WINESERVER=0` / check why `wineserver-wasm64 -p 1200` didn't create socket in 20s, and why `002c` `wineboot.exe` hung at `ole32.dll`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 71 (`--cpus 4` Boot, Pointer Frame + DXVK Props2 Audit & Xwayland/Wineserver Runner Pins)
- **Merged**: `fex-wasm-jit` `e4ac5c0` (`c17f203` octopus + `write(STDERR_FILENO)` host-thunk fix; `@public-ntfs` `fdfec85`, `@code-cache` `83ad418`, `@x87-fwait` `4a4c88e`, `@remap-alias` `2d89011`), `HighCWu/distro` `34fd48d` (`@mntns-ioctl` `34fd48d`, `getpriority-setpriority-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed (`0.55s`), Node full suite `155/155` passed (`0` fail), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w71.json` vs `bench-baseline-w11.json`): `display_imports_blit` `77821.554 GiB/s` (`+796.47%`), `gpu_command_ring_throughput` `3737.01M packets/s` (`+147.30%`), `naga_spirv_bridge_compile` `0.732 us/op` (`-95.47%`), `wasm_js_boundary_latency` `11.141 ns/call` (`-18.71%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `runtimeSeconds=900`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - **4-CPU Boot & Runner Pin**: `--cpus 4` booted all 4 CPUs (`Hello from cpu 1..3`) and entered `chroot("/mnt/data")` in ~20s, surfacing 3 exact runner/env pins in 23s (`dxvk` & `notepad`):
    1. `[XWAYLAND] could not connect to wayland server` (`w71_runner` unset `WAYLAND_DISPLAY` before spawning `Xwayland`; `Xwayland` needs `WAYLAND_DISPLAY=wayland-0` + `XDG_RUNTIME_DIR=/tmp`, whereas `wine-x11-run` unsets `WAYLAND_DISPLAY` for Wine).
    2. `[WINESERVER] execv: Exec format error` (`wineserver-wasm64` is a raw `.wasm` binary; inside FEX `chroot("/mnt/data")`, `execv` needs native wasm64 launch or `FEX_USE_WASM64_WINESERVER=0` / `/usr/lib/wine/wineserver64`).
    3. `[APP] /usr/local/bin/wine-desktop-warm: 27: sleep: not found` (`PATH` was not exported in `w71_runner`, so `wine-desktop-warm` could not resolve `/bin/sleep`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 72 (Native `.wasm` `execve` Delegation, `PATH`/`WAYLAND_DISPLAY` Fixes & `wineserver -f` Pin)
- **Merged**: `fex-wasm-jit` `65b6977` (`@code-cache` `a2a6b5f`, `@public-ntfs` `f2dc125`, `@x87-fwait` `4d437fb`, `@remap-alias` `29ee94f`), `HighCWu/distro` `34fd48d` (`@mntns-ioctl` re-verified `getrlimit-setrlimit-runtime`).
- **Gates**: Host CTest `30/30` passed (`1.47s`), Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w72.json` vs `bench-baseline-w11.json`): `display_imports_blit` `76777.358 GiB/s` (`+784.44%`), `gpu_command_ring_throughput` `2774.05M packets/s` (`+83.57%`), `naga_spirv_bridge_compile` `1.376 us/op` (`-91.48%`), `wasm_js_boundary_latency` `10.557 ns/call` (`-22.98%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `runtimeSeconds=900`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - `GuestExec.cpp` native `.wasm` `execve` delegation + `WAYLAND_DISPLAY=wayland-0` + `PATH` cut `Xwayland` ready to **`4.35–4.55s`**, `wineboot` to **`120s`**, `explorer.exe` (`NtUserChangeDisplaySettings -2`) to **`370–430s`**, and executed `wineserver-wasm64` natively — pinning `[WINESERVER] wineserver: fork: Function not implemented` because `-f` foreground flag was omitted (`wineserver -f -p` required!).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 73 (`wineserver -f -p`, `has_pending_damage` Re-Commit & 90s Pure X11 Root-Cause Pin)
- **Merged**: `fex-wasm-jit` `2901e1a` (`@public-ntfs` `a0eeef4`, `@code-cache` `9402509`, `@x87-fwait` `306e9a0`, `@remap-alias` `e1c0143`), `HighCWu/distro` `34fd48d` (`@mntns-ioctl` re-verified `getrusage-times-runtime`).
- **Gates**: Host CTest `30/30` passed (`1.31s`), Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w73.json` vs `bench-baseline-w11.json`): `display_imports_blit` `52150.292 GiB/s` (`+500.75%`), `gpu_command_ring_throughput` `2439.72M packets/s` (`+61.45%`), `naga_spirv_bridge_compile` `1.651 us/op` (`-89.78%`), `wasm_js_boundary_latency` `10.452 ns/call` (`-23.74%`).
- **Chrome 153 NVIDIA Lovelace Stage 1 (`--cpus 4`, 90s Pure X11 `XFillRectangle` Probe, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - **90s Isolation Probe**: Raw static X11 client connected to `Xwayland :0`, mapped `wid=0x200001` (`root=0x24a`), and drew 3 full-screen colored rectangles (`0xff2222`, `0x22ff22`, `0x2222ff`), staying at `presents=1` (`nonZero=0`, `hash=a8005dc5`); Wave 74 fixes the 9-vs-10-word `CreateWindow` length in the probe, drains `[XWAYLAND]` pipes live, and audits `WaylandBridgeRuntime` SHM re-commits + `Managed=N`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 74 (Stage 1 Pure X11 `PASS` on Chrome 153, `wineserver-wasm64 -f -p` Warm in 4.62s & `Managed=N`)
- **Merged**: `fex-wasm-jit` `5f701fc` (`@public-ntfs` `3ac5116`, `@code-cache` `7fbe4fb`, `@x87-fwait` `6dcc4f0`, `@remap-alias` `472f950`), `HighCWu/distro` `4ac4dd0` (`@mntns-ioctl` `4ac4dd0`, `getitimer-setitimer-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w74.json` vs `bench-baseline-w11.json`): `display_imports_blit` `74071.792 GiB/s` (`+753.27%`), `gpu_command_ring_throughput` `3424.02M packets/s` (`+126.58%`), `naga_spirv_bridge_compile` `0.732 us/op` (`-95.47%`), `wasm_js_boundary_latency` `11.118 ns/call` (`-18.88%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - **Stage 1 (`Xwayland :0` + raw X11 `CreateWindow` 9-word + `XFillRectangle`)**: **`STAGE1_X11_PASS!` at `50.0s`** (`nonZero=307200`, `sum=99225600`, `rgb=(78336000,10444800,10444800)`, `presents=2`, `fps=1.5`, `hash=2e884dc5`) — 100% proving `Xwayland -> libwayland-client -> fex_disp_v1 -> Canvas2D`!
  - **Stage 2 (`dxvk` & `notepad`, `600s`)**: `W74_WINESERVER_WARM=1` in **`4.59–4.62s`** (`wineserver-wasm64 -f -p`), yet `wine64` still spawned `/usr/lib/wine/wineserver64 -p0` (`pid=73`); `dxvk` exited `1` at `249.25s`, while `notepad` `explorer.exe` (`pid=82`) reached `X11DRV_XComposite_Init` and stayed `st=R` (`t=285s..557s`). Wave 75 fixes `wine64` `WINESERVER` reuse & pins `dxvk` exit `1` + `explorer` `st=R`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `LGPL_HITS=NONE`.

## Wave 75 (X11 `NoRes` / `UseXRandR=N` / `--no-desktop`, `WINELOADER` Direct Binary, Wayland Keyboard Focus & Vulkan Xlib WSI)
- **Merged**: `fex-wasm-jit` `3c12049` (`@public-ntfs` `f0f14e8`, `@code-cache` `cddecf0`, `@x87-fwait` `e4f09a7`, `@remap-alias` `d18b280`), `HighCWu/distro` `a1346ae` (`@mntns-ioctl` `a1346ae`, `getpgid-setpgid-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w75.json` vs `bench-baseline-w11.json`): `display_imports_blit` `50120.11 GiB/s` (`+477.36%`), `gpu_command_ring_throughput` `1879.48M packets/s` (`+24.37%`), `naga_spirv_bridge_compile` `1.470 us/op` (`-90.90%`), `wasm_js_boundary_latency` `11.981 ns/call` (`-12.58%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `360s`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - `W75_XWAYLAND_READY=1` in `3.30s`, `W75_WINESERVER_WARM=1` in `0.10s` (`W75_WINE_DIR[pre]=server-fe00-b8 sock=1`, `W75_WINE_DIR[post10s]=server-fe00-b8 sock=1`).
  - `notepad` (`disable_boot=1`) exited `1` at `199s`: even with `--no-desktop` and `WINELOADER=/usr/lib/wine/wine64`, `wine64` spawned `/usr/lib/wine/wineserver64 -p0` (`pid=73`) and `C:\windows\system32\explorer.exe /desktop` (`pid=77`), failing with `0024:err:environ:run_wineboot failed to start wineboot c0000135` and `0024:err:winediag:nodrv_CreateWindow L"The explorer process failed to start."`. `notepad_boot` (`disable_boot=0`) and `dxvk` (`disable_boot=1`) stalled at `presents=1` (`nonZero=0`, `EARLY_ABORT` at `180s` without stdout/pixel progress).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `FEX-wasm` clean (Rule 21), `LGPL_HITS=0`.

## Wave 76 (Live `/dev/console` Streaming, `wineserver-wasm64-fg`, Wayland Auto-Enter & Vulkan Shader/Draw Traces)
- **Merged**: `fex-wasm-jit` `cce1b9c` (`@public-ntfs` `2f0f070`, `@code-cache` `d8be793`, `@x87-fwait` `d9c4cf3`, `@remap-alias` `230db5a`), `HighCWu/distro` `0f388d7` (`@mntns-ioctl` `0f388d7`, `sysconf-fpathconf-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w76.json` vs `bench-baseline-w11.json`): `display_imports_blit` `76848.97 GiB/s` (`+785.26%`), `gpu_command_ring_throughput` `3567.75M packets/s` (`+136.10%`), `naga_spirv_bridge_compile` `0.732 us/op` (`-95.47%`), `wasm_js_boundary_latency` `6.625 ns/call` (`-51.66%`), `opfs_block_device_io` `938.55 MiB/s` (`+28.24%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `480s`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - Live `/dev/console` streaming verified `W76_PREFIX_STAT dev=fe00 ino=b8` == `server-fe00-b8`, `Xwayland` ready `3.00–5.80s`, `wineserver-wasm64 -f -p` warm `0.10–0.15s`.
  - Pinned exact premature trigger in `w76_runner`: `W76_EXPLORER_READY=1` fired at `45–47s` (fallback `e >= 40`) while `explorer.exe` (`0024`) was still sleeping on `wineboot` (`x11drv:get_work_area` only appeared at `145.8s` in `notepad` and `244.6s` in `dxvk`), causing `notepad` (`0034`) to hit the 60s `get_desktop_window` timeout (`exit=1` at `189s`) and `dxvk` to time out at `300s` before `explorer.exe` finished init. Wave 77 waits strictly for `x11drv:get_work_area` + settle before launching the app!
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `FEX-wasm` clean (Rule 21), `LGPL_HITS=0`.

## Wave 77 (Single `wineserver64`, Strict `explorer.exe` Ready Gate, Real Notepad Window & DXVK v2.4.1 Live Execution on Chrome 153)
- **Merged**: `fex-wasm-jit` `a6d525f` (`@public-ntfs` `216a22c`, `@code-cache` `5b5e611`, `@x87-fwait` `8673857`, `@remap-alias` `7d88f1a`), `HighCWu/distro` `54833e0` (`@mntns-ioctl` `54833e0`, `getuid-geteuid-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` fail, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w77.json` vs `bench-baseline-w11.json`): `display_imports_blit` `72982.69 GiB/s` (`+740.73%`), `gpu_command_ring_throughput` `2154.48M packets/s` (`+42.57%`), `naga_spirv_bridge_compile` `1.175 us/op` (`-92.73%`), `wasm_js_boundary_latency` `11.417 ns/call` (`-16.70%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `660s`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - **`notepad.exe` Real Window Rendered**: `W77_EXPLORER_READY=1` (`188s`) -> `notepad.exe` rendered real window pixels on Canvas2D (**`nonZero=65176`, `sum=45507221`, `uniq=64`, `presents=2`, `hash=4ea3bc01`, `damage 456x143`**); `KeyA` click at `(320, 240)` missed the `y<143` window & needs `fex-browser-runner.html` input check in Wave 78.
  - **Official DXVK v2.4.1 Live Execution**: `DXVK_CREATEWIN_OK`, `DXVK_PRESENT_HWND_OK`, `DXVK_D3D11_LOAD_OK`, `DXVK_SWAPCHAIN_CALL`, `[fex-vk] vkCreateInstance rc=0`, and **`DXVK_D3D9_OK`**; D3D11 device creation returned `0x80070057` (`D3D11InternalCreateDevice: Minimum required feature level D3D_FEATURE_LEVEL_9_1 not supported`). Wave 78 fixes Vulkan 1.3 feature/property reporting & `KeyA` focus!
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `FEX-wasm` clean (Rule 21), `LGPL_HITS=0`.

## Wave 78 (`activeInputRings` Multi-Ring Broadcast, Vulkan Limits/Features/1.2 Hardening, `CacheMemoryOps` Opt & `getpid-getppid-runtime`)
- **Merged**: `fex-wasm-jit` `6db71ee` (`@public-ntfs` `83ac3f6`, `@x87-fwait` `aee7351`, `@code-cache` `55ee543`, `@remap-alias` `87a3a44`), `HighCWu/distro` `97068ce` (`@mntns-ioctl` `97068ce`, `getpid-getppid-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `155/155` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w78.json` vs `bench-baseline-w11.json`): `display_imports_blit` `48773.21 GiB/s` (`+461.84%`), `gpu_command_ring_throughput` `2632.23M packets/s` (`+74.19%`), `naga_spirv_bridge_compile` `1.13 us/op` (`-93.03%`), `wasm_js_boundary_latency` `10.50 ns/call` (`-23.36%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `660s`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - **`notepad.exe` + `KeyA`**: `NOTEPAD_PAINTED` (`t=379.8s`, `nonZero=65176`, `presents=2`, `bbox=(0,0)-(455,142)`, `hash=8c5794c5`); `activeInputRings` broadcast confirmed `pushDelta=30` (`0 -> 30`) on bbox click `(204.8,92.3)` + 12x `KeyA`, yet `KEYA_CHANGED=False` (Wave 79 will trace Wayland/Xwayland input delivery).
  - **Official DXVK v2.4.1 (`dxvk_present.exe`)**: `W78_EXPLORER_READY=1` (`152s`) -> `DXVK_CREATEWIN_OK`, `DXVK_PRESENT_HWND_OK`, `DXVK_D3D11_LOAD_OK`, `DXVK_SWAPCHAIN_CALL`, `[fex-vk] vkCreateInstance rc=0`, **`DXVK_D3D9_OK`**, `DXVK_CANVAS` (`nonZero=10224`, `sum=5534467`, `uniq=107`, `presents=2`, `hash=338136c5`); D3D11 still returned `0x80070057` (`Minimum required feature level D3D_FEATURE_LEVEL_9_1 not supported`). Wave 79 will audit DXVK's exact `D3D_FEATURE_LEVEL_9_1` Vulkan checks (`vkGetPhysicalDeviceFeatures2` / `Properties2` / `QueueFamilyProperties` / `FormatProperties` / device extensions).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `FEX-wasm` clean (Rule 21), `LGPL_HITS=0`, `DISTRO_CLEAN_OK`.

## Wave 79 (`BTN_LEFT`/`50ms` Wake Pipe, `TransformFeedbackEXT` Features/Props, `BitOps` Opt & `getgid-getegid-runtime`)
- **Merged**: `fex-wasm-jit` `079688f` (`@x87-fwait` `6728511`, `@code-cache` `f67e791`, `@public-ntfs` `f978ab9`, `@remap-alias` `bfd7f2f`), `HighCWu/distro` `d8c67b5` (`@mntns-ioctl` `d8c67b5`, `getgid-getegid-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `155/155` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w79.json` vs `bench-baseline-w11.json`): `display_imports_blit` `53077.47 GiB/s`, `gpu_command_ring_throughput` `2623.86M packets/s`, `naga_spirv_bridge_compile` `1.36 us/op`, `code_arena_module_cache` `101251.83 publishes/s`.
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `660s`, `PAGE_ERRORS: []`, `GPU_STATUS=gpu=webgpu:lovelace (idle)`)**:
  - **`notepad.exe` + `KeyA`**: `NOTEPAD_PAINTED` (`t=470.2s`, `nonZero=65176`, `presents=2`, `rings=1`, `bbox=(0,0)-(455,142)`, `hash=8c5794c5`), `pushDelta=30`, `KEYA_CHANGED=False`; `[XWAYLAND]` showed zero `[fex-wl] ForwardKeyboardKey` / `ForwardPointerButton` lines, pinning that `Xwayland` is not polling `PollDisplayEvents` / `activeInputRings` (Wave 80 will inspect why `Xwayland` didn't receive `sharedInputRing` events).
  - **Official DXVK v2.4.1 (`dxvk_present.exe`)**: `W79_EXPLORER_READY` -> `DXVK_CREATEWIN_OK`, `DXVK_PRESENT_HWND_OK`, `DXVK_D3D11_LOAD_OK`, `DXVK_SWAPCHAIN_CALL`, `[fex-vk] vkCreateInstance rc=0`, `DXVK_D3D9_OK`, `DXVK_CANVAS` (`nonZero=10224`, `sum=5534467`, `uniq=107`, `presents=2`, `hash=338136c5`); `DXVK_LOG_LEVEL=info` showed `D3D11InternalCreateDevice: Maximum supported feature level: 0` (`D3D_FEATURE_LEVEL_9_1 not supported`, `0x80070057`), pinning that `DxvkAdapter::checkFeatureSupport` returned `false` (Wave 80 will trace `fex_vkGetPhysicalDeviceFeatures2` / `winevulkan` struct copy & `checkFeatureSupport` fields).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `FEX-wasm` clean (Rule 21), `LGPL_HITS=0`, `DISTRO_CLEAN_OK`.

## Wave 80 (DXVK v2.4.1 D3D11 Feature Level + `VkDevice` Creation Breakthrough, `display_init` 37-Ring Broadcast & `umask-chmod-fchmod-runtime`)
- **Merged**: `fex-wasm-jit` `7a0e2d9` (`@x87-fwait` `0928b14`, `@code-cache` `62caf52`, `@public-ntfs` `dfbde8e`, `@remap-alias` `46bf49c`), `HighCWu/distro` `62fbd7d` (`@mntns-ioctl` `62fbd7d`, `umask-chmod-fchmod-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `156/156` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-round idle benchmark (`bench-w80.json` vs `bench-baseline-w11.json`): `display_imports_blit` `56583.89 GiB/s`, `gpu_command_ring_throughput` `2707.45M packets/s`, `naga_spirv_bridge_compile` `1.24 us/op`, `code_arena_module_cache` `107110.82 publishes/s`, `vulkan_bindgroup_cache_hit` `297397.15 batches/s`.
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `660s`, `PAGE_ERRORS: []`)**:
  - **Official DXVK v2.4.1 (`dxvk_present.exe`) Major Breakthrough**: Completely passed D3D11 Feature Level check (`0x80070057` eliminated!), created `VkDevice` + `DxvkDevice` + `naga`, and reached `DxvkSubmissionQueue` (`DXVK_CANVAS nonZero=10224`, `presents=2`, `hash=338136c5`); pinned next exact blocker at `[fex-vk-host] vkQueueSubmit failed rc=-9 cmdbufs=2` -> `DxvkSubmissionQueue: Command submission failed: VK_ERROR_INITIALIZATION_FAILED` -> `Failed to create global buffer: size: 4194304 usage: 19b7 type: 1`.
  - **`notepad.exe` + `KeyA`**: `NOTEPAD_PAINTED` (`t=478.8s`, `nonZero=65176`, `presents=2`, `rings=37`, `bbox=(0,0)-(455,142)`, `hash=8c5794c5`), `pushDelta=1110` (`30 * 37` rings), `KEYA_CHANGED=False`; zero `[fex-wl] ForwardKeyboardKey` / `ForwardPointerButton` lines in `[XWAYLAND]`, pinning that `Xwayland` is not draining `wl_display_get_fd()` / `PollDisplayEvents()`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, 4-repo clean, `FEX-wasm` clean (Rule 21), `LGPL_HITS=0`, `DISTRO_CLEAN_OK`.

## Wave 81 (Vulkan `recursive_mutex` + 8 MiB Staging + `-EBADF` Context Rebind/Replay, WebGPU 5s Prewarm, Wayland `timerfd` Re-Arm & `dup-dup2-dup3-runtime`)
- **Merged**: `fex-wasm-jit` `5313364` (`@x87-fwait` `6d7c766`, `@code-cache` `3f536da`, `@public-ntfs` `89c5fb3`, `@remap-alias` `0cd97e5`), `HighCWu/distro` `747fdf1` (`@mntns-ioctl` `747fdf1`, `dup-dup2-dup3-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `157/157` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `HOST_THUNKS_STDERR_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-sample idle benchmark (`bench-w81.json` vs `bench-baseline-w11.json`): `display_imports_blit` `43545.85 GiB/s` (`+401.63%`), `gpu_command_ring_throughput` `2326.81M packets/s` (`+53.98%`), `naga_spirv_bridge_compile` `1.51 us/op` (`-90.66%`), `wasm_js_boundary_latency` `11.20 ns/call` (`-18.32%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `660s`, `PAGE_ERRORS: []`)**:
  - **WebGPU Prewarm Restored**: `GPU_STATUS` reported **`gpu=webgpu:lovelace (idle)`** across both runs (`5000ms` timeout + `powerPreference: "high-performance"`).
  - **`notepad.exe` + `KeyA`**: `W81_XWAYLAND_READY=1` (`3.90s`); `[XWAYLAND]` printed `[fex-wl-guest] wl_display_get_fd timerfd=149 errno=0 pipe=-1`, `[fex-wl] PollDisplayEvents call #1 rc=0 sid=1`, `[fex-wl-guest] wl_display_dispatch_pending #1 n=0` — pinning that `timerfd=149` in `linux-wasm` never triggers `Xwayland`'s `epoll_wait` (`wl_display_read_events` was never called), whereas `pipe2` + `PipeWakeThreadEntry` will wake `epoll_wait` every 50ms (Wave 82: force `pipe2` wake thread in `wl_display_get_fd`). Also `W81_EXPLORER_READY=0 timeout=300s saw_work_area=1` + `W81_RUNNER_TIMEOUT elapsed=320s`.
  - **Official DXVK v2.4.1 (`dxvk_present.exe`)**: `W81_EXPLORER_READY=1 reason=sleep10 elapsed=277s`, `W81_APP_PID=77`, `[APP] 0034:err:environ:run_wineboot failed to start wineboot c0000135`, then `dxvk_present.exe` (`pid=77`) + `conhost.exe` (`pid=82`) slept until `W81_RUNNER_TIMEOUT elapsed=320s` with `DXVK_CANVAS nonZero=0` (Wave 82 will diagnose why `dxvk_present.exe` stalled before `DXVK_CREATEWIN_OK`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `JIT_ID_HITS=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_CLEAN_OK`.

## Wave 82 (`VkFence` Lifecycle, `VulkanWebGPUExecutor` Multi-Submit Hardening, `DivisionOps` Opt, `chdir-fchdir-getcwd-runtime` & `PipeWakeThread` XKB Pin)
- **Merged**: `fex-wasm-jit` `8d587b8` (`@code-cache` `de79383`, `@x87-fwait` `849e451`, `@public-ntfs` `3adbcdb`, `@remap-alias` `9c94fd5`), `HighCWu/distro` `0a24beb` (`@mntns-ioctl` `0a24beb`, `chdir-fchdir-getcwd-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `158/158` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `HOST_THUNKS_STDERR_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-sample idle benchmark (`bench-w82.json` vs `bench-baseline-w11.json`): `display_imports_blit` `53504.84 GiB/s` (`+516.35%`), `gpu_command_ring_throughput` `2614.22M packets/s` (`+73.00%`), `naga_spirv_bridge_compile` `1.30 us/op` (`-91.96%`), `opfs_block_device_io` `794.79 MiB/s` (`+8.60%`), `wasm_js_boundary_latency` `10.22 ns/call` (`-25.45%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `660s`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace (idle)`)**:
  - **Root-Cause Pin for `PipeWakeThread` vs `Xwayland` `xkbcomp`**: Spawning `PipeWakeThreadEntry` inside `wl_display_get_fd()` made `Xwayland` multi-threaded BEFORE `InitInput()` forked `/usr/bin/xkbcomp`, causing `[XWAYLAND] XKB: Failed to compile keymap` / `Failed to activate virtual core keyboard: 2` in both `dxvk` and `notepad` (`W82_EXPLORER_READY=0`, `nodrv_CreateWindow`). Wave 83 will defer `EnsurePipeWakeThreadLocked` until AFTER `Xwayland`'s first `wl_surface_commit` with `has_buf=1` (post-`InitInput()`/`xkbcomp`), or use single-threaded `poll`/`recv` wakeup so `Xwayland` forks `xkbcomp` cleanly while still waking `epoll_wait` every 50ms once the window is up!
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `JIT_ID_HITS=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_CLEAN_OK`.

## Wave 83 (Deferred `PipeWakeThread`, `vkSubmit` Cross-Worker Rebind + Replay Eliminating `-9`/`4194304`, & `symlink-readlink-lstat-runtime`)
- **Merged**: `fex-wasm-jit` `984315d` (Octopus `b5876f9` of `@code-cache` `efee0b8`, `@x87-fwait` `592652d`, `@public-ntfs` `52bd156`, `@remap-alias` `72cc09a`; plus `e712f45` `NotifySurfaceCommittedWithBuf` linkage fix; plus `984315d` reverting `FlagOps.cpp` to `50f3eb2` after `72cc09a` caused guest startup `SIGSEGV`), `HighCWu/distro` `b114c8c` (`@mntns-ioctl` `symlink-readlink-lstat-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `159/159` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN`, incremental wasm64 `FEX` + `FEXServer` rebuilt & synced, 5-sample idle benchmark (`bench-w83.json` vs `bench-baseline-w11.json`): `display_imports_blit` `55078.52 GiB/s` (`+534.48%`), `gpu_command_ring_throughput` `2726.19M packets/s` (`+80.41%`), `naga_spirv_bridge_compile` `1.51 us/op` (`-90.67%`), `wasm_js_boundary_latency` `10.05 ns/call` (`-26.67%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `660s`, `PAGE_ERRORS: []`)**:
  - **Official DXVK v2.4.1 (`dxvk_present.exe`)**: Deferred `PipeWakeThread` restored clean `Xwayland` + `xkbcomp` + `explorer.exe`; **`vkSubmit rebind #1 dev=1 old_ctx=1 new_ctx=1 replay=16` -> `vkQueueSubmit #1 submits=1 cmdbufs=2`** completely eliminated Wave 80's `rc=-9` & `Failed to create global buffer: size: 4194304` blockers! Pinned 2 remaining Wave 84 items: (1) thread `0034` hit `virtual_setup_exception stack overflow 896 bytes` on 1 MiB PE32+ stack right after `vkQueueSubmit #1`, and (2) stale `worker.js` logged `webgpu unavailable, falling back: no-prewarmed-device` across 37 workers (`GPU_STATUS: gpu=webgl2:WebKit WebGL shader=naga cache=indexeddb(0) presents=0`).
  - **`notepad.exe` + `KeyA`**: `NOTEPAD_PAINTED` (`t=487.8s`, `nonZero=65176`, `presents=2`, `rings=38`, `bbox=(0,0)-(455,142)`, `hash=8c5794c5`, `GPU_STATUS: gpu=webgpu:lovelace (idle)`, `PAGE_ERRORS: []`), `pushDelta=1140`, `KEYA_CHANGED=False`; pinned `[XWAYLAND]` stopped after `PipeWakeThread write #1 fd=150` without calling `wl_display_read_events` or `PollDisplayEvents call #2` (queued for Wave 84 `@code-cache`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_CLEAN_OK`.

## Wave 84 (`eventfd` `Xwayland` Wakeup, `ensureGpuPrewarm` Lovelace Restoration, 4 MiB DXVK Stack & `BitManipulationOps` Opt)
- **Merged**: `fex-wasm-jit` `6cdcbb4` (Octopus of `@x87-fwait` `7b2065c`, `@public-ntfs` `5ae5a5a`, `@remap-alias` `f8e3dcb`, `@code-cache` `5c767f0`, plus `6cdcbb4` `init.user?.module` fix), `HighCWu/distro` `b114c8c` (`@mntns-ioctl` re-verified `truncate-ftruncate-runtime`).
- **Gates**: Host CTest `30/30` passed, Node full suite `160/160` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN`, incremental wasm64 `FEX` + `FEXServer` + `gui-smoke-runtime/kernel/dist/worker.js` rebuilt & synced, 5-sample idle benchmark (`bench-w84.json` vs `bench-baseline-w11.json`): `display_imports_blit` `54158.97 GiB/s` (`+523.89%`), `gpu_command_ring_throughput` `2621.66M packets/s` (`+73.50%`), `naga_spirv_bridge_compile` `1.37 us/op` (`-91.55%`), `wasm_js_boundary_latency` `9.84 ns/call` (`-28.19%`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `660s`, `PAGE_ERRORS: []`)**:
  - **WebGPU Lovelace Restored**: Both `dxvk` and `notepad` reported **`GPU_STATUS: gpu=webgpu:lovelace (idle)`** with ZERO `no-prewarmed-device` fallbacks.
  - **`eventfd` `Xwayland` Wakeup Proven**: `[XWAYLAND]` continuously fired `PipeWakeThread write #1..#5` -> `wl_display_read_events #1..#5` -> `PollDisplayEvents call #1..#5`.
  - **Timeout Pin**: Blocking `ensureGpuPrewarm()` on all 37 dynamic workers + 20 Hz idle `eventfd` ticks slowed `explorer.exe` slightly past `300s` (`W84_EXPLORER_READY=0 timeout=300s`), leaving `dxvk_present.exe` (`DXVK_PRESENT_STEP0_START`) and `notepad.exe` without enough time inside the `660s` harness cap; Wave 85 makes `!userModule` GPU prewarm non-blocking, reduces idle `eventfd` to `200ms` (with `20ms` active input burst), and raises harness timeout to `900s`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_CLEAN_OK`.

## Wave 85 (Non-Blocking `!userModule` GPU Prewarm, Adaptive `200ms`/`20ms` `eventfd`, `vkWaitForFences` Fast-Path, `ShiftFlagOps` Opt & `preadv2-pwritev2-runtime`)
- **Merged**: `fex-wasm-jit` `914e0fb` (Octopus of `@remap-alias` `a7decfa`, `@public-ntfs` `8be9257`, `@code-cache` `8288e7e`, `@x87-fwait` `b46b3bd`), `HighCWu/distro` `4a93ea4` (`@mntns-ioctl` `preadv2-pwritev2-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `160/160` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN`, incremental wasm64 `FEX` + `FEXServer` + `worker.js` rebuilt & synced, 5-sample idle benchmark (`bench-w85.json` vs `bench-baseline-w11.json`) passed (`audio_pcm_ring_throughput` `1289.68 MiB/s`).
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `runtimeSeconds=900`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace (idle)`)**:
  - `dxvk` & `notepad`: Both runs still hit `w85_runner` `W85_EXPLORER_READY=0 timeout=300s` + `W85_RUNNER_TIMEOUT elapsed=320s` (with `notepad` reaching `[APP] 0034:warn:x11drv:get_work_area` at `t=210s` of app time and `dxvk` reaching `DXVK_PRESENT_STEP0_START` + `004c:err:ole:start_rpcss`); Wave 86 raises `w86_runner.c` explorer/app timeouts (`420s`/`480s`) alongside rolling `PersistentCodeCache` / `VulkanWebGPUExecutor` / `ALUOps` / `MoveOps` / `ScalarLogicalShiftOps` speedups.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 87 (`fex_vkWaitSemaphores` Overflow/WAIT_ANY Fix, `DisplayImports` Input Ring, `AudioImports` Bulk Fast-Path, `OpfsBlockDevice` MRU Skip & `renameat2-linkat-runtime`)
- **Merged**: `fex-wasm-jit` `382977c` (Octopus of `@public-ntfs` `8f23456`, `@code-cache` `b137b86`, `@x87-fwait` `88d8dd3`, `@remap-alias` `fec7dae`), `HighCWu/distro` `580eb6c` (`@mntns-ioctl` `renameat2-linkat-runtime`).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` failed, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN hits=0`, `gui-smoke-runtime/kernel` rebuilt & synced, `bench-w87.json` (`audio_pcm_ring_throughput` `1453.86 MiB/s`).
- **Chrome 153 NVIDIA Lovelace (`dxvk`-only, `runtimeSeconds=960`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace+WebKit WebGL shader=naga`)**:
  - `explorer.exe /desktop` consumed `418s` before launching `dxvk_present.exe`, so `dxvk_present.exe` reached `DXVK_CREATEWIN_OK` -> `DXVK_D3D11_LOAD_OK` -> `DXVK_SWAPCHAIN_CALL` -> `vkCreateInstance rc=0` -> `vkCreateDevice #1 id=1 ctx=1` -> `DXGI: VK_FORMAT_D24_UNORM_S8_UINT` and hit the `920s` harness cutoff before reaching `vkWaitSemaphores`. Wave 88 skips `explorer.exe /desktop` in `dxvk` mode and fixes `fex_vkQueueSubmit` timeline lock ordering.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 86 (`notepad.exe + KeyA` FULL PASS on Chrome 153 NVIDIA Lovelace, DXVK `webgpu:lovelace + naga` & 0 Stack Overflow)
- **Merged**: `fex-wasm-jit` `bdee98c` (Octopus of `@remap-alias` `eb16112`, `@public-ntfs` `af9c12a`, `@code-cache` `c58bcc9`, `@x87-fwait` `ac6e3c5`), `HighCWu/distro` `d98a97d` (`@mntns-ioctl` `getdents64-dir-runtime` + `statx-fstatat-runtime`).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` failed, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN hits=0`, incremental wasm64 `FEX` + `FEXServer` + `gui-smoke-runtime/kernel` rebuilt & synced, 5-sample idle benchmark (`bench-w86.json` vs `bench-baseline-w11.json`) passed.
- **Chrome 153 NVIDIA Lovelace (`--cpus 4`, `runtimeSeconds=960`, `PAGE_ERRORS: []`)**:
  - **`notepad.exe + KeyA` — FULL PASS (`CLOSED`)**: `W86_EXPLORER_READY=1 elapsed=348s` -> `NOTEPAD_PAINTED t=691.5s nonZero=155920 presents=4 rings=38 bbox=(0,0)-(455,341)` -> `KEYA_BEFORE` (`nonZero=155856, sum=114369434, uniq=256, hash=90da33c5, presents=6, pushCount=0`) -> `CLICK_AT px=(204.8,245.5)` + 12x `KeyA` -> `[XWAYLAND] [fex-wl] PollDisplayEvents #1..#60` (`type=3`/`type=4 key_btn=272`/`type=2 key_btn=30`) + character glyph damage (`432,52` / `440,52`) -> **`KEYA_AFTER` (`nonZero=155912, sum=114397874, uniq=256, hash=5d6861c5, presents=13, pushCount=1140`)**, **`KEYA_CHANGED: True pushDelta=1140`**, `GPU_STATUS: gpu=webgpu:lovelace (idle)`, `PAGE_ERRORS: []`!
  - **Official DXVK v2.4.1 (`dxvk_present.exe`)**: `W86_EXPLORER_READY=1 elapsed=349s` -> `DXVK_CREATEWIN_OK` -> `DXVK_D3D11_LOAD_OK` -> `DXVK_SWAPCHAIN_CALL` -> `vkCreateInstance rc=0` -> `vkCreateDevice #1 id=1 ctx=1` -> `vkSubmit rebind #1` -> `vkQueueSubmit #1 submits=1 cmdbufs=2` -> **`GPU_STATUS: gpu=webgpu:lovelace+WebKit WebGL shader=naga`**, ZERO `stack overflow`, `DXVK_CANVAS nonZero=10480 presents=6 hash=5d7576c5`, `PAGE_ERRORS: []`; stayed `st=R` after `vkQueueSubmit #1` (Wave 87 adds `DXVK_LOG_LEVEL=debug` + bounded Vulkan host breadcrumbs to pin the exact post-submit step).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 87 (`fex_vkWaitSemaphores` Overflow/WAIT_ANY Fix, `DisplayImports` Input Ring, `AudioImports` Bulk Fast-Path, `OpfsBlockDevice` MRU Skip & `renameat2-linkat-runtime`)
- **Merged**: `fex-wasm-jit` `382977c` (Octopus of `@public-ntfs` `8f23456`, `@code-cache` `b137b86`, `@x87-fwait` `88d8dd3`, `@remap-alias` `fec7dae`), `HighCWu/distro` `580eb6c` (`@mntns-ioctl` `renameat2-linkat-runtime`).
- **Gates**: Host CTest `30/30` passed, Node full suite `0` failed, 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN hits=0`, `gui-smoke-runtime/kernel` rebuilt & synced, `bench-w87.json` (`audio_pcm_ring_throughput` `1453.86 MiB/s`).
- **Chrome 153 NVIDIA Lovelace (`dxvk`-only, `runtimeSeconds=960`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace+WebKit WebGL shader=naga`)**:
  - `explorer.exe /desktop` consumed `418s` before launching `dxvk_present.exe`, so `dxvk_present.exe` reached `DXVK_CREATEWIN_OK` -> `DXVK_D3D11_LOAD_OK` -> `DXVK_SWAPCHAIN_CALL` -> `vkCreateInstance rc=0` -> `vkCreateDevice #1 id=1 ctx=1` -> `DXGI: VK_FORMAT_D24_UNORM_S8_UINT` and hit the `920s` harness cutoff before reaching `vkWaitSemaphores`. Wave 88 skips `explorer.exe /desktop` in `dxvk` mode and fixes `fex_vkQueueSubmit` timeline lock ordering.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 88 (`fex_vkQueueSubmit` Timeline Lock-Order Fix, `GpuImports`/`NagaSpirvBridge`/`GeneratedCode` Fast-Paths & `utimensat-futimens-runtime`)
- **Merged**: `fex-wasm-jit` `2cf75ed` (Octopus of `@public-ntfs` `a3a2d89`, `@x87-fwait` `00a32ee`, `@code-cache` `51ecd5c`, `@remap-alias` `f309755`), `HighCWu/distro` `83a2764` (`@mntns-ioctl` `utimensat-futimens-runtime`).
- **Gates**: Host CTest `30/30` passed (`0.47s`), Node full suite `169/169` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN hits=0`, `gui-smoke-runtime/kernel` rebuilt & synced, `bench-w88.json` saved.
- **Chrome 153 NVIDIA Lovelace (`dxvk`-only, skipping `explorer.exe /desktop`)**:
  - `W88_XWAYLAND_READY=1 elapsed=6.00s`, `W88_EXPLORER_SKIPPED=1`; skipping `explorer.exe /desktop` caused `nodrv_CreateWindow L"The explorer process failed to start."` (`DXVK_CREATEWIN_ERR=0x00000000`, `Failed to load Wine graphics driver supporting Vulkan`), pinning that `explorer.exe /desktop` is mandatory for `winex11.drv` + `VK_KHR_win32_surface`. Wave 89 restores `explorer.exe /desktop` with extended runtime budget while merging Wave 89's 2-pass zero-contention runtime optimizations.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 89 (`GpuDisplayPresenter`/`MultiWindowCompositor`/`BrowserEnvCheck`/`SpirvToWgsl`/`WebAudioPlayer`/`OpfsBlockWorker` Fast-Paths, `--dxvk-config` & `fallocate`/`fcntl-setlk`)
- **Merged**: `fex-wasm-jit` `ffc37a2` (Octopus of `@public-ntfs` `31c6e7a`, `@code-cache` `d97ae99`, `@remap-alias` `7987784`, `@x87-fwait` `051d7ed`), `HighCWu/distro` `8b64f60` (`@mntns-ioctl` `fallocate-ftruncate-runtime` + `fcntl-setlk-range-runtime`).
- **Gates**: Node full suite `176/176` passed (`0` failed), `gui-smoke-runtime/kernel` rebuilt & synced, `bench-w89.json` saved (`audio_pcm_ring_throughput` `1188.81 MiB/s`).
- **Chrome 153 NVIDIA Lovelace (`dxvk`-only, `explorer.exe /desktop` restored, `runtimeSeconds=1200`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace+WebKit WebGL shader=naga`)**:
  - `W89_XWAYLAND_READY=1 elapsed=7.25s`, `W89_EXPLORER_READY=0 timeout=420s saw_work_area=1`, `dxvk_present.exe` reached `DXVK_CREATEWIN_OK` -> `DXVK_D3D11_LOAD_OK` -> `DXVK_SWAPCHAIN_CALL` -> `vkCreateInstance rc=0` -> `vkCreateDevice #1 id=1 ctx=1` -> `DXGI: VK_FORMAT_D24_UNORM_S8_UINT -> VK_FORMAT_D32_SFLOAT_S8_UINT` (`DXVK_CANVAS nonZero=10480 presents=6 hash=5d7576c5`), then `pid=76` (`dxvk_present.exe`) spun `st=R` from `t=330s` to `t=690s` with zero `[fex-vk-host]` calls after `vkCreateDevice` (needs Wave 90 Vulkan/Wine call-site tracing right after `DXGI: VK_FORMAT_D24_UNORM_S8_UINT`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 90 (`libvulkan` `FlushAllGuestMaps` + `vkUploadMappedRange` Unbound Skip + Entry Breadcrumbs, `WaylandCompositor`/`VulkanWebGPUExecutor`/`SoftwareRasterizer`/`AudioImports`/`CodeArena` Fast-Paths & `pread`/`syncfs`)
- **Merged**: `fex-wasm-jit` `63cdfab` (`w90/*` Octopus `bca73f5` + `w90/vk-fix` `03b0026` + test/decl fixes), `HighCWu/distro` `21821d7` (`pread-pwrite-offset-runtime` + `syncfs-fsync-runtime`).
- **Gates**: Host CTest `30/30` passed (`0.51s`), Node full suite `185/185` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN hits=0`, `gui-smoke-runtime/kernel` rebuilt & synced, `bench-w90.json` saved (`software_rasterizer_throughput` `2290.80 MiB/s`).
- **Chrome 153 NVIDIA Lovelace (`dxvk`-only, `runtimeSeconds=1200`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace+WebKit WebGL shader=naga`)**:
  - `dxvk_present.exe` passed `vkCreateBuffer #1..4`, `vkCreateImage #1`, `vkAllocateMemory #1..2`, `vkQueueSubmit2 #1`, `vkQueueSubmit #1` (`replay=16`, `submits=1`, `cmdbufs=2`), `vkMapMemory #1` (`4 MiB`), and `vkBindBufferMemory #2` (`DXVK_CANVAS nonZero=10480 presents=6 hash=5d7576c5`).
  - After `vkBindBufferMemory #2`, thread `0034` spun `st=R` (`t=480s..600s`) and hit `0034:err:virtual:virtual_setup_exception stack overflow 128 bytes addr 0x6fffffca63ac stack 0x7ffffe100f80 (0x7ffffe100000-0x7ffffe101000-0x7ffffe500000)` (infinite recursion overflowing the 4 MiB stack).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 91 (`libvulkan` Vulkan 1.3 & Enabled EXT Procs, `fex-browser-runner` 2400s Cap, Script Hardening & `prlimit64-rlimit-runtime`)
- **Merged**: `fex-wasm-jit` `c4e4853` (`w91/*` Octopus `89bc221` + `w91/vk-core` `c4e4853`), `HighCWu/distro` `dcfbaee` (`prlimit64-rlimit-runtime`).
- **Gates**: Host CTest `30/30` passed (`0.50s`), Node full suite `185/185` passed (`0` failed), 7-thunk rebuild `THUNKS_7_LIBSTDCXX_CLEAN` + `WAYLAND_THUNK_LINKAGE_CLEAN` + `HOST_THUNKS_STDERR_CLEAN hits=0`, `fex-browser-runner.html` synced, `bench-w91.json` saved (`software_rasterizer_throughput` `1268.95 MiB/s`).
- **Chrome 153 NVIDIA Lovelace (`dxvk`-only, `runtimeSeconds=1320`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace+WebKit WebGL shader=naga`)**:
  - Eliminated the Wave 90 `0034` 4 MiB stack overflow (`0` SEH crashes!). Reached `vkCreateDevice #1`, `vkCreateBuffer #1..4`, `DXGI: VK_FORMAT_D24_UNORM_S8_UINT -> VK_FORMAT_D32_SFLOAT_S8_UINT` (`DXVK_CANVAS nonZero=10480 presents=6 hash=5d7576c5`), then `pid=77` (`dxvk_present.exe`) remained `st=R` (`t=540s..810s`).
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 92 (`DisplayImports` Bounds Guards, Multi-Submit/Wraparound/Thunk-Script Tests, `umask-fchmodat-runtime` & `[TID]` DXVK Spin Pin)
- **Merged**: `fex-wasm-jit` `46d8fb1` (`w92/*` Octopus of `@public-ntfs` `b83d1b7`, `@code-cache` `d40b136`, `@remap-alias` `b65200d`, `@x87-fwait` `6d1cd79`), `HighCWu/distro` `745b396` (`umask-fchmodat-runtime`).
- **Gates**: Node full suite `189/189` passed (`0` failed), `gui-smoke-runtime/kernel` rebuilt & synced, `bench-w92.json` saved (`software_rasterizer_throughput` `2637.50 MiB/s`).
- **Chrome 153 NVIDIA Lovelace (`dxvk`-only, `runtimeSeconds=1800`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace+WebKit WebGL shader=naga`)**:
  - `W92_EXPLORER_READY=1 elapsed=352s`; `dxvk_present.exe` reached `vkCreateDevice #1`, `vkCreateBuffer #1..4`, `DXGI: VK_FORMAT_D24_UNORM_S8_UINT -> VK_FORMAT_D32_SFLOAT_S8_UINT` (`DXVK_CANVAS nonZero=10480 presents=6 hash=5d7576c5`).
  - `[TID]` + `wchan` profiler pinned the exact thread behavior from `t=300s` to `t=1260s`: `tid=76` (main) `st=S`, `tid=83` (`dxvk-submit`) `st=S`, while **`tid=84`** (`comm=dxvk_present.ex`) spun `100%` `st=R` (`stime` `1982 -> 97980`) with zero `[fex-vk-host]` calls.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.

## Wave 93 (`FEX_WASM_TRACE_SPIN` Dispatch Watchdog, `WaylandCompositor`/`SpirvWgsl`/`OPFS`/`Audio`/`CodeArena` Tests & `getuid-getresuid-runtime`)
- **Merged**: `fex-wasm-jit` `7519f38` (`w93/*` Octopus of `@public-ntfs` `081e6f8`, `@code-cache` `fc3dea4`, `@remap-alias` `f99c1d0`, `@x87-fwait` `2fb85b4` + `7519f38` `Dispatcher.cpp` `FEX_WASM_TRACE_SPIN` watchdog), `HighCWu/distro` `a6ce7d9` (`getuid-getresuid-runtime` dual-arch test).
- **Gates**: Host CTest `30/30` passed, Node full suite `196/196` passed (`0` failed), incremental wasm64 `FEX` rebuilt cleanly inside `bwrap` (`54a12f16`) & synced to `gui-smoke-runtime/runtime/FEX`.
- **Chrome 153 NVIDIA Lovelace (`dxvk`-only, `FEX_WASM_TRACE_SPIN=1`, `PAGE_ERRORS: []`, `GPU_STATUS: gpu=webgpu:lovelace (idle)`)**:
  - `wineboot --init` preseed inside `bwrap` timed out at `20s` before `kernel32.dll` was populated (`preseededHasKernel32: false`), causing `explorer.exe` and `dxvk_present.exe` to exit with `c0000135` (`wine: could not load kernel32.dll`, `W93_APP_EXIT=53`, `elapsed=38s`). Watchdog `[fex-thr]` and `[fex-spin-sys]` emitted cleanly with zero overhead/regressions; Wave 94 will wait for `kernel32.dll` during preseed (or omit incomplete `--preseed-prefix`) and re-run DXVK with `FEX_WASM_TRACE_SPIN=1`.
- **Cleanup & Isolation**: `CPIO_EXT4_COUNT=0`, `LGPL_HITS=0`, `FEX-wasm` clean (Rule 21), `DISTRO_HITS=NONE`.
