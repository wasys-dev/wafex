# Mapped writes and frame timing

The W394 record (`ca9d6fcd`) reported 60 presents in its first Chrome round
and a stop at 16 in its second. The same binary completed two 60-present
rounds with the block cap set to 512. The profiler-only build (`9a57ccf8`) completed two rounds
at FEX's default cap of 5000 with the original mapped-write implementation.
The earlier second-round stall remains unexplained.

## Correctness

Registering a mapped range in W394 could leave a cached write permission in
the 129th cache. Taking one buffer's dirty snapshot could also clear a second
buffer's writes on the same page. A native reproducer demonstrated both
failures before `259b0c9f` and their correction afterwards. The cache test
also ran with address, undefined-behavior and thread sanitizers.

Registration now revokes generated flat writes under the address-space write
lock. Each thread invalidates its own cache through the epoch. Snapshots use
the address-space identity and exact byte range. Tracked writes go through a
checked path that publishes their dirty state before releasing the reader.
Overlapping observations with ambiguous ownership use the byte-comparison
fallback.

In a separate one-vCPU Linux test, one pthread slept while holding the writer
lock and a second pthread entered the reader acquisition loop. On Node and
Chrome the original loop reached `waiter-ready` and stayed there until the
watchdog. The fixed acquisition loops periodically yield during contention.
The FEX build reuses its Wasm spin-wait helper. The standalone SDK build uses
the same interval through the standard thread library. With `78575708` the
owner resumed, unlocked, and joined the reader. The integrated and standalone
SDK forms both passed on Node. The integrated build passed twice on Chrome.
Each positive run closed the machine and both devices. This reproducer
establishes scheduler starvation in the lock primitive. The W394 stop
at present 16 has no corresponding Worker stack.

The browser collector at `1563ecc0` records `pass-marker` when the lock test's
PID 1 emits the success marker and parks. The two Chrome rounds both reported
a null application exit. A numeric application exit, a marker and a requested
frame cutoff can now be distinguished in the recorded results.

The private experiment `6b4d61bd` sends narrow XMM memory operations through
the existing scalar fast path at the operand's exact width. A static x86-64
PIE repeated MOVD and MOVQ loads and stores against an inaccessible next page
and verified the upper XMM lanes and adjacent bytes. Native Linux, two Node v25.9.0 boots and
two Chrome 153 boots matched its output and exit status 7. Both Wasm runners
observed machine and device closure on each boot. Node exited with status 0.

## Measurement

Each game run requested two boots on the same page with one fresh Chrome
153.0.8010.36 profile, four virtual CPUs, the RTX 4080 WebGPU backend and a
private copy-on-write disk. Frame time measures the 55 intervals from present
5 to present 60. A completed round stops at the requested present count. The game
screenshot shows the Warcraft III menu with its warning dialog. The disk has
Wine audio disabled.

The profiler groups C++ helper entries by translated thread, reporting window
and operation. The counts below cover complete windows enclosed by presents
5 and 60. Their load and store counts reconcile with the dispatcher. In the
profiler-only control, 99.80% and 99.79% of entries returned from the C++
cache. Generated Wasm accesses bypass these counters. Sampled elapsed time
includes thread scheduling, which prevents deriving a share of frame CPU time
from helper counts.

| FEX version and disk settings | Round 1, presents and ms/frame | Round 2, presents and ms/frame |
| --- | --- | --- |
| W394, block cap 512 | 60 / 578.64 | 60 / 576.08 |
| Profiler only, cap 5000 | 60 / 572.22 | 60 / 583.95 |
| Mapped-write correction, cap 5000 | 60 / 650.40 | 60 / 617.21 |
| Narrow-vector experiment, same settings | 59, watchdog expired | Did not start |
| Same narrow-vector binary, five policy overrides removed | 60 / 610.34 | 60 / 612.27 |
| Scheduler yield, five overrides removed, ordinary vector lowering | 60 / 1000.28 | 0, watchdog expired |
| Scheduler yield and async signal deferral, same disk and lowering | 60 / 991.22 | 60 / 1003.48 |

The inherited image overrides x87 reduced precision, scalar TSO, vector TSO,
half-barrier TSO and memcpy/memset TSO. Removing those five assignments on a
separate disk copy restored FEX's defaults for those settings. The two
narrow-vector runs shared a byte-identical FEX and initramfs, display,
application and frame profiler. Each completed diagnostic round on the new
collector reported a closed machine and three closed devices. The two older
collector runs recorded machine closure but printed their device count after
clearing the list. No game run here reports a normal application exit.

On the inherited disk, the first round's complete reporting windows between
presents 5 and 30 contained 12.57 million C++ helper entries before narrow
lowering and 6.50 million afterwards. The corresponding 25-interval frame
times were 715.30 and 658.62 ms. The optimized run then stalled at present 59.
Two observations 36 seconds apart showed a responsive browser page and the
same present count. Three dedicated Workers each used about one CPU during a
1.5-second host observation. Their stacks were not captured in that run.
The experimental revision is preserved on `codex/narrow-vector-w394-experiment`.

## Signal delivery during memory lock acquisition

In the scheduler-yield run, Wine reported the desktop ready and launched the
application in round two. That round reached zero new GPU presents before its
600-second deadline. The machine and all three devices closed. Two Chrome
traces sampled the same busy Worker during the stall. A 64-frame stack in the
second trace identifies the outer JIT code-byte validation and its attempt to
acquire the memory writer lock. While `sched_yield` returned through Linux
signal handling, FEX tried to build a guest signal frame. The nested
`FEXWasmCommitSignalFrame64` called `CopyUserMemory`, which also yielded while
acquiring a memory lock. The optimized Wasm function indexes matched a link
map reproduced from the byte-identical FEX binary. This identifies the
reentrant path in this round. The signal number remains unknown.

At `3b19cd5f`, each Wasm thread marks the interval from its first attempt to
acquire a guest-memory lock through the actual unlock. An asynchronous signal
arriving in that interval follows the existing FEX deferred-signal path. The
dispatcher consumes the retained signal after the thread leaves the interval.
Synchronous guest faults keep their existing delivery path.

A one-vCPU test holds a reader lock until a writer has claimed the writer bit,
then sends SIGUSR1 directly to the waiting writer. For the negative control
the old lock used a test-only query returning false. It failed the explicit
deferral assertion in Node and Chrome. The corrected Wasm fixture
observed the deferral, released the locks, performed one deferred write and
joined the writer. Node and two Chrome boots all closed the machine and both
devices. This fixture exercises the actual lock and a controlled signal
handler. The full game uses FEX's own handler and signal-frame writer.

In the paired game run, the only initramfs entry replaced was FEX. The
corrected executable's SHA-256 starts with `60633e62ab08`. The other 25
archive entries, disk image, collector, 600-second deadline and four-vCPU
configuration matched the run that stalled during launch. On Chrome 153,
both rounds reached 60 new GPU presents and closed the machine and all
three devices, with zero page errors. The named frame benchmark passed.
The collector recorded `diagnostic-presents` and a null application exit in
each round. Both screenshots show the game menu with a warning dialog.

The existing x86-64 `elf-ppoll.S` program also ran through the Linux
`binfmt_misc` FEX interpreter. It installed a SIGALRM handler, observed
`EINTR` and an updated timeout from a real blocking `ppoll`, and exited with
status zero. On Node, PID 1 verified its output and exit status on two boots
of the corrected FEX. Both machines and their console and entropy devices
closed, and the Node runner exited with status zero.
