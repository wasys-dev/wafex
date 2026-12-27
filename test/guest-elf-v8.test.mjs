// SPDX-License-Identifier: MIT
import test from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { runGuestElf, runHybridAotElf, runOfflineAotElf } from './run-guest-elf.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, '..');
const probePath = process.env.WAFEX_GUEST_ELF_PROBE || path.join(repoRoot, 'build-fex-ir', 'Bin', 'WafexGuestELFProbe');

function hasTool(cmd) {
  try {
    execFileSync('which', [cmd], { stdio: 'ignore' });
    return true;
  } catch {
    return false;
  }
}

const FREESTANDING_SRC = `#include <stdint.h>
__attribute__((noinline)) static uint32_t fib(uint32_t n) {
  if (n < 2) return n;
  return fib(n - 1) + fib(n - 2);
}
__attribute__((noinline)) static uint32_t fnv1a_sum(uint32_t count) {
  uint32_t h = 0x811c9dc5u;
  uint8_t b = 13;
  for (uint32_t i = 0; i < count; ++i) {
    h ^= b;
    h *= 0x01000193u;
    b += 37;
  }
  return h;
}
static inline long sys_write(int fd, const void *buf, unsigned long len) {
#if defined(__aarch64__)
  register long x0 __asm__("x0") = fd;
  register long x1 __asm__("x1") = (long)buf;
  register long x2 __asm__("x2") = (long)len;
  register long x8 __asm__("x8") = 64;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
  return x0;
#elif defined(__arm__)
  register long r0 __asm__("r0") = fd;
  register long r1 __asm__("r1") = (long)buf;
  register long r2 __asm__("r2") = (long)len;
  register long r7 __asm__("r7") = 4;
  __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
  return r0;
#elif defined(__riscv)
  register long a0 __asm__("a0") = fd;
  register long a1 __asm__("a1") = (long)buf;
  register long a2 __asm__("a2") = (long)len;
  register long a7 __asm__("a7") = 64;
  __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) : "memory");
  return a0;
#elif defined(__x86_64__)
  long ret;
  __asm__ volatile("syscall"
                   : "=a"(ret)
                   : "a"(1L), "D"((long)fd), "S"((long)buf), "d"((long)len)
                   : "rcx", "r11", "memory");
  return ret;
#endif
}
static inline void __attribute__((noreturn)) sys_exit(int code) {
#if defined(__aarch64__)
  register long x0 __asm__("x0") = code;
  register long x8 __asm__("x8") = 93;
  __asm__ volatile("svc #0" : : "r"(x0), "r"(x8));
#elif defined(__arm__)
  register long r0 __asm__("r0") = code;
  register long r7 __asm__("r7") = 1;
  __asm__ volatile("svc #0" : : "r"(r0), "r"(r7));
#elif defined(__riscv)
  register long a0 __asm__("a0") = code;
  register long a7 __asm__("a7") = 93;
  __asm__ volatile("ecall" : : "r"(a0), "r"(a7));
#elif defined(__x86_64__)
  __asm__ volatile("syscall" : : "a"(60L), "D"((long)code) : "rcx", "r11");
#endif
  __builtin_unreachable();
}
void _start(void) {
  uint32_t ans = fib(15) + fnv1a_sum(1000);
  char out[9];
  for (int i = 7; i >= 0; --i) {
    uint32_t d = ans & 0xfu;
    out[i] = (char)(d < 10 ? ('0' + d) : ('a' + d - 10));
    ans >>= 4;
  }
  out[8] = '\\n';
  sys_write(1, out, 9);
  sys_exit(0);
}
`;

const GLIBC_SMOKE_SRC = `#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int main(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  char *buf = (char *)malloc(64);
  strcpy(buf, "sysmalloc-ok");
  double acc = 0.0;
  for (int i = 1; i <= 10; ++i) acc += (double)i * 0.5;
  printf("len=%zu str=%s sum=%.1f t=%ld\\n", strlen(buf), buf, acc, (long)(ts.tv_sec >= 0));
  free(buf);
  return 0;
}
`;

const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'wafex-guest-elf-'));
test.after(() => {
  fs.rmSync(tmpDir, { recursive: true, force: true });
});

const freestandingPath = path.join(tmpDir, 'freestanding.c');
fs.writeFileSync(freestandingPath, FREESTANDING_SRC);

const clangOk = hasTool('clang') && hasTool('ld.lld');
const aarch64GccOk = hasTool('aarch64-linux-gnu-gcc');

test('arm64 freestanding Linux ELF executes on unified FEXCore::IR -> Wasm64 JIT', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const elf = path.join(tmpDir, 'test_arm64');
  execFileSync('clang', ['--target=aarch64-linux-gnu', '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', '-Wl,-Ttext=0x400000', freestandingPath, '-o', elf]);
  const res = await runGuestElf(probePath, elf);
  assert.equal(res.arch, 'arm64');
  assert.equal(res.exitCode, 0);
  assert.equal(res.stdout, '3d8ebd3f\n');
});

test('arm32 freestanding Linux ELF executes on unified FEXCore::IR -> Wasm64 JIT', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const elf = path.join(tmpDir, 'test_arm32');
  execFileSync('clang', ['--target=armv7a-linux-gnueabihf', '-marm', '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', '-Wl,-Ttext=0x400000', freestandingPath, '-o', elf]);
  const res = await runGuestElf(probePath, elf);
  assert.equal(res.arch, 'arm32');
  assert.equal(res.exitCode, 0);
  assert.equal(res.stdout, '3d8ebd3f\n');
});

test('riscv64 freestanding Linux ELF executes on unified FEXCore::IR -> Wasm64 JIT', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const elf = path.join(tmpDir, 'test_rv64');
  execFileSync('clang', ['--target=riscv64-linux-gnu', '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', '-Wl,-Ttext=0x400000', freestandingPath, '-o', elf]);
  const res = await runGuestElf(probePath, elf);
  assert.equal(res.arch, 'riscv64');
  assert.equal(res.exitCode, 0);
  assert.equal(res.stdout, '3d8ebd3f\n');
});

test('riscv32 freestanding Linux ELF executes on unified FEXCore::IR -> Wasm64 JIT', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const elf = path.join(tmpDir, 'test_rv32');
  execFileSync('clang', ['--target=riscv32-linux-gnu', '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', '-Wl,-Ttext=0x400000', freestandingPath, '-o', elf]);
  const res = await runGuestElf(probePath, elf);
  assert.equal(res.arch, 'riscv32');
  assert.equal(res.exitCode, 0);
  assert.equal(res.stdout, '3d8ebd3f\n');
});

test('x86_64 freestanding Linux ELF executes on unified FEXCore::IR -> Wasm64 JIT', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const elf = path.join(tmpDir, 'test_x86_64');
  execFileSync('clang', ['--target=x86_64-linux-gnu', '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', '-Wl,-Ttext=0x2000000', freestandingPath, '-o', elf]);
  const res = await runGuestElf(probePath, elf);
  assert.equal(res.arch, 'x86_64');
  assert.equal(res.exitCode, 0);
  assert.equal(res.stdout, '3d8ebd3f\n');
});

test('arm64 static glibc Linux ELF executes malloc/printf/clock_gettime/FP on unified FEXCore::IR -> Wasm64 JIT', { skip: !aarch64GccOk && 'aarch64-linux-gnu-gcc not installed' }, async () => {
  const src = path.join(tmpDir, 'glibc_smoke.c');
  const elf = path.join(tmpDir, 'glibc_smoke');
  fs.writeFileSync(src, GLIBC_SMOKE_SRC);
  execFileSync('aarch64-linux-gnu-gcc', ['-O2', '-static', src, '-o', elf]);
  const res = await runGuestElf(probePath, elf);
  assert.equal(res.arch, 'arm64');
  assert.equal(res.exitCode, 0);
  assert.equal(res.stdout, 'len=12 str=sysmalloc-ok sum=27.5 t=1\n');
});

test('arm64 static glibc Linux ELF executes via --emit-aot hybrid AOT + JIT fallback', { skip: !aarch64GccOk && 'aarch64-linux-gnu-gcc not installed' }, async () => {
  const src = path.join(tmpDir, 'glibc_smoke_aot.c');
  const elf = path.join(tmpDir, 'glibc_smoke_aot');
  const aotWasm = `${elf}.aot.wasm`;
  const aotJson = `${elf}.aot.json`;
  fs.writeFileSync(src, GLIBC_SMOKE_SRC);
  execFileSync('aarch64-linux-gnu-gcc', ['-O2', '-static', src, '-o', elf]);
  execFileSync(probePath, ['--emit-hybrid-aot', elf, aotWasm, aotJson]);
  const res = await runHybridAotElf(probePath, elf, aotWasm, aotJson);
  assert.equal(res.arch, 'arm64');
  assert.equal(res.exitCode, 0);
  assert.equal(res.stdout, 'len=12 str=sysmalloc-ok sum=27.5 t=1\n');
  assert.ok(res.aotRegionCount > 0, `expected AOT regions > 0, got ${res.aotRegionCount}`);
});

test('arm64 static glibc Linux ELF executes via --emit-pgo-aot with zero JIT fallback', { skip: !aarch64GccOk && 'aarch64-linux-gnu-gcc not installed' }, async () => {
  const src = path.join(tmpDir, 'glibc_smoke_pgo.c');
  const elf = path.join(tmpDir, 'glibc_smoke_pgo');
  const prof = path.join(tmpDir, 'glibc_smoke_pgo.prof');
  const hybridWasm = `${elf}.hybrid.wasm`;
  const hybridJson = `${elf}.hybrid.json`;
  const pgoWasm = `${elf}.pgo.wasm`;
  const pgoJson = `${elf}.pgo.json`;
  fs.writeFileSync(src, GLIBC_SMOKE_SRC);
  execFileSync('aarch64-linux-gnu-gcc', ['-O2', '-static', src, '-o', elf]);

  const profRes = await runGuestElf(probePath, elf, { profileOutPath: prof });
  assert.equal(profRes.exitCode, 0);
  assert.ok(profRes.executedRegionCount > 0);

  execFileSync(probePath, ['--emit-hybrid-aot', elf, hybridWasm, hybridJson]);
  execFileSync(probePath, ['--emit-pgo-aot', elf, prof, pgoWasm, pgoJson]);

  const pgoRes = await runHybridAotElf(probePath, elf, pgoWasm, pgoJson);
  assert.equal(pgoRes.arch, 'arm64');
  assert.equal(pgoRes.exitCode, 0);
  assert.equal(pgoRes.stdout, 'len=12 str=sysmalloc-ok sum=27.5 t=1\n');
  assert.ok(pgoRes.aotRegionCount > 0);
  assert.equal(pgoRes.jitFallbackBlocks, 0, `expected 0 JIT fallbacks for PGO AOT, got ${pgoRes.jitFallbackBlocks}`);
  assert.ok(
    fs.statSync(pgoWasm).size < fs.statSync(hybridWasm).size,
    `expected PGO AOT wasm (${fs.statSync(pgoWasm).size}B) < full hybrid AOT (${fs.statSync(hybridWasm).size}B)`,
  );
});

for (const [arch, target, textBase] of [
  ['arm64', 'aarch64-linux-gnu', '0x400000'],
  ['riscv64', 'riscv64-linux-gnu', '0x400000'],
  ['x86_64', 'x86_64-linux-gnu', '0x2000000'],
]) {
  test(`${arch} offline --emit-aot executes standalone Wasm module with zero JIT fallback`, { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
    const elf = path.join(tmpDir, `aot_${arch}`);
    const outWasm = path.join(tmpDir, `aot_${arch}.wasm`);
    const outJson = path.join(tmpDir, `aot_${arch}.json`);
    execFileSync('clang', [`--target=${target}`, '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', `-Wl,-Ttext=${textBase}`, freestandingPath, '-o', elf]);
    execFileSync(probePath, ['--emit-aot', elf, outWasm, outJson, '2', '768']);
    const res = await runOfflineAotElf(elf, outWasm, outJson);
    assert.equal(res.arch, arch);
    assert.equal(res.exitCode, 0);
    assert.equal(res.stdout, '3d8ebd3f\n');
  });

  test(`${arch} freestanding Linux ELF executes via --emit-pgo-aot with zero JIT fallback`, { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
    const elf = path.join(tmpDir, `pgo_${arch}`);
    const prof = path.join(tmpDir, `pgo_${arch}.prof`);
    const pgoWasm = path.join(tmpDir, `pgo_${arch}.wasm`);
    const pgoJson = path.join(tmpDir, `pgo_${arch}.json`);
    execFileSync('clang', [`--target=${target}`, '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', `-Wl,-Ttext=${textBase}`, freestandingPath, '-o', elf]);
    const profRes = await runGuestElf(probePath, elf, { profileOutPath: prof });
    assert.equal(profRes.exitCode, 0);
    execFileSync(probePath, ['--emit-pgo-aot', elf, prof, pgoWasm, pgoJson]);
    const pgoRes = await runHybridAotElf(probePath, elf, pgoWasm, pgoJson);
    assert.equal(pgoRes.arch, arch);
    assert.equal(pgoRes.exitCode, 0);
    assert.equal(pgoRes.stdout, '3d8ebd3f\n');
    assert.ok(pgoRes.aotRegionCount > 0);
    assert.equal(pgoRes.jitFallbackBlocks, 0, `${arch} PGO AOT expected 0 JIT fallbacks, got ${pgoRes.jitFallbackBlocks}`);
  });
}

test('arm64/riscv64/x86_64 tail-call CallGraph propagation emits non-zero tail-call edges and executes cleanly', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const tailSrc = path.join(tmpDir, 'tail_call_aot.c');
  fs.writeFileSync(tailSrc, `
#include <stdint.h>
__attribute__((noinline)) uint64_t leaf(uint64_t x) { return (x ^ 0x55aau) + 17u; }
__attribute__((noinline)) uint64_t hop2(uint64_t x) { return leaf(x + 3u); }
__attribute__((noinline)) uint64_t hop1(uint64_t x) { return hop2(x * 2u); }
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
  volatile uint64_t seed = 10u;
  uint64_t v = hop1(seed); // leaf(23) = (23 ^ 0x55aa) + 17 = 21966 -> low byte 206
  sys_exit((int)(v & 0xffu));
}
`);
  for (const [arch, target, textBase] of [
    ['arm64', 'aarch64-linux-gnu', '0x400000'],
    ['riscv64', 'riscv64-linux-gnu', '0x400000'],
    ['x86_64', 'x86_64-linux-gnu', '0x2000000'],
  ]) {
    const elf = path.join(tmpDir, `tail_${arch}`);
    const outWasm = path.join(tmpDir, `tail_${arch}.wasm`);
    const outJson = path.join(tmpDir, `tail_${arch}.json`);
    execFileSync('clang', [`--target=${target}`, '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', `-Wl,-Ttext=${textBase}`, tailSrc, '-o', elf]);
    execFileSync(probePath, ['--emit-aot', elf, outWasm, outJson, '2', '768']);
    const manifest = JSON.parse(fs.readFileSync(outJson, 'utf8'));
    assert.ok(manifest.aot_tail_call_edges > 0, `${arch} expected aot_tail_call_edges > 0, got ${manifest.aot_tail_call_edges}`);
    const res = await runOfflineAotElf(elf, outWasm, outJson);
    assert.equal(res.arch, arch);
    assert.equal(res.exitCode, 206);
  }
});

test('arm64/riscv64/x86_64 PGO speculative indirect-call devirtualization emits DirectModuleIndirectTargets', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const indSrc = path.join(tmpDir, 'indirect_call_pgo.c');
  fs.writeFileSync(indSrc, `
#include <stdint.h>
__attribute__((noinline)) uint64_t step_fn(uint64_t x) {
  if (x & 1u) {
    __asm__ volatile("" : "+r"(x));
    return (x * 1315423911u) ^ (x >> 3);
  }
  return (x * 2654435761u) ^ (x >> 5);
}
__attribute__((noinline)) uint64_t apply_loop(uint64_t (*volatile fp)(uint64_t), uint64_t n) {
  uint64_t acc = 7u;
  for (uint64_t i = 0; i < n; ++i) {
    acc = fp(acc + i);
  }
  return acc;
}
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
  uint64_t (*volatile fn)(uint64_t) = step_fn;
  uint64_t v = apply_loop(fn, 64u);
  sys_exit((int)(v & 0xffu));
}
`);
  for (const [arch, target, textBase] of [
    ['arm64', 'aarch64-linux-gnu', '0x400000'],
    ['riscv64', 'riscv64-linux-gnu', '0x400000'],
    ['x86_64', 'x86_64-linux-gnu', '0x2000000'],
  ]) {
    const elf = path.join(tmpDir, `ind_${arch}`);
    const prof = path.join(tmpDir, `ind_${arch}.prof`);
    const pgoWasm = path.join(tmpDir, `ind_${arch}.wasm`);
    const pgoJson = path.join(tmpDir, `ind_${arch}.json`);
    execFileSync('clang', [`--target=${target}`, '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', `-Wl,-Ttext=${textBase}`, indSrc, '-o', elf]);
    const profRes = await runGuestElf(probePath, elf, { profileOutPath: prof });
    execFileSync(probePath, ['--emit-pgo-aot', elf, prof, pgoWasm, pgoJson]);
    const manifest = JSON.parse(fs.readFileSync(pgoJson, 'utf8'));
    assert.ok(manifest.aot_direct_indirect_targets >= 1, `${arch} expected aot_direct_indirect_targets >= 1, got ${manifest.aot_direct_indirect_targets}`);
    const pgoRes = await runHybridAotElf(probePath, elf, pgoWasm, pgoJson);
    assert.equal(pgoRes.arch, arch);
    assert.equal(pgoRes.exitCode, profRes.exitCode);
    assert.equal(pgoRes.jitFallbackBlocks, 0, `${arch} PGO indirect AOT expected 0 JIT fallbacks`);
  }
});

test('riscv64 direct multi-leaf JAL inlines in-block in pure JIT and offline AOT', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const rvSrc = path.join(tmpDir, 'rv64_leaf_inline.c');
  fs.writeFileSync(rvSrc, `
#include <stdint.h>
__attribute__((noinline)) uint64_t mix1(uint64_t x) { return (x ^ 0x5au) * 17u + 3u; }
__attribute__((noinline)) uint64_t mix2(uint64_t x) { return (x >> 2) + (x << 3) + 11u; }
static inline void __attribute__((noreturn)) sys_exit(int code) {
  register long a0 __asm__("a0") = code;
  register long a7 __asm__("a7") = 93;
  __asm__ volatile("ecall" : : "r"(a0), "r"(a7));
  __builtin_unreachable();
}
void _start(void) {
  uint64_t acc = 9u;
  for (int i = 0; i < 16; ++i) {
    acc = mix2(mix1(acc + (uint64_t)i));
  }
  sys_exit((int)(acc & 0xffu));
}
`);
  const elf = path.join(tmpDir, 'rv64_leaf_inline');
  execFileSync('clang', ['--target=riscv64-linux-gnu', '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', '-Wl,-Ttext=0x400000', rvSrc, '-o', elf]);
  const jitRes = await runGuestElf(probePath, elf);
  assert.equal(jitRes.arch, 'riscv64');
  assert.ok(jitRes.blockCount <= 2, `Expected in-block leaf JAL inlining (<=2 blocks), got ${jitRes.blockCount}`);
  const outWasm = path.join(tmpDir, 'rv64_leaf_inline.wasm');
  const outJson = path.join(tmpDir, 'rv64_leaf_inline.json');
  execFileSync(probePath, ['--emit-aot', elf, outWasm, outJson, '2', '768']);
  const aotRes = await runOfflineAotElf(elf, outWasm, outJson);
  assert.equal(aotRes.exitCode, jitRes.exitCode);
});

test('arm64 and riscv64 pure-JIT LiveSpecGPRs indirect pure-leaf BLR/JALR inlines without per-call transitions', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const specSrc = path.join(tmpDir, 'live_spec_leaf.c');
  fs.writeFileSync(specSrc, `
#include <stdint.h>
__attribute__((noinline)) uint64_t leaf_fn(uint64_t x) {
  return (x * 1315423911u) ^ (x >> 3);
}
__attribute__((noinline)) uint64_t apply_loop(uint64_t (*volatile fp)(uint64_t), uint64_t n) {
  uint64_t acc = 7u;
  for (uint64_t i = 0; i < n; ++i) {
    acc = fp(acc + i);
  }
  return acc;
}
static inline void __attribute__((noreturn)) sys_exit(int code) {
#if defined(__aarch64__)
  register long x0 __asm__("x0") = code;
  register long x8 __asm__("x8") = 93;
  __asm__ volatile("svc #0" : : "r"(x0), "r"(x8));
#elif defined(__riscv)
  register long a0 __asm__("a0") = code;
  register long a7 __asm__("a7") = 93;
  __asm__ volatile("ecall" : : "r"(a0), "r"(a7));
#endif
  __builtin_unreachable();
}
void _start(void) {
  uint64_t (*volatile fn)(uint64_t) = leaf_fn;
  uint64_t v = apply_loop(fn, 32u);
  sys_exit((int)(v & 0xffu));
}
`);
  for (const [arch, target] of [
    ['arm64', 'aarch64-linux-gnu'],
    ['riscv64', 'riscv64-linux-gnu'],
  ]) {
    const elf = path.join(tmpDir, `live_spec_${arch}`);
    execFileSync('clang', [`--target=${target}`, '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', '-Wl,-Ttext=0x400000', specSrc, '-o', elf]);
    const jitRes = await runGuestElf(probePath, elf);
    assert.equal(jitRes.arch, arch);
    assert.ok(jitRes.blockTransitions <= 8, `${arch} pure-JIT LiveSpecGPRs expected <=8 transitions, got ${jitRes.blockTransitions}`);
  }
});

test('x86_64 offline --emit-aot on indirect-call ELF executes with zero JIT fallback', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const x64IndSrc = path.join(tmpDir, 'x64_indirect_aot.c');
  fs.writeFileSync(x64IndSrc, `
#include <stdint.h>
__attribute__((noinline)) uint64_t leaf_step(uint64_t x) { return (x * 1315423911u) ^ (x >> 3); }
__attribute__((noinline)) uint64_t run_loop(uint64_t (*volatile fp)(uint64_t), uint64_t n) {
  uint64_t acc = 7u;
  for (uint64_t i = 0; i < n; ++i) acc = fp(acc + i);
  return acc;
}
void _start(void) {
  uint64_t (*volatile fn)(uint64_t) = leaf_step;
  uint64_t v = run_loop(fn, 64u);
  __asm__ volatile("syscall" : : "a"(60), "D"((long)(v & 0xffu)) : "rcx", "r11", "memory");
  __builtin_unreachable();
}
`);
  const elf = path.join(tmpDir, 'x64_indirect_aot');
  const outWasm = path.join(tmpDir, 'x64_indirect_aot.wasm');
  const outJson = path.join(tmpDir, 'x64_indirect_aot.json');
  execFileSync('clang', ['--target=x86_64-linux-gnu', '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', '-Wl,-Ttext=0x2000000', x64IndSrc, '-o', elf]);
  const jitRes = await runGuestElf(probePath, elf);
  execFileSync(probePath, ['--emit-aot', elf, outWasm, outJson, '2', '768']);
  const aotRes = await runHybridAotElf(probePath, elf, outWasm, outJson);
  assert.equal(aotRes.arch, 'x86_64');
  assert.equal(aotRes.exitCode, jitRes.exitCode);
  assert.equal(aotRes.jitFallbackBlocks, 0, 'x86_64 indirect-call offline AOT expected 0 JIT fallbacks');
});

test('arm64, riscv64, and x86_64 offline --emit-aot handles call-in-loop + indirect tail-call with zero JIT fallback', { skip: !clangOk && 'clang/ld.lld not installed' }, async () => {
  const src = path.join(tmpDir, 'multiarch_aot_loop_tail.c');
  fs.writeFileSync(src, `
#include <stdint.h>
typedef uint64_t (*fn_t)(uint64_t);
__attribute__((noinline)) uint64_t step_add(uint64_t x) {
  return (x * 6364136223846793005ULL + 1442695040888963407ULL) ^ (x >> 11);
}
__attribute__((noinline)) uint64_t dispatch(fn_t f, uint64_t x) {
  return f(x);
}
__attribute__((noinline)) uint64_t loop_driver(fn_t f, uint64_t n) {
  uint64_t acc = 17u;
  for (uint64_t i = 0; i < n; ++i) {
    acc = dispatch(f, acc ^ i);
  }
  return acc;
}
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
  fn_t volatile fp = step_add;
  uint64_t v = loop_driver(fp, 24u);
  sys_exit((int)(v & 0xffu));
}
`);
  for (const [arch, target, ttext] of [
    ['arm64', 'aarch64-linux-gnu', '0x400000'],
    ['riscv64', 'riscv64-linux-gnu', '0x400000'],
    ['x86_64', 'x86_64-linux-gnu', '0x2000000'],
  ]) {
    const elf = path.join(tmpDir, `aot_loop_tail_${arch}`);
    const outWasm = path.join(tmpDir, `aot_loop_tail_${arch}.wasm`);
    const outJson = path.join(tmpDir, `aot_loop_tail_${arch}.json`);
    execFileSync('clang', [`--target=${target}`, '-O2', '-ffreestanding', '-nostdlib', '-fuse-ld=lld', `-Wl,-Ttext=${ttext}`, src, '-o', elf]);
    const jitRes = await runGuestElf(probePath, elf);
    execFileSync(probePath, ['--emit-aot', elf, outWasm, outJson, '2', '768']);
    const aotRes = await runOfflineAotElf(elf, outWasm, outJson);
    assert.equal(aotRes.arch, arch);
    assert.equal(aotRes.exitCode, jitRes.exitCode, `${arch} offline AOT exitCode mismatch`);
  }
});

test('x86_64 CVTPD2PS/CVTSD2SS and 128-bit VCVTPS2PH preserve PE and cross-lane MXCSR flags on unmasked OE/UE', {
  skip: (!clangOk || !hasTool('nm')) && 'clang/ld.lld/nm not installed',
}, () => {
  const wasmIrProbe = process.env.WAFEX_WASM_IR_PROBE || path.join(repoRoot, 'build-fex-ir', 'Bin', 'WasmIRProbe');
  const runElf = path.join(repoRoot, 'test', 'run-elf.mjs');
  assert.ok(fs.existsSync(wasmIrProbe), `WasmIRProbe missing at ${wasmIrProbe}`);

  const cases = [
    // Bug 2: EmitF64ToF32Lane must keep PE on unmasked OE/UE iff the unscaled f64 significand exceeds 24 bits.
    { name: 'cvtpd2ps_oe_inexact', insn: 'cvtpd2ps %xmm0, %xmm0', data: '.quad 0x7e37e43c8800759c, 0x3ff0000000000000', mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1ba8 },
    { name: 'cvtpd2ps_oe_exact', insn: 'cvtpd2ps %xmm0, %xmm0', data: '.quad 0x47f0000000000000, 0x3ff0000000000000', mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1b88 },
    { name: 'cvtpd2ps_ue_subnorm_inexact', insn: 'cvtpd2ps %xmm0, %xmm0', data: '.quad 0x0000000001000001, 0x3ff0000000000000', mxcsr: 0x1780, code: 5, expectMxcsr: 0x17b2 },
    { name: 'cvtpd2ps_ue_subnorm_exact', insn: 'cvtpd2ps %xmm0, %xmm0', data: '.quad 0x0000000000ffffff, 0x3ff0000000000000', mxcsr: 0x1780, code: 5, expectMxcsr: 0x1792 },
    { name: 'cvtsd2ss_ue_norm_inexact', insn: 'cvtsd2ss %xmm0, %xmm0', data: '.quad 0x3800000010000000, 0x3ff0000000000000', mxcsr: 0x1780, code: 5, expectMxcsr: 0x17b0 },
    { name: 'cvtsd2ss_ue_norm_exact', insn: 'cvtsd2ss %xmm0, %xmm0', data: '.quad 0x3800000020000000, 0x3ff0000000000000', mxcsr: 0x1780, code: 5, expectMxcsr: 0x1790 },
    // Bug 1: EmitFilterHalfConversionFlags must only suppress lower flags on unmasked IE/DE, not OE/UE.
    { name: 'vcvtps2ph_oe_inexact', insn: 'vcvtps2ph $4, %xmm0, %xmm1', data: '.long 0x47c35000, 0x3f800000, 0x3f800000, 0x3f800000', mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1ba8 },
    { name: 'vcvtps2ph_oe_exact', insn: 'vcvtps2ph $4, %xmm0, %xmm1', data: '.long 0x47800000, 0x3f800000, 0x3f800000, 0x3f800000', mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1b88 },
    { name: 'vcvtps2ph_ue_subnorm_inexact', insn: 'vcvtps2ph $4, %xmm0, %xmm1', data: '.long 0x00000001, 0x3f800000, 0x3f800000, 0x3f800000', mxcsr: 0x1780, code: 5, expectMxcsr: 0x17b2 },
    { name: 'vcvtps2ph_cross_oe_subnorm', insn: 'vcvtps2ph $4, %xmm0, %xmm1', data: '.long 0x47c35000, 0x00000001, 0x3f800000, 0x3f800000', mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1bba },
    { name: 'vcvtps2ph_cross_ue_overflow', insn: 'vcvtps2ph $4, %xmm0, %xmm1', data: '.long 0x00000001, 0x47c35000, 0x3f800000, 0x3f800000', mxcsr: 0x1780, code: 5, expectMxcsr: 0x17ba },
    { name: 'vcvtps2ph_unmasked_ie', insn: 'vcvtps2ph $4, %xmm0, %xmm1', data: '.long 0x7f812345, 0x47c35000, 0x3f800000, 0x3f800000', mxcsr: 0x1f00, code: 7, expectMxcsr: 0x1f01 },
    { name: 'vcvtps2ph_unmasked_de', insn: 'vcvtps2ph $4, %xmm0, %xmm1', data: '.long 0x00000001, 0x47c35000, 0x3f800000, 0x3f800000', mxcsr: 0x1e80, code: 5, expectMxcsr: 0x1e82 },
  ];

  for (const tc of cases) {
    const asmPath = path.join(tmpDir, `${tc.name}.S`);
    const elfPath = path.join(tmpDir, tc.name);
    fs.writeFileSync(asmPath, `.section .rodata
.balign 16
mxcsr_in: .long 0x${tc.mxcsr.toString(16)}
.balign 16
src_vec: ${tc.data}
.section .text
.global _start
.type _start,@function
_start:
  ldmxcsr mxcsr_in(%rip)
  movdqa src_vec(%rip), %xmm0
.global fault_insn
fault_insn:
  ${tc.insn}
  mov $1, %edi
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
`);
    execFileSync('clang', [
      '--target=x86_64-unknown-linux-gnu', '-msse2', '-mavx', '-mf16c',
      '-nostdlib', '-static', '-Wl,--build-id=none', asmPath, '-o', elfPath,
    ]);
    const nmOut = execFileSync('nm', [elfPath], { encoding: 'utf8' });
    const match = nmOut.match(/^([0-9a-fA-F]+)\s+\S+\s+fault_insn$/m);
    assert.ok(match, `${tc.name}: fault_insn symbol missing`);
    const rip = `0x${match[1]}`;
    execFileSync(process.execPath, [
      runElf, wasmIrProbe, elfPath,
      `--expect-fault=8,19,${tc.code},${rip}`,
      `--expect-fault-mxcsr=0x${tc.expectMxcsr.toString(16)}`,
    ], { stdio: 'pipe' });
  }
});

test('WafexGuestELFProbe rejects malformed/overflowing ELF headers cleanly without OOB reads', () => {
  assert.ok(fs.existsSync(probePath), `WafexGuestELFProbe missing at ${probePath}`);
  const makeElf64Header = (opts = {}) => {
    const buf = Buffer.alloc(opts.size || 256, 0);
    buf.writeUInt32BE(0x7f454c46, 0);
    buf[4] = 2; // ELFCLASS64
    buf[5] = 1; // ELFDATA2LSB
    buf[6] = 1; // EV_CURRENT
    buf.writeUInt16LE(opts.eType ?? 2, 16); // ET_EXEC
    buf.writeUInt16LE(opts.eMachine ?? 62, 18); // EM_X86_64
    buf.writeUInt32LE(1, 20);
    buf.writeBigUInt64LE(opts.eEntry ?? 0x400000n, 24);
    buf.writeBigUInt64LE(opts.ePhoff ?? 64n, 32);
    buf.writeBigUInt64LE(opts.eShoff ?? 0n, 40);
    buf.writeUInt16LE(64, 52);
    buf.writeUInt16LE(opts.ePhentsize ?? 56, 54);
    buf.writeUInt16LE(opts.ePhnum ?? 0, 56);
    buf.writeUInt16LE(opts.eShentsize ?? 64, 58);
    buf.writeUInt16LE(opts.eShnum ?? 0, 60);
    return buf;
  };
  const runLoad = (name, buf) => {
    const p = path.join(tmpDir, `${name}.elf`);
    fs.writeFileSync(p, buf);
    const r = spawnSync(probePath, ['--load', p], { encoding: 'utf8' });
    assert.equal(r.signal, null, `${name} crashed with signal ${r.signal}`);
    return r;
  };

  // 1. e_phentsize < sizeof(Elf64_Phdr)
  assert.equal(runLoad('bad_phentsize', makeElf64Header({ ePhentsize: 16, ePhnum: 1 })).status, 1);

  // 2. Wrapped e_phoff near UINT64_MAX must not OOB memcpy (cleanly rejected: 0 PT_LOAD segments)
  const wrapPh = makeElf64Header({ ePhoff: 0xfffffffffffffff8n, ePhnum: 2 });
  assert.equal(runLoad('wrap_phoff', wrapPh).status, 1);

  // 3. PT_LOAD with p_filesz > p_memsz
  const badLoad = makeElf64Header({ ePhnum: 1 });
  badLoad.writeUInt32LE(1, 64); // PT_LOAD
  badLoad.writeUInt32LE(5, 68); // PF_R|PF_X
  badLoad.writeBigUInt64LE(0n, 72); // p_offset
  badLoad.writeBigUInt64LE(0x400000n, 80); // p_vaddr
  badLoad.writeBigUInt64LE(128n, 96); // p_filesz
  badLoad.writeBigUInt64LE(64n, 104); // p_memsz < p_filesz
  assert.equal(runLoad('filesz_gt_memsz', badLoad).status, 1);

  // 4. PT_LOAD with p_vaddr + p_memsz u64 wrap
  const wrapLoad = makeElf64Header({ ePhnum: 1 });
  wrapLoad.writeUInt32LE(1, 64);
  wrapLoad.writeUInt32LE(5, 68);
  wrapLoad.writeBigUInt64LE(0n, 72);
  wrapLoad.writeBigUInt64LE(0xfffffffffffff000n, 80);
  wrapLoad.writeBigUInt64LE(0n, 96);
  wrapLoad.writeBigUInt64LE(0x2000n, 104);
  assert.equal(runLoad('wrap_pt_load', wrapLoad).status, 1);

  // 5. Unterminated STRTAB string referenced by STT_FUNC symbol (with 1 valid PT_LOAD so LoadELFFile succeeds cleanly)
  const unterm = makeElf64Header({ size: 512, ePhoff: 64n, ePhnum: 1, eShoff: 128n, eShnum: 2 });
  unterm.writeUInt32LE(1, 64); // PT_LOAD
  unterm.writeUInt32LE(5, 68); // PF_R|PF_X
  unterm.writeBigUInt64LE(0n, 72);
  unterm.writeBigUInt64LE(0x400000n, 80);
  unterm.writeBigUInt64LE(64n, 96);
  unterm.writeBigUInt64LE(64n, 104);
  // Section 0: SHT_SYMTAB (offset=256, size=24, link=1, entsize=24)
  unterm.writeUInt32LE(2, 128 + 4); // SHT_SYMTAB
  unterm.writeBigUInt64LE(256n, 128 + 24);
  unterm.writeBigUInt64LE(24n, 128 + 32);
  unterm.writeUInt32LE(1, 128 + 40); // sh_link = 1
  unterm.writeBigUInt64LE(24n, 128 + 56);
  // Section 1: SHT_STRTAB (offset=300, size=8, filled with 'A' and no NUL)
  unterm.writeUInt32LE(3, 192 + 4);
  unterm.writeBigUInt64LE(300n, 192 + 24);
  unterm.writeBigUInt64LE(8n, 192 + 32);
  // Elf64_Sym at 256: st_name=0, st_info=STT_FUNC(2), st_value=0x400000, st_size=16
  unterm.writeUInt32LE(0, 256);
  unterm[256 + 4] = 2;
  unterm.writeBigUInt64LE(0x400000n, 256 + 8);
  unterm.writeBigUInt64LE(16n, 256 + 16);
  unterm.fill(0x41, 300, 308);
  assert.equal(runLoad('unterminated_strtab', unterm).status, 0);
});
