// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import { execFileSync, spawn } from 'node:child_process';
import fs from 'node:fs';
import { performance } from 'node:perf_hooks';

function makeSyscallTable(arch) {
  if (arch === 'arm32') {
    return {
      1: 'exit',
      4: 'write',
      20: 'getpid',
      45: 'brk',
      54: 'ioctl',
      91: 'munmap',
      122: 'uname',
      125: 'mprotect',
      146: 'writev',
      192: 'mmap2',
      248: 'exit_group',
      256: 'set_tid_address',
      263: 'clock_gettime',
      384: 'getrandom',
    };
  }
  if (arch === 'x86_64') {
    return {
      1: 'write',
      9: 'mmap',
      10: 'mprotect',
      11: 'munmap',
      12: 'brk',
      16: 'ioctl',
      20: 'writev',
      39: 'getpid',
      60: 'exit',
      63: 'uname',
      158: 'arch_prctl',
      218: 'set_tid_address',
      228: 'clock_gettime',
      231: 'exit_group',
      262: 'newfstatat',
      318: 'getrandom',
    };
  }
  // asm-generic (arm64, riscv64, riscv32)
  return {
    29: 'ioctl',
    64: 'write',
    66: 'writev',
    78: 'readlinkat',
    79: 'newfstatat',
    80: 'fstat',
    93: 'exit',
    94: 'exit_group',
    96: 'set_tid_address',
    98: 'futex',
    99: 'set_robust_list',
    113: 'clock_gettime',
    131: 'tgkill',
    134: 'rt_sigaction',
    135: 'rt_sigprocmask',
    160: 'uname',
    172: 'getpid',
    174: 'getuid',
    175: 'geteuid',
    176: 'getgid',
    177: 'getegid',
    178: 'gettid',
    214: 'brk',
    215: 'munmap',
    216: 'mremap',
    222: 'mmap',
    226: 'mprotect',
    233: 'madvise',
    261: 'prlimit64',
    278: 'getrandom',
    293: 'rseq',
  };
}

class ProbeClient {
  constructor(probePath, elfPath) {
    this.proc = spawn(probePath, ['--serve', elfPath], { stdio: ['pipe', 'pipe', 'inherit'] });
    this.buf = Buffer.alloc(0);
    this.waiters = [];
    this.closed = false;
    this.proc.stdout.on('data', chunk => {
      this.buf = Buffer.concat([this.buf, chunk]);
      this._drain();
    });
    this.proc.on('exit', code => {
      this.closed = true;
      while (this.waiters.length > 0) {
        const w = this.waiters.shift();
        w.reject(new Error(`WafexGuestELFProbe exited unexpectedly with code ${code}`));
      }
    });
  }

  _drain() {
    while (this.waiters.length > 0) {
      if (this.buf.length < 16) return;
      const status = this.buf.readUInt32LE(0);
      const len = this.buf.readUInt32LE(4);
      const decodedInsns = this.buf.readUInt32LE(8);
      const compileUs = this.buf.readUInt32LE(12);
      if (this.buf.length < 16 + len) return;
      const payload = this.buf.subarray(16, 16 + len);
      this.buf = this.buf.subarray(16 + len);
      const w = this.waiters.shift();
      if (status !== 0) {
        w.reject(new Error(`CompileRegion failed: ${payload.toString('utf8')}`));
      } else {
        w.resolve({ wasmBytes: new Uint8Array(payload), decodedInsns, compileUs });
      }
    }
  }

  compile(pc, maxInsns = 512, liveSpecGprs = '') {
    if (this.closed) return Promise.reject(new Error('ProbeClient is closed'));
    return new Promise((resolve, reject) => {
      this.waiters.push({ resolve, reject });
      const suffix = liveSpecGprs ? ` ${liveSpecGprs}` : '';
      this.proc.stdin.write(`C ${pc.toString(16)} ${maxInsns}${suffix}\n`);
    });
  }

  close() {
    if (!this.closed) {
      this.proc.stdin.write('Q\n');
      this.proc.stdin.end();
    }
  }
}

export async function runGuestElf(probePath, elfPath, {
  maxInsns = 512,
  captureStdout = true,
  maxSteps = 5_000_000,
  aotWasmPath = null,
  aotManifestPath = null,
  profileOutPath = null,
} = {}) {
  const manifestJson = aotManifestPath
    ? fs.readFileSync(aotManifestPath, 'utf8')
    : execFileSync(probePath, ['--load', elfPath], { encoding: 'utf8' });
  const manifest = JSON.parse(manifestJson);
  const frame = manifest.frame;
  const frameBase = 4096;

  const memory = new WebAssembly.Memory({
    initial: BigInt(manifest.memory_pages),
    maximum: BigInt(manifest.memory_pages),
    shared: true,
    address: 'i64',
  });
  const bytes = new Uint8Array(memory.buffer);
  const view = new DataView(memory.buffer);
  const elfBytes = fs.readFileSync(elfPath);

  let maxDataEnd = 0x10000;
  for (const seg of manifest.segments) {
    const vaddr = Number(BigInt(seg.vaddr));
    const memsz = seg.memsz;
    const filesz = seg.filesz;
    const offset = seg.offset;
    assert.ok(vaddr >= 65536, `Segment 0x${vaddr.toString(16)} overlaps reserved low 64KiB`);
    assert.ok(vaddr + memsz <= bytes.length, `Segment exceeds memory64`);
    bytes.fill(0, vaddr, vaddr + memsz);
    bytes.set(elfBytes.subarray(offset, offset + filesz), vaddr);
    maxDataEnd = Math.max(maxDataEnd, vaddr + memsz);
  }
  for (const rel of manifest.relocations) {
    view.setBigUint64(Number(BigInt(rel.addr)), BigInt(rel.val), true);
  }

  // Align brk & mmap heap after segments; reserve top 2 MiB for WasmTailCache + GlobalEpoch, and 2 MiB below that for stack.
  let currentBrk = (maxDataEnd + 0xfff) & ~0xfff;
  const tailCacheBase = bytes.length - 2 * 1024 * 1024;
  const globalEpochAddr = tailCacheBase - 64;
  const stackTop = tailCacheBase - 4096;
  let mmapCursor = stackTop - 2 * 1024 * 1024;

  // Build Linux initial stack (64-bit or 32-bit)
  bytes.fill(0, frameBase, frameBase + frame.size);
  const tc = manifest.tail_cache;
  view.setBigUint64(globalEpochAddr, 1n, true);
  view.setBigUint64(tailCacheBase, 1n, true); // LocalEpoch = 1
  view.setBigUint64(frameBase + frame.tail_cache_ptr, BigInt(tailCacheBase), true);
  view.setBigUint64(frameBase + frame.global_epoch_ptr, BigInt(globalEpochAddr), true);
  const argvStrAddr = stackTop - 128;
  bytes.set(Buffer.from('guest\0'), argvStrAddr);
  const randomAddr = stackTop - 64;
  for (let i = 0; i < 16; ++i) bytes[randomAddr + i] = (i * 17 + 5) & 0xff;

  let sp = stackTop - 1024;
  if (manifest.is64) {
    const words = [
      1n,                 // argc
      BigInt(argvStrAddr),// argv[0]
      0n,                 // argv[1] = NULL
      0n,                 // envp[0] = NULL
      3n, BigInt(manifest.phdr ?? 0),   // AT_PHDR
      4n, BigInt(manifest.phent ?? 56), // AT_PHENT
      5n, BigInt(manifest.phnum ?? 0),  // AT_PHNUM
      6n, 4096n,          // AT_PAGESZ
      9n, BigInt(manifest.entry),       // AT_ENTRY
      11n, 0n,            // AT_UID
      12n, 0n,            // AT_EUID
      13n, 0n,            // AT_GID
      14n, 0n,            // AT_EGID
      16n, 3n,            // AT_HWCAP (FP | ASIMD)
      17n, 100n,          // AT_CLKTCK
      25n, BigInt(randomAddr), // AT_RANDOM
      0n, 0n,             // AT_NULL
    ];
    for (let i = 0; i < words.length; ++i) {
      view.setBigUint64(sp + i * 8, words[i], true);
    }
  } else {
    const words = [1, argvStrAddr, 0, 0, 6, 4096, 25, randomAddr, 0, 0];
    for (let i = 0; i < words.length; ++i) {
      view.setUint32(sp + i * 4, words[i] >>> 0, true);
    }
  }

  const frameBaseBig = BigInt(frameBase);
  const budgetOff = frameBase + frame.budget;
  const ripOff = frameBase + frame.rip;
  const syscallNrOff = frameBase + frame.syscall_nr;
  const setGpr = (idx, val) => {
    const off = idx < 16 ? frameBase + frame.gregs + idx * 8 : frameBase + frame.extgpr + (idx - 16) * 8;
    view.setBigUint64(off, BigInt.asUintN(64, BigInt(val)), true);
  };
  const getGpr = idx => {
    const off = idx < 16 ? frameBase + frame.gregs + idx * 8 : frameBase + frame.extgpr + (idx - 16) * 8;
    return view.getBigUint64(off, true);
  };
  const execSegRanges = (manifest.arch === 'arm64' || manifest.arch === 'riscv64')
    ? (manifest.segments || [])
        .filter(s => (s.flags & 1) !== 0)
        .map(s => [BigInt(s.vaddr), BigInt(s.vaddr) + BigInt(s.filesz)])
    : [];
  const sampleLiveSpecGprs = () => {
    if (execSegRanges.length === 0) return '';
    const minReg = manifest.arch === 'riscv64' ? 5 : 0;
    const maxReg = manifest.arch === 'riscv64' ? 32 : 30;
    const alignMask = manifest.arch === 'riscv64' ? 1n : 3n;
    const minBytes = manifest.arch === 'riscv64' ? 2n : 4n;
    const tokens = [];
    for (let r = minReg; r < maxReg; ++r) {
      const val = getGpr(r);
      if (val !== 0n && (val & alignMask) === 0n && execSegRanges.some(([lo, hi]) => val >= lo && val + minBytes <= hi)) {
        tokens.push(`${r}:${val.toString(16)}`);
        if (tokens.length >= 4) break;
      }
    }
    return tokens.join(' ');
  };
  const setRip = val => view.setBigUint64(ripOff, BigInt(val), true);
  const getRip = () => view.getBigUint64(ripOff, true);
  const setBudget = () => view.setUint32(budgetOff, 0x7fffffff, true);

  if (manifest.arch === 'arm64') setGpr(31, sp);
  else if (manifest.arch === 'arm32') setGpr(13, sp);
  else if (manifest.arch === 'x86_64') setGpr(4, sp); // rsp
  else setGpr(2, sp); // riscv64 / riscv32 x2 (sp)
  setRip(manifest.entry);

  const retRegIdx = (manifest.arch === 'arm64' || manifest.arch === 'arm32' || manifest.arch === 'x86_64') ? 0 : 10;
  const retRegOff = frameBase + frame.gregs + retRegIdx * 8;
  const isFastPidArch = manifest.arch === 'arm64' || manifest.arch === 'riscv64' || manifest.arch === 'x86_64';
  const syscallTable = makeSyscallTable(manifest.arch);
  const traceSyscalls = Boolean(process.env.TRACE_SYSCALLS);
  const enableFastPid = Boolean(process.env.WAFEX_FAST_PID);
  if (frame.fast_pid_off) {
    view.setBigUint64(frameBase + frame.fast_pid_off, (isFastPidArch && !traceSyscalls && enableFastPid) ? 1000n : 0n, true);
  }

  const table = new WebAssembly.Table({ element: 'anyfunc', initial: 4096n, address: 'i64' });
  const pcToSlot = new Map();
  let nextSlot = 1;
  const installTailCache = (pc, slot) => {
    const idx = Number((pc ^ (pc >> 16n) ^ (pc >> 48n)) & BigInt(tc.size - 1));
    const off = tailCacheBase + tc.entries_off + idx * 16;
    view.setBigUint64(off, pc, true);
    view.setUint32(off + 8, slot, true);
    view.setUint32(off + 12, 1, true);
  };
  const executedEdges = new Map();
  const resolvedTargets = new Map();
  const WafexResolveTailTarget = () => {
    const rip = view.getBigUint64(frameBase + frame.rip, true);
    if (profileOutPath) {
      resolvedTargets.set(rip, (resolvedTargets.get(rip) ?? 0) + 1);
    }
    const slot = pcToSlot.get(rip);
    if (slot !== undefined) {
      installTailCache(rip, slot);
      return BigInt(slot);
    }
    return 0n;
  };
  const wasmImports = { env: { memory, __indirect_function_table: table, WafexResolveTailTarget } };

  const probe = new ProbeClient(probePath, elfPath);
  const blocks = new Map();
  let compileMs = 0;
  let instantiateMs = 0;
  let totalWasmBytes = 0;
  let totalDecodedInsns = 0;
  let aotRegionCount = 0;
  let jitFallbackBlocks = 0;
  const executedPCs = new Map();
  let blockTransitions = 0;
  let syscallCount = 0;
  const stdoutChunks = [];
  const stderrChunks = [];
  let exitCode;

  if (aotWasmPath) {
    const aotBytes = fs.readFileSync(aotWasmPath);
    totalWasmBytes += aotBytes.byteLength;
    const ti0 = performance.now();
    const aotMod = await WebAssembly.compile(aotBytes);
    const aotInst = await WebAssembly.instantiate(aotMod, wasmImports);
    instantiateMs += performance.now() - ti0;
    for (const r of manifest.aot_regions || []) {
      const pc = BigInt(r.addr);
      const fn = aotInst.exports[r.export];
      assert.equal(typeof fn, 'function', `Missing AOT export ${r.export}`);
      blocks.set(pc, fn);
      if (nextSlot >= Number(table.length)) {
        table.grow(4096n);
      }
      const slot = nextSlot++;
      table.set(BigInt(slot), fn);
      pcToSlot.set(pc, slot);
      installTailCache(pc, slot);
      ++aotRegionCount;
    }
  }

  const execStart = performance.now();
  let prevRegionPC = null;
  let prevReason = 1n;
  try {
    for (let step = 0; step < maxSteps; ++step) {
      const pc = getRip();
      executedPCs.set(pc, (executedPCs.get(pc) ?? 0) + 1);
      if (profileOutPath && prevRegionPC !== null && prevReason === 0n) {
        const edgeKey = `${prevRegionPC.toString(16)}:${pc.toString(16)}`;
        executedEdges.set(edgeKey, (executedEdges.get(edgeKey) ?? 0) + 1);
      }
      prevRegionPC = pc;
      let fn = blocks.get(pc);
      if (!fn) {
        ++jitFallbackBlocks;
        const tc0 = performance.now();
        const compiled = await probe.compile(pc, maxInsns, sampleLiveSpecGprs());
        compileMs += performance.now() - tc0;
        totalWasmBytes += compiled.wasmBytes.byteLength;
        totalDecodedInsns += compiled.decodedInsns;
        const ti0 = performance.now();
        const mod = await WebAssembly.compile(compiled.wasmBytes);
        const inst = await WebAssembly.instantiate(mod, wasmImports);
        instantiateMs += performance.now() - ti0;
        fn = inst.exports.run;
        blocks.set(pc, fn);
        if (nextSlot >= Number(table.length)) {
          table.grow(4096n);
        }
        const slot = nextSlot++;
        table.set(BigInt(slot), fn);
        pcToSlot.set(pc, slot);
        installTailCache(pc, slot);
      }

      view.setUint32(budgetOff, 0x7fffffff, true);
      ++blockTransitions;
      const reason = fn(frameBaseBig);
      prevReason = reason;
      if (reason === 0n) continue;
      const isX64Syscall = manifest.arch === 'x86_64' && (reason === 1n || reason === 7n);
      assert.ok(reason === 1n || isX64Syscall, `Unexpected exitReason ${reason} at PC=0x${getRip().toString(16)}`);
      if (isX64Syscall && reason === 1n) {
        setRip(getRip() + 2n);
      }

      ++syscallCount;
      const nr = isX64Syscall
        ? Number(view.getBigUint64(frameBase + frame.gregs, true))
        : Number(view.getBigUint64(syscallNrOff, true));
      if (isFastPidArch && !traceSyscalls &&
          ((manifest.arch === 'x86_64' && nr === 39) || (manifest.arch !== 'x86_64' && nr === 172))) {
        view.setBigUint64(retRegOff, 1000n, true);
        continue;
      }
      const x64ArgReg = [7, 6, 2, 10, 8, 9];
      const arg = i => isX64Syscall
        ? Number(view.getBigUint64(frameBase + frame.gregs + x64ArgReg[i] * 8, true))
        : Number(view.getBigUint64(frameBase + frame.syscall_args + i * 8, true));
      const name = syscallTable[nr] ?? `unknown_${nr}`;
      if (traceSyscalls) {
        console.error(`[syscall] ${name}(${nr}) args=[0x${arg(0).toString(16)}, 0x${arg(1).toString(16)}, 0x${arg(2).toString(16)}] pc=0x${getRip().toString(16)}`);
      }

      if (name === 'exit' || name === 'exit_group') {
        exitCode = arg(0) & 255;
        break;
      } else if (name === 'write') {
        const fd = arg(0);
        const ptr = arg(1);
        const count = arg(2);
        const slice = Buffer.from(bytes.subarray(ptr, ptr + count));
        if (fd === 1) {
          if (captureStdout) stdoutChunks.push(slice);
          else process.stdout.write(slice);
        } else if (fd === 2) {
          if (captureStdout) stderrChunks.push(slice);
          else process.stderr.write(slice);
        }
        setGpr(retRegIdx, count);
      } else if (name === 'writev') {
        const fd = arg(0);
        const iov = arg(1);
        const iovcnt = arg(2);
        const stepSz = manifest.is64 ? 16 : 8;
        let total = 0;
        for (let i = 0; i < iovcnt; ++i) {
          const base = manifest.is64 ? Number(view.getBigUint64(iov + i * stepSz, true)) : view.getUint32(iov + i * stepSz, true);
          const len = manifest.is64 ? Number(view.getBigUint64(iov + i * stepSz + 8, true)) : view.getUint32(iov + i * stepSz + 4, true);
          const slice = Buffer.from(bytes.subarray(base, base + len));
          if (fd === 1) {
            if (captureStdout) stdoutChunks.push(slice);
            else process.stdout.write(slice);
          } else if (fd === 2) {
            if (captureStdout) stderrChunks.push(slice);
            else process.stderr.write(slice);
          }
          total += len;
        }
        setGpr(retRegIdx, total);
      } else if (name === 'brk') {
        const req = arg(0);
        if (req !== 0 && req >= maxDataEnd && req < mmapCursor) {
          currentBrk = req;
        }
        setGpr(retRegIdx, currentBrk);
      } else if (name === 'mmap' || name === 'mmap2') {
        const addr = arg(0);
        const len = (arg(1) + 0xfff) & ~0xfff;
        if (addr !== 0) {
          setGpr(retRegIdx, addr);
        } else {
          mmapCursor -= len;
          bytes.fill(0, mmapCursor, mmapCursor + len);
          setGpr(retRegIdx, mmapCursor);
        }
      } else if (name === 'munmap' || name === 'mprotect' || name === 'madvise' || name === 'rt_sigaction' || name === 'rt_sigprocmask' || name === 'set_robust_list') {
        setGpr(retRegIdx, 0);
      } else if (name === 'rseq') {
        setGpr(retRegIdx, -38n); // -ENOSYS
      } else if (name === 'tgkill') {
        const sig = arg(2);
        if (sig === 6) {
          throw new Error(`Guest called abort() (tgkill SIGABRT) at PC=0x${getRip().toString(16)}`);
        }
        setGpr(retRegIdx, 0);
      } else if (name === 'mremap') {
        const oldAddr = arg(0);
        const oldSize = arg(1);
        const newSize = (arg(2) + 0xfff) & ~0xfff;
        if (newSize <= oldSize) {
          setGpr(retRegIdx, oldAddr);
        } else {
          mmapCursor -= newSize;
          bytes.fill(0, mmapCursor, mmapCursor + newSize);
          bytes.copyWithin(mmapCursor, oldAddr, oldAddr + oldSize);
          setGpr(retRegIdx, mmapCursor);
        }
      } else if (name === 'getpid' || name === 'gettid') {
        setGpr(retRegIdx, 1000);
      } else if (name === 'getuid' || name === 'geteuid' || name === 'getgid' || name === 'getegid') {
        setGpr(retRegIdx, 0);
      } else if (name === 'set_tid_address') {
        setGpr(retRegIdx, 1000);
      } else if (name === 'clock_gettime') {
        const tp = arg(1);
        const nowNs = process.hrtime.bigint();
        if (manifest.is64) {
          view.setBigUint64(tp, nowNs / 1_000_000_000n, true);
          view.setBigUint64(tp + 8, nowNs % 1_000_000_000n, true);
        } else {
          view.setUint32(tp, Number(nowNs / 1_000_000_000n), true);
          view.setUint32(tp + 4, Number(nowNs % 1_000_000_000n), true);
        }
        setGpr(retRegIdx, 0);
      } else if (name === 'getrandom') {
        const buf = arg(0);
        const len = arg(1);
        for (let i = 0; i < len; ++i) bytes[buf + i] = (i * 31 + 7) & 0xff;
        setGpr(retRegIdx, len);
      } else if (name === 'uname') {
        const uts = arg(0);
        const linuxUnameMachine = {
          arm64: 'aarch64',
          arm32: 'armv7l',
          riscv64: 'riscv64',
          riscv32: 'riscv32',
          x86_64: 'x86_64',
          x86_32: 'i686',
        }[manifest.arch] || manifest.arch;
        bytes.fill(0, uts, uts + 390);
        bytes.set(Buffer.from('Linux\0'), uts);
        bytes.set(Buffer.from('wasys\0'), uts + 65);
        bytes.set(Buffer.from('6.12.0-wasm\0'), uts + 130);
        bytes.set(Buffer.from(linuxUnameMachine + '\0'), uts + 260);
        setGpr(retRegIdx, 0);
      } else if (name === 'fstat' || name === 'newfstatat') {
        const fd = arg(0);
        const statPtr = name === 'fstat' ? arg(1) : arg(2);
        if ((fd === 1 || fd === 2) && statPtr > 0 && manifest.arch === 'arm64') {
          bytes.fill(0, statPtr, statPtr + 128);
          view.setUint32(statPtr + 16, 0x2190, true); // st_mode: S_IFCHR | 0620
          view.setUint32(statPtr + 20, 1, true);      // st_nlink
          view.setInt32(statPtr + 56, 4096, true);    // st_blksize
          setGpr(retRegIdx, 0);
        } else {
          setGpr(retRegIdx, -38n);
        }
      } else if (name === 'ioctl' || name === 'prlimit64' || name === 'readlinkat') {
        setGpr(retRegIdx, -38n); // -ENOSYS / harmless
      } else {
        throw new Error(`Unhandled ${manifest.arch} syscall ${nr} (${name}) at PC=0x${getRip().toString(16)}`);
      }
    }
  } finally {
    probe.close();
  }

  const totalWallMs = performance.now() - execStart;
  const execOnlyMs = Math.max(0, totalWallMs - compileMs - instantiateMs);
  assert.notEqual(exitCode, undefined, 'Guest ELF did not exit within maxSteps');
  if (profileOutPath) {
    const lines = [...executedPCs.entries()]
      .sort((a, b) => b[1] - a[1])
      .map(([pc]) => `0x${pc.toString(16)}`);
    for (const [edgeKey, count] of [...executedEdges.entries()].sort((a, b) => b[1] - a[1])) {
      const [srcHex, dstHex] = edgeKey.split(':');
      lines.push(`E 0x${srcHex} 0x${dstHex} ${count}`);
    }
    for (const [dst, count] of [...resolvedTargets.entries()].sort((a, b) => b[1] - a[1])) {
      lines.push(`R 0x${dst.toString(16)} ${count}`);
    }
    fs.writeFileSync(profileOutPath, lines.join('\n') + '\n');
  }
  return {
    arch: manifest.arch,
    exitCode,
    stdout: Buffer.concat(stdoutChunks).toString('utf8'),
    stderr: Buffer.concat(stderrChunks).toString('utf8'),
    compileMs,
    instantiateMs,
    execOnlyMs,
    totalWallMs,
    blockCount: blocks.size,
    executedRegionCount: executedPCs.size,
    aotRegionCount,
    jitFallbackBlocks,
    blockTransitions,
    syscalls: syscallCount,
    syscallCount,
    totalWasmBytes,
    totalDecodedInsns,
  };
}

export async function runHybridAotElf(probePath, elfPath, aotWasmPath, aotManifestPath, opts = {}) {
  return runGuestElf(probePath, elfPath, { ...opts, aotWasmPath, aotManifestPath });
}

export async function runOfflineAotElf(elfPath, aotWasmPath, aotManifestPath, {
  maxSteps = 200000,
  captureStdout = true,
} = {}) {
  const manifest = JSON.parse(fs.readFileSync(aotManifestPath, 'utf8'));
  const wasmBytes = fs.readFileSync(aotWasmPath);
  const frame = manifest.frame;
  const frameBase = 4096;
  const memory = new WebAssembly.Memory({
    initial: BigInt(manifest.memory_pages),
    maximum: BigInt(manifest.memory_pages),
    shared: true,
    address: 'i64',
  });
  const bytes = new Uint8Array(memory.buffer);
  const view = new DataView(memory.buffer);
  const elfBytes = fs.readFileSync(elfPath);

  for (const seg of manifest.segments) {
    const vaddr = Number(BigInt(seg.vaddr));
    bytes.fill(0, vaddr, vaddr + seg.memsz);
    bytes.set(elfBytes.subarray(seg.offset, seg.offset + seg.filesz), vaddr);
  }
  for (const rel of manifest.relocations || []) {
    view.setBigUint64(Number(BigInt(rel.addr)), BigInt(rel.val), true);
  }

  const tailCacheBase = bytes.length - 2 * 1024 * 1024;
  const globalEpochAddr = tailCacheBase - 64;
  const stackTop = tailCacheBase - 4096;
  const tc = manifest.tail_cache;
  bytes.fill(0, frameBase, frameBase + frame.size);
  view.setBigUint64(globalEpochAddr, 1n, true);
  view.setBigUint64(tailCacheBase, 1n, true);
  view.setBigUint64(frameBase + frame.tail_cache_ptr, BigInt(tailCacheBase), true);
  view.setBigUint64(frameBase + frame.global_epoch_ptr, BigInt(globalEpochAddr), true);
  if (frame.fast_pid_off) {
    view.setBigUint64(frameBase + frame.fast_pid_off, 1000n, true);
  }

  const setGpr = (idx, val) => {
    const off = idx < 16 ? frameBase + frame.gregs + idx * 8 : frameBase + frame.extgpr + (idx - 16) * 8;
    view.setBigUint64(off, BigInt.asUintN(64, BigInt(val)), true);
  };
  const getGpr = idx => {
    const off = idx < 16 ? frameBase + frame.gregs + idx * 8 : frameBase + frame.extgpr + (idx - 16) * 8;
    return view.getBigUint64(off, true);
  };
  const execSegRanges = (manifest.arch === 'arm64' || manifest.arch === 'riscv64')
    ? (manifest.segments || [])
        .filter(s => (s.flags & 1) !== 0)
        .map(s => [BigInt(s.vaddr), BigInt(s.vaddr) + BigInt(s.filesz)])
    : [];
  const sampleLiveSpecGprs = () => {
    if (execSegRanges.length === 0) return '';
    const minReg = manifest.arch === 'riscv64' ? 5 : 0;
    const maxReg = manifest.arch === 'riscv64' ? 32 : 30;
    const alignMask = manifest.arch === 'riscv64' ? 1n : 3n;
    const minBytes = manifest.arch === 'riscv64' ? 2n : 4n;
    const tokens = [];
    for (let r = minReg; r < maxReg; ++r) {
      const val = getGpr(r);
      if (val !== 0n && (val & alignMask) === 0n && execSegRanges.some(([lo, hi]) => val >= lo && val + minBytes <= hi)) {
        tokens.push(`${r}:${val.toString(16)}`);
        if (tokens.length >= 4) break;
      }
    }
    return tokens.join(' ');
  };
  const sp = stackTop - 1024;
  if (manifest.arch === 'arm64') setGpr(31, sp);
  else if (manifest.arch === 'x86_64') setGpr(4, sp);
  else setGpr(2, sp);
  view.setBigUint64(frameBase + frame.rip, BigInt(manifest.entry), true);
  const budgetOff = frameBase + frame.budget;
  const frameBaseBig = BigInt(frameBase);

  const table = new WebAssembly.Table({ element: 'anyfunc', initial: 4096n, address: 'i64' });
  const pcToSlot = new Map();
  const installTailCache = (pc, slot) => {
    const idx = Number((pc ^ (pc >> 16n) ^ (pc >> 48n)) & BigInt(tc.size - 1));
    const off = tailCacheBase + tc.entries_off + idx * 16;
    view.setBigUint64(off, pc, true);
    view.setUint32(off + 8, slot, true);
    view.setUint32(off + 12, 1, true);
  };
  const executedEdges = new Map();
  const resolvedTargets = new Map();
  const WafexResolveTailTarget = () => {
    const rip = view.getBigUint64(frameBase + frame.rip, true);
    if (profileOutPath) {
      resolvedTargets.set(rip, (resolvedTargets.get(rip) ?? 0) + 1);
    }
    const slot = pcToSlot.get(rip);
    if (slot !== undefined) {
      installTailCache(rip, slot);
      return BigInt(slot);
    }
    return 0n;
  };

  const t0 = performance.now();
  const mod = await WebAssembly.compile(wasmBytes);
  const inst = await WebAssembly.instantiate(mod, {
    env: { memory, __indirect_function_table: table, WafexResolveTailTarget },
  });
  const instantiateMs = performance.now() - t0;

  const blocks = new Map();
  let nextSlot = 1;
  for (const r of manifest.aot_regions || []) {
    const pc = BigInt(r.addr);
    const fn = inst.exports[r.export];
    assert.equal(typeof fn, 'function', `Missing AOT export ${r.export}`);
    const slot = nextSlot++;
    table.set(BigInt(slot), fn);
    pcToSlot.set(pc, slot);
    installTailCache(pc, slot);
    blocks.set(pc, fn);
  }

  const syscallTable = makeSyscallTable(manifest.arch);
  const retRegIdx = manifest.arch === 'arm64' || manifest.arch === 'arm32' ? 0 : (manifest.arch === 'x86_64' ? 0 : 10);
  const stdoutChunks = [];
  let exitCode;
  let blockTransitions = 0;

  const execStart = performance.now();
  for (let step = 0; step < maxSteps; ++step) {
    const pc = view.getBigUint64(frameBase + frame.rip, true);
    const fn = blocks.get(pc);
    assert.ok(fn, `Offline AOT missing region for PC=0x${pc.toString(16)}`);
    view.setUint32(budgetOff, 0x7fffffff, true);
    ++blockTransitions;
    const reason = fn(frameBaseBig);
    if (reason === 0n) continue;
    const isX64Syscall = manifest.arch === 'x86_64' && (reason === 1n || reason === 7n);
    assert.ok(reason === 1n || isX64Syscall, `Unexpected offline AOT exitReason ${reason}`);
    if (isX64Syscall && reason === 1n) {
      const curRip = view.getBigUint64(frameBase + frame.rip, true);
      view.setBigUint64(frameBase + frame.rip, curRip + 2n, true);
    }
    const nr = isX64Syscall
      ? Number(view.getBigUint64(frameBase + frame.gregs, true))
      : Number(view.getBigUint64(frameBase + frame.syscall_nr, true));
    const x64ArgReg = [7, 6, 2, 10, 8, 9];
    const arg = i => isX64Syscall
      ? Number(view.getBigUint64(frameBase + frame.gregs + x64ArgReg[i] * 8, true))
      : Number(view.getBigUint64(frameBase + frame.syscall_args + i * 8, true));
    const name = syscallTable[nr] ?? `unknown_${nr}`;
    if (name === 'exit' || name === 'exit_group') {
      exitCode = arg(0) & 255;
      break;
    } else if (name === 'write') {
      const fd = arg(0);
      const ptr = arg(1);
      const count = arg(2);
      const slice = Buffer.from(bytes.subarray(ptr, ptr + count));
      if (fd === 1) {
        if (captureStdout) stdoutChunks.push(slice);
        else process.stdout.write(slice);
      }
      setGpr(retRegIdx, count);
    } else if (name === 'getpid') {
      setGpr(retRegIdx, 1000n);
    } else {
      throw new Error(`Unhandled offline AOT ${manifest.arch} syscall ${nr} (${name})`);
    }
  }
  const execOnlyMs = performance.now() - execStart;
  assert.notEqual(exitCode, undefined, 'Offline AOT ELF did not exit within maxSteps');
  return {
    arch: manifest.arch,
    exitCode,
    stdout: Buffer.concat(stdoutChunks).toString('utf8'),
    instantiateMs,
    execOnlyMs,
    regionCount: blocks.size,
    blockTransitions,
    aotWasmBytes: wasmBytes.byteLength,
  };
}

if (import.meta.url === `file://${process.argv[1]}`) {
  const [, , probePath, elfPath] = process.argv;
  if (!probePath || !elfPath) {
    console.error('Usage: node run-guest-elf.mjs <WafexGuestELFProbe> <guest-elf>');
    process.exit(2);
  }
  const res = await runGuestElf(probePath, elfPath, { captureStdout: false });
  console.error(
    `[run-guest-elf] arch=${res.arch} exit=${res.exitCode} blocks=${res.blockCount} transitions=${res.blockTransitions} ` +
      `syscalls=${res.syscallCount} compile=${res.compileMs.toFixed(2)}ms inst=${res.instantiateMs.toFixed(2)}ms ` +
      `exec=${res.execOnlyMs.toFixed(2)}ms wasm=${res.totalWasmBytes}B`,
  );
  process.exitCode = res.exitCode;
}
