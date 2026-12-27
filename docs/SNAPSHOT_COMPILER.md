# Experimental wasm64 snapshot CPU

This opt-in target packages the C++ FEX frontend, wafex IR lowering, Wasm
block adapter and executor. The Linux integration supplies an immutable
instruction snapshot, memory bindings, CPU state and a
function-table slot. No FEX types or frame offsets are required outside
wafex. The regular GuestIRCompiler path and standalone SoftwareMM and
DirectFlat builds keep their existing behavior.

## Build and package

Use a matching wasm64 Linux SDK build of FEX with this wafex backend, the
generated IR headers, compile_commands.json and Ninja's Bin/FEXOfflineCompiler
target already built. Run in the same SDK environment with Python 3, Ninja
and clang-22. Rebuild stale archives before linking.

```sh
python3 scripts/build-snapshot-compiler.py "$FEX_BUILD" "$WAFEX_CPU"
```

If Ninja is available only in the outer build environment, save the last
line of `ninja -t commands Bin/FEXOfflineCompiler` from the build directory
and pass that file via `--link`. Only use trusted build inputs.

Keep these outputs from one build together.

* `compiler.wasm` runs the real C++ GuestIRCompiler on a private SDK heap.
  The tool redirects the wasm64 frontend's instruction reader at link time
  and admits one bounded snapshot per request. The decoder reads the original guest PC
  without mapping that address into the compiler.
* `snapshot-compiler.mjs` and `snapshot-block.mjs` provide a Node-only
  harness. It supplies limited musl startup, private anonymous
  allocation and timing services to the compiler. Unsupported optional
  probes return ENOSYS and unexpected calls fail. This harness never
  dispatches application syscalls. It adapts the module envelope for a
  single-CPU unshared memory64 target without changing the code section.
* `SnapshotExecutor.h` and `executor.o` provide the callable execution
  entry for that target. The compiler checks the executor's private frame
  layout at build time. The caller resolves a single known operand for
  writing immediately before execution and owns the table slot lifecycle.
* `SnapshotDispatch.h` and `dispatch.o` implement the separate external
  execution loop. The caller supplies page grants, install/release
  callbacks, a CPU time slice and registers. The loop owns the next PC,
  materialized flags, instruction count and one cached block. It compares
  the PC and exact snapshot on every hit, then releases the slot before
  returning to Linux. The decoded syscall exit checks RCX and advances RIP.

Use `createSnapshotCompiler(module, {dispatch:true})` for a resident
compiler. Each request replaces the executable range, clears the frontend
range cache and uses the current bytes. Close the session after the last
request. Failed compilation invalidates the instance. Run
`node test/snapshot-session.mjs "$WAFEX_CPU/compiler.wasm"` to check 128
alternating translations at the same address.

## Snapshot memory providers

ExternalMM defines the experimental execution contract. Rebuild the
adapter and package together when it changes. There is no ABI stability
requirement or compatibility shim for the previous callbacks. SoftwareMM
can adapt independently and does not own Linux mappings.

The dispatcher calls `WafexRun.resolve` on every instruction fetch and
every data page miss. It reports the address, access kind (execute, read,
write or read-modify-write), instruction PC and completed prefix. The
resolver returns an aligned 4 KiB page base on success. On denial it
returns null and the present bit from that same lookup. The dispatcher
copies the bounded instruction snapshot itself, without fetching the next
page speculatively. Linux receives the access kind, fault address and
present bit on return. A new entry starts a new cache epoch, even when the
virtual address is unchanged.

### Instruction boundaries

The first request contains up to 128 bytes from one executable page.
When FEX encounters a truncated trailing instruction, the compiler
regenerates the complete prefix and the dispatcher executes it first.
Only an incomplete entry instruction ending at the page boundary can
return `{needPage}` to the installer. This is a resumable result. Return
`WafexNeedPage` without installing a slot or incrementing the count.
The dispatcher then checks execution permission at the second page,
retaining the original RIP for any fault. On success it assembles a
snapshot of at most 15 bytes and requests exactly one instruction.
The first-page cache comparison cannot reuse a two-page snapshot.

The resolver reports whether the executable PTE is writable. The
installer must honor the supplied instruction limit. Writable code runs
one instruction at a time with a fresh byte comparison on reentry.
This policy covers direct edits in the same mapping on one CPU. Writable
aliases of a read-only code page and concurrent edits remain unverified.

### Architectural state

Supply the Linux x86 FS and GS bases and MXCSR on each entry. The
dispatcher restores the matching FEX frame fields, resets private
floating-point control for lazy initialization and copies architectural
changes back on exit. The memory profile admits valid LDMXCSR and STMXCSR
operations. Invalid MXCSR values and their exceptions remain unverified.

Every caller must supply eight writable x87 physical slots in `run.x87.st`,
each holding a padded 80-bit value in two 64-bit words. The dispatcher
transfers FCW, FSW (including TOP) and FIP. It reduces the full two-bit
tags to FEX occupancy bits on entry and classifies occupied values on exit.
Linux handles conversion between logical signal-frame order and physical
register order. Rebuild the adapter with the matching package.
The exercised instructions are FNSTCW, FNSTSW AX and FNINIT. This does
not establish x87 arithmetic, pending exceptions or FOP/FDP updates.

### Provider builds

The snapshot compiler emits the same scalar and SSE memory operations for both
providers. Select a runtime object with one build flag. Use separate
output directories for the two packages.

```sh
python3 scripts/build-snapshot-compiler.py "$FEX_BUILD" "$EXT" --memory-provider external
python3 scripts/build-snapshot-compiler.py "$FEX_BUILD" "$SOFT" --memory-provider software --software-probe
node test/snapshot-software.mjs "$SOFT/compiler.wasm" "$EXT/compiler.wasm"
```

The default snapshot provider is external. The standalone wafex build
keeps its normal SoftwareMM configuration. Both packages include
`memory.o` and a `memory-provider` file. Only the external object is
intended for the Linux adapter. The software object uses the ordinary
wafex runtime, FEX thread and WasmGuestAddressSpace. The optional
`--software-probe` links a test fixture into the SDK module to exercise
split 64-bit loads, stores and locked exchange-add, plus 128-bit MOVDQU
and packed 32-bit addition. The backing pages are nonadjacent. The test
compares generated modules at identical PC and memory limits for each
instruction sequence.

Pass `{dispatch:true, memoryProvider, sharedMemory}` to
`createSnapshotCompiler`. The shared flag describes the execution memory
independently of who manages page mappings. Rebuild both sides together.
Supply `WafexRun.xmm` as a pointer to 16 consecutive pairs of 64-bit words.
The dispatcher restores and saves these SSE registers at every Linux
boundary, including a fault return. It does not transfer upper YMM lanes.

The external object carries its own Wasm export names. Use
`instantiateMemoryBlock(module, memory, runtimeExports)` from
`snapshot-block.mjs` to bind only the requested Wasm functions before
installing the instance's `run` export. Vector values pass directly
between Wasm functions. Helper signatures come from AddWasmRuntimeImports.

* `WafexMemoryLoad(address, frame, width)` returns an i64.
* `WafexMemoryStore(address, value, frame, width)` returns no value.
* `WafexMemoryAtomic(address, value, expected, frame, width, operation)`
  returns the old value as an i64.
* `WafexMemoryLoadVector(address, frame, width)` returns a v128.
* `WafexMemoryStoreVector(address, value, frame, width)` accepts a v128.

Both use the existing FastMem helpers, page cache layout and FEX fault
record. The Linux binder advances the cache epoch at every entry. Cache
misses call the provider, which checks the access and may populate the
cache without leaving the block. A split access checks both translations
before touching the first byte. A denied second page reports its own
address and the original instruction PC. The caller must keep translations
stable during the entire single-vCPU execution slice.

For scalar atomic IR, both providers use the existing operation enum and
the arithmetic in GuestAtomic.h. A Linux write grant must check read and
write permissions even on a compare-exchange that will fail. An aligned
hit in the read/write cache uses inline Wasm atomics. The cold path
resolves the mapping before the operation. ExternalMM can handle unaligned
operands only under exclusive single-vCPU execution. No other writer may
access the backing during the bytewise fallback.

On a fault, the block publishes dirty registers, normalized carry, the
faulting RIP and the completed instruction count. The dispatcher charges
only that prefix. The adapter returns the fault to Linux, which alone
decides whether to resolve it and retry or deliver a signal.

Use 1 to 32 instructions within one guest basic block and ordered post-RA
markers. AtomicFetchAdd, AtomicSwap and CAS each count as a single access.
The snapshot compiler splits paired stack operations into separate guest
instructions. It isolates memory-indirect calls and MOVS so the source
read can precede a distinct destination write. Isolated REP STOS and
REP MOVS use the string emitter's progress callback on a translation miss.
Long transfers spanning cooperative yield boundaries need separate testing.
Only the inline zero vector is admitted from the named constant pool.

Another exception to the single-access rule is an isolated arithmetic
read-modify-write instruction with a 32- or 64-bit GPR load and store.
The compiler regenerates the preceding prefix separately so FEX retains
flags that the next instruction would overwrite. It verifies the effective
addresses match before committing the store. On failure it retains the
entry frame and reports a write fault even if the load failed. Linux tests
exercise ADD and INC. These ordinary instructions offer no LOCK semantics.
Other multi-access patterns, 128-bit CAS and general AVX remain outside
the profile.

## Scope

The compiler uses separate memory. The compatibility wrapper creates one
instance per request. The dispatcher uses one instance per boot.
Its anonymous allocator does not reuse freed ranges. The generated block
and executor use the Linux instance's memory. This is a functional proof,
not a production memory policy. The limited host cannot enforce arbitrary
guest permissions. Never execute arbitrary DirectFlat output against
kernel memory. The original operand test is restricted to the validated
RBX-addressed fixture. The new loop turns off DirectFlat, limits post-RA
operations to the selected register, scalar and SSE subset and disables FEX multiblock
formation for precise block accounting. An x86 conditional may still yield
multiple IR exit blocks. This is a specialized external dispatcher using
existing FEX and wafex code generation. It does not reuse the full standalone
HLE dispatcher, lookup caches, tail chaining or signal recovery.
Both experiments are single-vCPU and only for trusted inputs.

## Synchronous exceptions

In the memory profile, post-RA Div, UDiv, Break and WasmCheckAlignment
force a separate instruction boundary. A generated GuestFault must publish
the faulting RIP and FEX's synchronous exception record. The dispatcher
checks the RIP, returns `WafexException` with vector, signal, code and
error word, and releases the module without charging the instruction.
The adapter decides which records the kernel supports. Translation misses
still take the independent page-fault path.

The Linux experiment covers divide by zero, signed division overflow,
UD2 and an unaligned MOVAPS. Other exceptions, post-instruction traps,
signal handler recovery and long-running memory behavior remain unverified.

## Compiler allocation

The default `--compiler-allocator original` retains the SDK build's allocator.
With rpmalloc, a single compilation can reserve multiple 512 MiB ranges.
For the standalone compiler, add `--compiler-allocator libc` to build the
non-rpmalloc branch of FEX's AllocatorHooks.cpp against the same musl SDK.
This requires the matching External/FEX checkout. The choice is independent
of `--memory-provider` and leaves the guest, kernel and execution frame alone.
The package records both settings. Compare `compilerLinearBytes` separately
from process RSS. Closing a session releases its compiler but does not
shrink a live WebAssembly.Memory.
