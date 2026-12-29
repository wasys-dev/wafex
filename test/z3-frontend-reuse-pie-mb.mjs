// SPDX-License-Identifier: MIT
// Z3 W498: opt-in MultiBlockJIT cross-process frontend reuse on a realistic
// multi-function (120+ blocks) x86-64 static PIE across distinct ASLR load biases.
// Exercises real guest execution in V8, frontend call savings, compile_ms &
// wall_ms A/B, bounded eviction, changed-bytes rejection, incompatible
// MultiBlockJIT/SingleBlockJIT option & epoch provenance rejection, and 1-bit
// wire tamper rejection. Default OFF flags remain untouched.
import { execFileSync, spawnSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const probe = path.resolve(process.argv[2] || path.join(__dirname, '..', 'build-fex-ir', 'Bin', 'WafexGuestELFProbe'));
const runner = path.join(__dirname, 'run-guest-elf.mjs');
const tmp = fs.mkdtempSync(path.join(process.env.RUNNER_TEMP || os.tmpdir(), 'z3w498-'));

const NUM_FNS = 120;
const MUT_FNS = 12;

function generatePieSource() {
  const fns = [];
  for (let i = 0; i < NUM_FNS; ++i) {
    const k = i < MUT_FNS ? 'MUTATION_K' : `${(i * 131 + 17) & 0xff}u`;
    const c1 = ((i * 2654435761) >>> 0) || 1;
    const c2 = ((i * 2246822519 + 0x9e3779b9) >>> 0) || 3;
    const mode = i % 5;
    if (mode === 0) {
      fns.push(`__attribute__((noinline)) static uint32_t fn_${i}(uint32_t x, uint32_t y) {
  uint32_t h = x ^ 0x${c1.toString(16)}u;
  for (uint32_t j = 0; j < ${(i % 4) + 3}u; ++j) {
    h ^= y + j + ${k};
    h *= 0x01000193u;
    if (h & 4u) h = (h << 5) | (h >> 27);
    else h += 0x${c2.toString(16)}u;
  }
  return h ^ (y >> 3);
}`);
    } else if (mode === 1) {
      fns.push(`__attribute__((noinline)) static uint32_t fn_${i}(uint32_t x, uint32_t y) {
  uint32_t a = x + ${k}, b = y ^ 0x${c1.toString(16)}u;
  uint32_t s = (a ^ b) & 7u;
  uint32_t r = s ? ((a << s) | (a >> (32u - s))) : a;
  if (r < b) r ^= b + 0x${c2.toString(16)}u;
  else r -= (b >> 2) ^ ${k};
  return r + (a * 3u) + ((x & 0xffu) * 17u);
}`);
    } else if (mode === 2) {
      fns.push(`__attribute__((noinline)) static uint32_t fn_${i}(uint32_t x, uint32_t y) {
  uint32_t c = x ^ (y << 3) ^ ${k};
  for (uint32_t j = 0; j < 4u; ++j) {
    c = (c & 1u) ? ((c >> 1) ^ 0xedb88320u) : (c >> 1);
    c ^= 0x${c1.toString(16)}u >> j;
  }
  return c + y + 0x${c2.toString(16)}u;
}`);
    } else if (mode === 3) {
      const prev = i > 0 ? `fn_${i - 1}(x ^ 0x55u, y + 1u)` : `(x + y)`;
      fns.push(`__attribute__((noinline)) static uint32_t fn_${i}(uint32_t x, uint32_t y) {
  uint32_t v = x * 0x${((c1 | 1) >>> 0).toString(16)}u + ${k};
  if (v & 8u) return v ^ ${prev};
  return (v + y) ^ 0x${c2.toString(16)}u;
}`);
    } else {
      fns.push(`__attribute__((noinline)) static uint32_t fn_${i}(uint32_t x, uint32_t y) {
  uint32_t acc = ${k};
  switch ((x ^ y) & 3u) {
    case 0: acc += x ^ 0x${c1.toString(16)}u; break;
    case 1: acc ^= x + (y * 13u) + 0x${c2.toString(16)}u; break;
    case 2: acc = (x + y) * 0x9e37u; break;
    default: acc = ((x >> 4) | (y << 4)) ^ 0x${c1.toString(16)}u; break;
  }
  return acc + (acc >> 13);
}`);
    }
  }
  const calls = Array.from({ length: NUM_FNS }, (_, i) => `  h = fn_${i}(h, ${i + 1}u);`).join('\n');
  return `#include <stdint.h>
#ifndef MUTATION_K
#define MUTATION_K 19u
#endif
static const char MSG[] = "z3w498 mbpie ";
${fns.join('\n')}
static inline long sys_write(int fd, const void *buf, unsigned long len) {
  long ret;
  __asm__ volatile("syscall" : "=a"(ret) : "a"(1L), "D"((long)fd), "S"((long)buf), "d"((long)len) : "rcx", "r11", "memory");
  return ret;
}
static inline void __attribute__((noreturn)) sys_exit(int code) {
  __asm__ volatile("syscall" : : "a"(60L), "D"((long)code) : "rcx", "r11");
  __builtin_unreachable();
}
void _start(void) {
  uint32_t h = 0x811c9dc5u;
${calls}
  char out[32];
  unsigned n = 0;
  for (; MSG[n] != 0; ++n) out[n] = MSG[n];
  for (int i = 7; i >= 0; --i) {
    uint32_t d = (h >> (i * 4)) & 0xfu;
    out[n++] = (char)(d < 10 ? ('0' + d) : ('a' + d - 10));
  }
  out[n++] = '\\n';
  sys_write(1, out, n);
  sys_exit(0);
}
`;
}

function buildPie(name, defines) {
  const src = path.join(tmp, `${name}.c`);
  const elf = path.join(tmp, name);
  fs.writeFileSync(src, generatePieSource());
  execFileSync('clang', ['--target=x86_64-linux-gnu', '-O2', '-ffreestanding', '-fno-builtin', '-nostdlib',
    '-fuse-ld=lld', '-fPIE', '-static-pie', ...defines, src, '-o', elf]);
  const hdr = fs.readFileSync(elf).subarray(0, 18);
  if (hdr.readUInt16LE(16) !== 3) throw new Error(`${name} is not ET_DYN (PIE)`);
  return elf;
}

function sleepMs(ms) {
  Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);
}

function parseKV(line) {
  const out = {};
  for (const tok of line.trim().split(/\s+/)) {
    const eq = tok.indexOf('=');
    if (eq > 0) out[tok.slice(0, eq)] = tok.slice(eq + 1);
  }
  return out;
}

const usedBias = new Set();
function freshBias() {
  for (;;) {
    const b = crypto.randomInt(0x1000, 0x3f00) * 0x1000;
    if (!usedBias.has(b)) { usedBias.add(b); return b; }
  }
}

function launch(label, elf, reuseEnv, multiblock = '1') {
  const bias = freshBias();
  const env = {
    ...process.env,
    WAFEX_GUEST_ELF_LOAD_BIAS: `0x${bias.toString(16)}`,
    WAFEX_GUEST_ELF_MULTIBLOCK: multiblock,
  };
  for (const k of Object.keys(env)) if (k.startsWith('WAFEX_FRONTEND_REUSE_')) delete env[k];
  const statsPath = path.join(tmp, `stats-${label}.txt`);
  if (reuseEnv) {
    Object.assign(env, reuseEnv);
    env.WAFEX_FRONTEND_REUSE_STATS = statsPath;
  }
  const t0 = performance.now();
  const r = spawnSync(process.execPath, [runner, probe, elf], { env, encoding: 'utf8', maxBuffer: 64 << 20 });
  const wallMs = performance.now() - t0;
  const m = /\[run-guest-elf\] arch=(\S+) exit=(\d+) blocks=(\d+) transitions=(\d+) syscalls=(\d+) compile=([\d.]+)ms inst=([\d.]+)ms exec=([\d.]+)ms wasm=(\d+)B/.exec(r.stderr || '');
  let reuse = {};
  if (reuseEnv) {
    for (let i = 0; i < 300 && !fs.existsSync(statsPath); ++i) sleepMs(50);
    if (fs.existsSync(statsPath)) {
      const lines = fs.readFileSync(statsPath, 'utf8').split('\n').filter(l => l.startsWith('WAFEX_FRONTEND_REUSE '));
      if (lines.length) reuse = parseKV(lines[lines.length - 1].slice('WAFEX_FRONTEND_REUSE '.length));
    }
  }
  const res = {
    label, bias, status: r.status, stdout: r.stdout || '', wallMs,
    exit: m ? Number(m[2]) : -1, blocks: m ? Number(m[3]) : -1, transitions: m ? Number(m[4]) : -1,
    syscalls: m ? Number(m[5]) : -1, compileMs: m ? Number(m[6]) : -1, instMs: m ? Number(m[7]) : -1,
    execMs: m ? Number(m[8]) : -1, wasmBytes: m ? Number(m[9]) : -1, reuse,
  };
  const n = k => (reuse[k] === undefined ? -1 : Number(reuse[k]));
  console.log(`[Z3-W498-RUN] label=${label} mb=${multiblock} bias=0x${bias.toString(16)} status=${r.status} exit=${res.exit} ` +
    `stdout=${JSON.stringify(res.stdout.trim())} blocks=${res.blocks} transitions=${res.transitions} syscalls=${res.syscalls} ` +
    `compile_ms=${res.compileMs.toFixed(2)} inst_ms=${res.instMs.toFixed(2)} exec_ms=${res.execMs.toFixed(2)} wall_ms=${wallMs.toFixed(2)} ` +
    `wasm_bytes=${res.wasmBytes} lookups=${n('lookups')} hits=${n('hits')} misses=${n('misses')} skipped=${n('skipped')} ` +
    `decodes=${n('decodes')} recorded=${n('recorded')} record_rejects=${n('record_rejects')} imported=${n('imported')} ` +
    `import_failed=${n('import_failed')} import_ms=${n('import_ms')} lookup_ms=${n('lookup_ms')} frontend_ms=${n('frontend_ms')} ` +
    `export_ms=${n('export_ms')} wire_bytes=${n('wire_bytes')} size=${n('size')} cap=${n('cap')} evictions=${n('evictions')} ` +
    `verify_exact=${n('verify_exact')} verify_mismatch=${n('verify_mismatch')} inv_ok=${n('inv_ok')}` +
    (reuse.prefix_idx !== undefined
      ? ` prefix_idx=${reuse.prefix_idx} t=${reuse.t0}/${reuse.t1}/${reuse.t2}/${reuse.t3} probes=${reuse.probes} page_cross=${reuse.page_cross} rebind_decl=${reuse.rebind_decl} diag_mask_nz=${reuse.diag_mask_nz} diag_rej=${reuse.diag_rej_hist} first_rej=${reuse.diag_first_rej}`
      : ''));
  if (r.status !== 0) {
    process.stderr.write(r.stderr || '');
  }
  return res;
}

const failures = [];
function expect(cond, what) {
  if (!cond) failures.push(what);
}

try {
  const elfA = buildPie('mbpie_a', []);
  const elfM = buildPie('mbpie_m', ['-DMUTATION_K=71u']);
  const dir = path.join(tmp, 'cache');
  fs.mkdirSync(dir);
  const wire = path.join(dir, 'frontend-reuse.wire');

  const off = [launch('off1', elfA, null), launch('off2', elfA, null), launch('off3', elfA, null)];
  const expectedA = off[0].stdout;
  const offM = launch('offM', elfM, null);
  const expectedM = offM.stdout;
  const cold = launch('cold', elfA, { WAFEX_FRONTEND_REUSE_DIR: dir, WAFEX_FRONTEND_REUSE_WRITE: '1' });
  const on = [
    launch('on1', elfA, { WAFEX_FRONTEND_REUSE_DIR: dir }),
    launch('on2', elfA, { WAFEX_FRONTEND_REUSE_DIR: dir }),
    launch('on3', elfA, { WAFEX_FRONTEND_REUSE_DIR: dir }),
  ];
  const verify = launch('verify', elfA, { WAFEX_FRONTEND_REUSE_DIR: dir, WAFEX_FRONTEND_REUSE_VERIFY: '1' });
  const cap = launch('cap', elfA, { WAFEX_FRONTEND_REUSE_DIR: dir, WAFEX_FRONTEND_REUSE_CAP: '32' });
  const mut = launch('mut', elfM, { WAFEX_FRONTEND_REUSE_DIR: dir, WAFEX_FRONTEND_REUSE_VERIFY: '1' });
  const provEp = launch('prov_epoch', elfA, { WAFEX_FRONTEND_REUSE_DIR: dir, WAFEX_FRONTEND_REUSE_EPOCH: '2' });
  const provOpt = launch('prov_opt_sb', elfA, { WAFEX_FRONTEND_REUSE_DIR: dir }, '0');
  const tamperDir = path.join(tmp, 'tamper');
  fs.mkdirSync(tamperDir);
  const tw = fs.readFileSync(wire);
  tw[tw.length >> 1] ^= 0x01;
  fs.writeFileSync(path.join(tamperDir, 'frontend-reuse.wire'), tw);
  const tamper = launch('tamper', elfA, { WAFEX_FRONTEND_REUSE_DIR: tamperDir });

  const all = [...off, offM, cold, ...on, verify, cap, mut, provEp, provOpt, tamper];
  const num = (r, k) => Number(r.reuse[k] ?? -1);
  const avg = (arr, f) => arr.reduce((s, r) => s + f(r), 0) / arr.length;

  expect(/^z3w498 mbpie [0-9a-f]{8}\n$/.test(expectedA), 'off output format');
  expect(expectedM !== expectedA, 'mutated program must produce different output');
  for (const r of all) {
    const want = (r.label === 'mut' || r.label === 'offM') ? expectedM : expectedA;
    expect(r.status === 0 && r.exit === 0, `${r.label} exit 0`);
    expect(r.stdout === want, `${r.label} stdout`);
  }
  expect(new Set(all.map(r => r.bias)).size === all.length, 'distinct load biases');
  expect(num(cold, 'recorded') >= 100 && fs.existsSync(wire), 'cold recorded >= 100 + wire written');
  for (const r of on) {
    expect(num(r, 'imported') >= 100 && num(r, 'hits') >= 90, `${r.label} imported+hits>=90`);
    expect(num(r, 'decodes') === num(r, 'misses'), `${r.label} decodes==misses`);
    expect(num(r, 'inv_ok') === 1, `${r.label} inv_ok`);
  }
  expect(num(verify, 'hits') >= 90 && num(verify, 'verify_exact') === num(verify, 'hits') && num(verify, 'verify_mismatch') === 0,
    'verify byte-exact');
  expect(num(cap, 'size') <= 32 && num(cap, 'evictions') > 0 && num(cap, 'inv_ok') === 1, 'cap bounded');
  expect(num(mut, 'misses') >= MUT_FNS && num(mut, 'verify_mismatch') === 0 && num(mut, 'verify_exact') === num(mut, 'hits'),
    'mut rejects changed bytes & stays byte-exact');
  expect(num(provEp, 'hits') === 0, 'prov epoch zero hits');
  expect(num(provOpt, 'hits') === 0, 'prov opt (sb vs mb) zero hits');
  expect(num(tamper, 'import_failed') === 1 && num(tamper, 'hits') === 0 && num(tamper, 'imported') === 0, 'tamper fail-closed');

  const offBlocks = avg(off, r => r.blocks);
  const onDecodes = avg(on, r => num(r, 'decodes'));
  const onHits = avg(on, r => num(r, 'hits'));
  const offCompile = avg(off, r => r.compileMs), onCompile = avg(on, r => r.compileMs);
  const offWall = avg(off, r => r.wallMs), onWall = avg(on, r => r.wallMs);
  const savedPct = offBlocks > 0 ? (100 * (offBlocks - onDecodes)) / offBlocks : 0;
  const compSavedPct = offCompile > 0 ? (100 * (offCompile - onCompile)) / offCompile : 0;
  const wallSavedPct = offWall > 0 ? (100 * (offWall - onWall)) / offWall : 0;
  console.log(`[${failures.length ? 'FAIL' : 'PASS'}] Z3 W498 MultiBlockPieFrontendReuse: guest=x86_64_mb_static_pie fns=${NUM_FNS} launches=${all.length} ` +
    `exit0=${all.filter(r => r.status === 0 && r.exit === 0).length}/${all.length} ` +
    `stdout_ok=${all.filter(r => r.stdout === ((r.label === 'mut' || r.label === 'offM') ? expectedM : expectedA)).length}/${all.length} ` +
    `distinct_biases=${new Set(all.map(r => r.bias)).size}/${all.length} output=${JSON.stringify(expectedA.trim())} ` +
    `off_blocks=${offBlocks.toFixed(1)} off_frontend_calls=${offBlocks.toFixed(1)} on_frontend_calls=${onDecodes.toFixed(1)} on_hits=${onHits.toFixed(1)} ` +
    `frontend_calls_saved_pct=${savedPct.toFixed(1)} codegen_calls_off=${offBlocks.toFixed(1)} codegen_calls_on=${avg(on, r => r.blocks).toFixed(1)} codegen_calls_saved=0 ` +
    `off_compile_ms=${offCompile.toFixed(2)} on_compile_ms=${onCompile.toFixed(2)} compile_saved_pct=${compSavedPct.toFixed(1)} ` +
    `off_wall_ms=${offWall.toFixed(2)} on_wall_ms=${onWall.toFixed(2)} wall_saved_pct=${wallSavedPct.toFixed(1)} ` +
    `on_import_ms=${avg(on, r => num(r, 'import_ms')).toFixed(3)} on_lookup_ms=${avg(on, r => num(r, 'lookup_ms')).toFixed(3)} ` +
    `cold_recorded=${num(cold, 'recorded')} cold_record_rejects=${num(cold, 'record_rejects')} cold_wire_bytes=${num(cold, 'wire_bytes')} ` +
    `verify=${num(verify, 'verify_exact')}/${num(verify, 'hits')} cap_size=${num(cap, 'size')} cap_evictions=${num(cap, 'evictions')} ` +
    `mut_hits=${num(mut, 'hits')} mut_misses=${num(mut, 'misses')} mut_verify=${num(mut, 'verify_exact')}/${num(mut, 'hits')} ` +
    `prov_epoch_hits=${num(provEp, 'hits')} prov_opt_hits=${num(provOpt, 'hits')} tamper_import_failed=${num(tamper, 'import_failed')} tamper_hits=${num(tamper, 'hits')} ` +
    `failures=${failures.length}`);
  if (failures.length) {
    console.log(`[Z3-W498-FAILURES] ${failures.join('; ')}`);
    process.exitCode = 1;
  }
} finally {
  fs.rmSync(tmp, { recursive: true, force: true });
}
