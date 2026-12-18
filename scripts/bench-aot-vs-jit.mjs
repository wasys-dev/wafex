#!/usr/bin/env node
// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import { execFileSync, spawn } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { performance } from 'node:perf_hooks';
import { fileURLToPath } from 'node:url';
import { runGuestElf } from '../test/run-guest-elf.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, '..');
const probePath = process.env.WAFEX_GUEST_ELF_PROBE || path.join(repoRoot, 'build-fex-ir', 'Bin', 'WafexGuestELFProbe');

const WORKLOADS = {
  int_fib_rec: `
__attribute__((noinline)) uint32_t fib(uint32_t n) {
  if (n < 2) return n;
  return fib(n - 1) + fib(n - 2);
}
uint64_t bench_main(void) {
  uint64_t acc = 0;
  for (int i = 0; i < 40; ++i) acc += fib(24);
  return acc;
}`,
  int_sieve: `
static uint8_t flags[8192];
uint64_t bench_main(void) {
  uint64_t total = 0;
  for (int iter = 0; iter < 60; ++iter) {
    for (int i = 0; i < 8192; ++i) flags[i] = 1;
    uint32_t count = 0;
    for (int i = 2; i < 8192; ++i) {
      if (flags[i]) {
        for (int j = i + i; j < 8192; j += i) flags[j] = 0;
        ++count;
      }
    }
    total += count;
  }
  return total;
}`,
  int_fnv_crc: `
uint64_t bench_main(void) {
  uint32_t h = 0x811c9dc5u;
  uint8_t b = 13;
  for (uint32_t i = 0; i < 2000000u; ++i) {
    h ^= b;
    h *= 0x01000193u;
    b += 37;
  }
  return h;
}`,
  fp_matmul: `
static double A[32][32], B[32][32], C[32][32];
uint64_t bench_main(void) {
  for (int i = 0; i < 32; ++i)
    for (int j = 0; j < 32; ++j) {
      A[i][j] = (double)(i + j) * 0.13;
      B[i][j] = (double)(i - j) * 0.27;
      C[i][j] = 0.0;
    }
  for (int r = 0; r < 20; ++r)
    for (int i = 0; i < 32; ++i)
      for (int k = 0; k < 32; ++k) {
        double a = A[i][k];
        for (int j = 0; j < 32; ++j) C[i][j] += a * B[k][j];
      }
  return (uint64_t)(long)C[15][15];
}`,
  syscall_getpid: `
static inline long raw_getpid(void) {
#if defined(__aarch64__)
  register long x0 __asm__("x0");
  register long x8 __asm__("x8") = 172;
  __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
  return x0;
#elif defined(__riscv)
  register long a0 __asm__("a0");
  register long a7 __asm__("a7") = 172;
  __asm__ volatile("ecall" : "=r"(a0) : "r"(a7) : "memory");
  return a0;
#elif defined(__x86_64__)
  long ret;
  __asm__ volatile("syscall" : "=a"(ret) : "a"(39) : "rcx", "r11", "memory");
  return ret;
#endif
}
uint64_t bench_main(void) {
  uint64_t sum = 0;
  for (uint32_t i = 0; i < 500000u; ++i) sum += (uint64_t)raw_getpid();
  return sum;
}`,
  multi_func_call: `
__attribute__((noinline)) uint32_t step4(uint32_t x) { return (x ^ 0x9e3779b9u) * 0x01000193u; }
__attribute__((noinline)) uint32_t step3(uint32_t x) { return step4(x + 17u) ^ (x >> 3); }
__attribute__((noinline)) uint32_t step2(uint32_t x) { return step3(x * 3u + 5u) + step4(x + 1u); }
__attribute__((noinline)) uint32_t step1(uint32_t x) { return step2(x ^ 0x55u) + 7u; }
uint64_t bench_main(void) {
  uint32_t acc = 12345u;
  for (uint32_t i = 0; i < 200000u; ++i) acc = step1(acc + i);
  return acc;
}`,
  simd_saxpy: `
static float saxpy_x[512];
static float saxpy_y[512];
uint64_t bench_main(void) {
  for (int i = 0; i < 512; ++i) {
    saxpy_x[i] = (float)(i & 31) * 0.25f;
    saxpy_y[i] = (float)((i + 3) & 31) * 0.5f;
  }
  const float a = 1.75f;
  for (int rep = 0; rep < 80; ++rep) {
    for (int i = 0; i < 512; ++i) {
      saxpy_y[i] += a * saxpy_x[i];
    }
  }
  return (uint64_t)(saxpy_y[0] + saxpy_y[255] + saxpy_y[511]);
}`,
  int_qsort_leaf: `
__attribute__((noinline)) uint64_t leaf_cmp(uint64_t x) {
  return (x * 1315423911u) ^ (x >> 3);
}
__attribute__((noinline)) uint64_t apply_indirect(uint64_t (*volatile fp)(uint64_t), uint64_t n) {
  uint64_t acc = 7u;
  for (uint64_t i = 0; i < n; ++i) {
    acc = fp(acc + i);
  }
  return acc;
}
uint64_t bench_main(void) {
  uint64_t (*volatile fn)(uint64_t) = leaf_cmp;
  return apply_indirect(fn, 100000u);
}`,
};

function makeHarness(body) {
  return `#include <stdint.h>
${body}
static inline void __attribute__((noreturn)) sys_exit(int code) {
#if defined(__aarch64__)
  register long x0 __asm__("x0") = code;
  register long x8 __asm__("x8") = 93;
  __asm__ volatile("svc #0" : : "r"(x0), "r"(x8));
#elif defined(__riscv)
  register long a0 __asm__("a0") = code;
  register long a7 __asm__("a7") = 93;
  __asm__ volatile("ecall" : : "r"(a0), "r"(a7));
#elif defined(__x86_64__)
  __asm__ volatile("syscall" : : "a"(60), "D"((long)code) : "rcx", "r11", "memory");
#endif
  __builtin_unreachable();
}
void _start(void) {
  volatile uint64_t res = bench_main();
  (void)res;
  sys_exit(0);
}
`;
}

class BatchProbe {
  constructor(elfPath) {
    this.proc = spawn(probePath, ['--serve', elfPath], { stdio: ['pipe', 'pipe', 'inherit'] });
    this.buf = Buffer.alloc(0);
    this.waiters = [];
    this.proc.stdout.on('data', chunk => {
      this.buf = Buffer.concat([this.buf, chunk]);
      while (this.waiters.length > 0 && this.buf.length >= 16) {
        const status = this.buf.readUInt32LE(0);
        const len = this.buf.readUInt32LE(4);
        const count = this.buf.readUInt32LE(8);
        const compileUs = this.buf.readUInt32LE(12);
        if (this.buf.length < 16 + len) break;
        const payload = this.buf.subarray(16, 16 + len);
        this.buf = this.buf.subarray(16 + len);
        const w = this.waiters.shift();
        if (status !== 0) w.reject(new Error(`Batch/Region failed: ${payload.toString('utf8')}`));
        else w.resolve({ wasmBytes: new Uint8Array(payload), count, compileUs });
      }
    });
  }
  cmd(line) {
    return new Promise((resolve, reject) => {
      this.waiters.push({ resolve, reject });
      this.proc.stdin.write(line + '\n');
    });
  }
  close() {
    this.proc.stdin.write('Q\n');
    this.proc.stdin.end();
  }
}

async function runAotElf(elfPath, { mode = 1, maxInsns = 768 } = {}) {
  const manifest = JSON.parse(execFileSync(probePath, ['--load', elfPath], { encoding: 'utf8' }));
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
    bytes.fill(0, vaddr, vaddr + seg.memsz);
    bytes.set(elfBytes.subarray(seg.offset, seg.offset + seg.filesz), vaddr);
    maxDataEnd = Math.max(maxDataEnd, vaddr + seg.memsz);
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

  const sp = stackTop - 1024;
  const setGpr = (idx, val) => {
    const off = idx < 16 ? frameBase + frame.gregs + idx * 8 : frameBase + frame.extgpr + (idx - 16) * 8;
    view.setBigUint64(off, BigInt.asUintN(64, BigInt(val)), true);
  };
  if (manifest.arch === 'arm64') setGpr(31, sp);
  else if (manifest.arch === 'x86_64') setGpr(4, sp);
  else setGpr(2, sp);
  view.setBigUint64(frameBase + frame.rip, BigInt(manifest.entry), true);
  view.setUint32(frameBase + frame.budget, 0x7fffffff, true);

  const table = new WebAssembly.Table({ element: 'anyfunc', initial: 4096n, address: 'i64' });
  const pcToSlot = new Map();
  const installTailCache = (pc, slot) => {
    const idx = Number((pc ^ (pc >> 16n) ^ (pc >> 48n)) & BigInt(tc.size - 1));
    const off = tailCacheBase + tc.entries_off + idx * 16;
    view.setBigUint64(off, pc, true);
    view.setUint32(off + 8, slot, true);
    view.setUint32(off + 12, 1, true);
  };
  const WafexResolveTailTarget = () => {
    const rip = view.getBigUint64(frameBase + frame.rip, true);
    const slot = pcToSlot.get(rip);
    if (slot !== undefined) {
      installTailCache(rip, slot);
      return BigInt(slot);
    }
    return 0n;
  };

  const funcs = (manifest.functions || []).filter(f => f.name !== '_start');
  const seenAddr = new Set([BigInt(manifest.entry).toString(16)]);
  const ordered = [{ addr: manifest.entry, ret: false }];
  for (const f of funcs) {
    const hex = BigInt(f.addr).toString(16);
    if (!seenAddr.has(hex)) {
      seenAddr.add(hex);
      ordered.push({ addr: f.addr, ret: mode >= 1 });
    }
  }
  for (const rAddr of (manifest.return_targets || [])) {
    const hex = BigInt(rAddr).toString(16);
    if (!seenAddr.has(hex)) {
      seenAddr.add(hex);
      ordered.push({ addr: rAddr, ret: true });
    }
  }
  const cg = manifest.call_graph || {};
  const indirectRets = manifest.indirect_return_targets || [];
  const tokList = ordered.map(e => {
    const hex = BigInt(e.addr).toString(16);
    const key = `0x${hex}`;
    const callers = [...new Set([...(cg[key] || []), ...indirectRets])].map(r => BigInt(r).toString(16));
    const retSuffix = e.ret ? ':ret' : '';
    const atSuffix = (mode >= 1 && callers.length > 0) ? `@${callers.join(',')}` : '';
    return `${hex}${retSuffix}${atSuffix}`;
  }).join(' ');

  const probe = new BatchProbe(elfPath);
  let aotRes;
  let instMs = 0;
  let v8CompileMs = 0;
  const blocks = new Map();
  let nextSlot = 1;
  let transitions = 0;
  let exitCode;

  try {
    aotRes = await probe.cmd(`B ${mode} ${maxInsns} ${tokList}`);
    const t0 = performance.now();
    const mod = await WebAssembly.compile(aotRes.wasmBytes);
    const t1 = performance.now();
    v8CompileMs = t1 - t0;
    const inst = await WebAssembly.instantiate(mod, {
      env: { memory, __indirect_function_table: table, WafexResolveTailTarget },
    });
    instMs = performance.now() - t1;

    const exportedFns = Object.keys(inst.exports)
      .filter(k => /^b\d+$/.test(k))
      .sort((a, b) => Number(a.slice(1)) - Number(b.slice(1)))
      .map(k => inst.exports[k]);
    assert.equal(exportedFns.length, ordered.length, 'Expected 1 exported block fn per AOT region');

    for (let i = 0; i < ordered.length; ++i) {
      const pc = BigInt(ordered[i].addr);
      const slot = nextSlot++;
      table.set(BigInt(slot), exportedFns[i]);
      pcToSlot.set(pc, slot);
      installTailCache(pc, slot);
      blocks.set(pc, exportedFns[i]);
    }

    const tExec0 = performance.now();
    while (true) {
      const pc = view.getBigUint64(frameBase + frame.rip, true);
      let fn = blocks.get(pc);
      if (!fn) {
        const res = await probe.cmd(`C ${pc.toString(16)} ${maxInsns}`);
        const sub = await WebAssembly.instantiate(res.wasmBytes, {
          env: { memory, __indirect_function_table: table, WafexResolveTailTarget },
        });
        fn = sub.instance.exports.run;
        const slot = nextSlot++;
        table.set(BigInt(slot), fn);
        pcToSlot.set(pc, slot);
        installTailCache(pc, slot);
        blocks.set(pc, fn);
      }
      view.setUint32(frameBase + frame.budget, 0x7fffffff, true);
      ++transitions;
      const reason = fn(BigInt(frameBase));
      if (reason === 0n) continue;
      if (reason === 1n || (manifest.arch === 'x86_64' && reason === 7n)) {
        const isX64 = manifest.arch === 'x86_64';
        const nr = isX64
          ? Number(view.getBigUint64(frameBase + frame.gregs, true))
          : Number(view.getBigUint64(frameBase + frame.syscall_nr, true));
        if ((!isX64 && (nr === 93 || nr === 94)) || (isX64 && (nr === 60 || nr === 231))) {
          const arg0Idx = isX64 ? 7 : 0;
          exitCode = Number(view.getBigUint64(frameBase + frame.gregs + arg0Idx * 8, true));
          break;
        }
        if (isX64 && nr === 39) {
          view.setBigUint64(frameBase + frame.gregs, 1000n, true);
          if (reason === 1n) {
            const curRip = view.getBigUint64(frameBase + frame.rip, true);
            view.setBigUint64(frameBase + frame.rip, curRip + 2n, true);
          }
          continue;
        }
        throw new Error(`Unexpected syscall ${nr} in AOT mode`);
      }
      throw new Error(`Unexpected exit reason ${reason}`);
    }
    const execMs = performance.now() - tExec0;
    return {
      exitCode,
      fexCompileMs: aotRes.compileUs / 1000,
      v8CompileMs,
      instMs,
      execMs,
      wasmBytes: aotRes.wasmBytes.byteLength,
      modules: 1 + Math.max(0, blocks.size - ordered.length),
      transitions,
    };
  } finally {
    probe.close();
  }
}

function median(arr) {
  const s = [...arr].sort((a, b) => a - b);
  return s[Math.floor(s.length / 2)];
}

const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'wafex-aot-bench-'));
process.env.WAFEX_FAST_PID = '1';

try {
  const rows = [];
  for (const [arch, target] of [
    ['arm64', 'aarch64-linux-gnu'],
    ['riscv64', 'riscv64-linux-gnu'],
    ['x86_64', 'x86_64-linux-gnu'],
  ]) {
    for (const [name, src] of Object.entries(WORKLOADS)) {
      console.error(`[bench] running ${arch} ${name}...`);
      const cPath = path.join(tmpDir, `${name}.c`);
      const elfPath = path.join(tmpDir, `${name}_${arch}`);
      fs.writeFileSync(cPath, makeHarness(src));
      const extraFlags = [];
      const textBase = arch === 'x86_64' ? '0x2000000' : '0x400000';
      execFileSync('clang', [`--target=${target}`, '-O2', ...extraFlags, '-ffreestanding', '-nostdlib', '-fuse-ld=lld', `-Wl,-Ttext=${textBase}`, cPath, '-o', elfPath]);

      const jitExec = [], aotExec = [], aotDirectExec = [], aotStaticExec = [];
      let jitMeta, aotMeta, aotDirectMeta, aotStaticMeta;
      for (let r = 0; r < 3; ++r) {
        const j = await runGuestElf(probePath, elfPath, { maxInsns: 768 });
        jitExec.push(j.execOnlyMs);
        jitMeta = j;

        const a = await runAotElf(elfPath, { mode: 0 });
        aotExec.push(a.execMs);
        aotMeta = a;

        const d = await runAotElf(elfPath, { mode: 1 });
        aotDirectExec.push(d.execMs);
        aotDirectMeta = d;

        const s = await runAotElf(elfPath, { mode: 2 });
        aotStaticExec.push(s.execMs);
        aotStaticMeta = s;
        assert.equal(s.exitCode, j.exitCode, `Exit code mismatch on ${arch} ${name}: static=${s.exitCode} jit=${j.exitCode}`);
      }

      const jMed = median(jitExec);
      const aMed = median(aotExec);
      const dMed = median(aotDirectExec);
      const sMed = median(aotStaticExec);
      const jitColdMs = jitMeta.compileMs + jitMeta.instantiateMs + jMed;
      const aotOfflineStartMs = aotStaticMeta.v8CompileMs + aotStaticMeta.instMs + sMed;
      rows.push({
        arch,
        workload: name,
        jitMs: jMed.toFixed(2),
        aotBatchMs: aMed.toFixed(2),
        aotDirectMs: dMed.toFixed(2),
        aotStaticMs: sMed.toFixed(2),
        speedupDirect: `${(jMed / Math.max(0.01, dMed)).toFixed(2)}x`,
        speedupStatic: `${(jMed / Math.max(0.01, sMed)).toFixed(2)}x`,
        jitColdMs: jitColdMs.toFixed(2),
        aotStartMs: aotOfflineStartMs.toFixed(2),
        coldSpeedup: `${(jitColdMs / Math.max(0.01, aotOfflineStartMs)).toFixed(2)}x`,
        jitMods: jitMeta.blockCount,
        aotMods: aotStaticMeta.modules,
        jitTrans: jitMeta.blockTransitions,
        aotTrans: aotStaticMeta.transitions,
        aotFexMs: aotStaticMeta.fexCompileMs.toFixed(2),
        aotV8Ms: aotStaticMeta.v8CompileMs.toFixed(2),
        aotBytes: aotStaticMeta.wasmBytes,
      });
    }
  }
  console.table(rows);
} finally {
  fs.rmSync(tmpDir, { recursive: true, force: true });
}
