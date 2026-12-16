// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, "..");
const MULTIARCH_BIN = path.join(REPO_ROOT, "build-host", "wafex-multiarch");

const OFF_GPR = 0;
const OFF_PC = 256;
const OFF_SYSCALL_NR = 296;
const OFF_SYSCALL_ARGS = 304;
const OFF_SYSCALL_RET = 352;
const OFF_TRAP_PC = 392;
const OFF_TRAP_INSN = 400;

async function runGuestElfInV8(elfPath, arch, workDir) {
  const wasmPath = path.join(workDir, `${arch}.wasm`);
  const memPath = path.join(workDir, `${arch}.mem`);
  const metaPath = path.join(workDir, `${arch}.meta.json`);

  execFileSync(MULTIARCH_BIN, ["--compile-elf", elfPath, wasmPath, memPath, metaPath], { stdio: "pipe" });
  const meta = JSON.parse(fs.readFileSync(metaPath, "utf8"));
  assert.equal(meta.arch, arch);

  const memBytes = fs.readFileSync(memPath);
  const wasmBytes = fs.readFileSync(wasmPath);
  const guestPages = Math.ceil(memBytes.length / 65536);
  const memory = new WebAssembly.Memory({
    initial: BigInt(guestPages + 16),
    maximum: 16384n,
    shared: true,
    address: "i64",
  });
  const u8 = new Uint8Array(memory.buffer);
  u8.set(memBytes, 0);

  const statePtr = memBytes.length;
  const dv = new DataView(memory.buffer);
  const baseVAddr = BigInt(meta.guestMemBaseVAddr);
  const spReg = arch === "arm64" ? 31 : arch === "arm32" ? 13 : 2;
  dv.setBigUint64(statePtr + OFF_PC, BigInt(meta.entryPC), true);
  dv.setBigUint64(statePtr + OFF_GPR + spReg * 8, BigInt(meta.stackPointer), true);

  const table = new WebAssembly.Table({ initial: 4096, element: "anyfunc" });
  const pcToSlot = new Map();
  let nextSlot = 0;
  let stdout = "";
  let exited = false;
  let exitCode = -1;

  const isArm32 = arch === "arm32";
  const nrWrite = isArm32 ? 4 : 64;
  const nrExit1 = isArm32 ? 1 : 93;
  const nrExit2 = isArm32 ? 248 : 94;

  const imports = {
    env: {
      memory,
      table,
      syscall: (sPtr) => {
        const ptr = Number(sPtr);
        const nr = Number(dv.getBigInt64(ptr + OFF_SYSCALL_NR, true));
        const a0 = dv.getBigUint64(ptr + OFF_SYSCALL_ARGS + 0, true);
        const a1 = dv.getBigUint64(ptr + OFF_SYSCALL_ARGS + 8, true);
        const a2 = dv.getBigUint64(ptr + OFF_SYSCALL_ARGS + 16, true);
        if (nr === nrWrite) {
          const off = Number(a1 - baseVAddr);
          const len = Number(a2);
          if (Number(a0) === 1) stdout += Buffer.from(u8.subarray(off, off + len)).toString("utf8");
          dv.setBigInt64(ptr + OFF_SYSCALL_RET, BigInt(len), true);
          return 0;
        }
        if (nr === nrExit1 || nr === nrExit2) {
          exited = true;
          exitCode = Number(BigInt.asIntN(32, a0));
          return 1;
        }
        dv.setBigInt64(ptr + OFF_SYSCALL_RET, -38n, true);
        return 0;
      },
      resolve_block: (_sPtr, pcBig) => {
        const pc = BigInt.asUintN(64, pcBig);
        const existing = pcToSlot.get(pc);
        if (existing !== undefined) return existing;
        const blockWasmPath = path.join(workDir, `dyn_${arch}_${pc.toString(16)}.wasm`);
        execFileSync(
          MULTIARCH_BIN,
          ["--compile-block", arch, memPath, meta.guestMemBaseVAddr, "0x" + pc.toString(16), blockWasmPath],
          { stdio: "pipe" }
        );
        const mod = new WebAssembly.Module(fs.readFileSync(blockWasmPath));
        const inst = new WebAssembly.Instance(mod, imports);
        const slot = nextSlot++;
        table.set(slot, inst.exports.run);
        pcToSlot.set(pc, slot);
        return slot;
      },
    },
  };

  const mod = await WebAssembly.compile(wasmBytes);
  const inst = await WebAssembly.instantiate(mod, imports);
  for (const [name, val] of Object.entries(inst.exports)) {
    if (name.startsWith("b_") && typeof val === "function") {
      const pc = BigInt("0x" + name.slice(2));
      const slot = nextSlot++;
      table.set(slot, val);
      pcToSlot.set(pc, slot);
    }
  }

  const t0 = performance.now();
  const reason = Number(inst.exports.run(BigInt(statePtr)));
  const elapsedMs = performance.now() - t0;
  if (!exited) {
    const trapPC = dv.getBigUint64(statePtr + OFF_TRAP_PC, true);
    const trapInsn = dv.getUint32(statePtr + OFF_TRAP_INSN, true);
    throw new Error(`${arch} did not exit cleanly: reason=${reason}, trapPC=0x${trapPC.toString(16)}, trapInsn=0x${trapInsn.toString(16)}`);
  }
  return { exitCode, stdout, elapsedMs, meta };
}

const ARCH_SPECS = [
  {
    arch: "arm64",
    compile: (cPath, elfPath) =>
      execFileSync("aarch64-linux-gnu-gcc", ["-O2", "-nostdlib", "-static", "-fno-stack-protector", cPath, "-o", elfPath]),
    asmSys: `
static inline long sys_write(int fd, const void *buf, unsigned long len) {
  register long x0 __asm__("x0") = fd;
  register long x1 __asm__("x1") = (long)buf;
  register long x2 __asm__("x2") = (long)len;
  register long x8 __asm__("x8") = 64;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
  return x0;
}
static inline __attribute__((noreturn)) void sys_exit(int code) {
  register long x0 __asm__("x0") = code;
  register long x8 __asm__("x8") = 94;
  __asm__ volatile("svc #0" : : "r"(x0), "r"(x8));
  __builtin_unreachable();
}`,
  },
  {
    arch: "riscv64",
    compile: (cPath, elfPath) =>
      execFileSync("clang", ["--target=riscv64-linux-gnu", "-march=rv64gc", "-O2", "-nostdlib", "-static", "-fuse-ld=lld", "-Wl,-e,_start", cPath, "-o", elfPath]),
    asmSys: `
static inline long sys_write(int fd, const void *buf, unsigned long len) {
  register long a0 __asm__("a0") = fd;
  register long a1 __asm__("a1") = (long)buf;
  register long a2 __asm__("a2") = (long)len;
  register long a7 __asm__("a7") = 64;
  __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) : "memory");
  return a0;
}
static inline __attribute__((noreturn)) void sys_exit(int code) {
  register long a0 __asm__("a0") = code;
  register long a7 __asm__("a7") = 94;
  __asm__ volatile("ecall" : : "r"(a0), "r"(a7));
  __builtin_unreachable();
}`,
  },
  {
    arch: "riscv32",
    compile: (cPath, elfPath) =>
      execFileSync("clang", ["--target=riscv32-linux-gnu", "-march=rv32gc", "-O2", "-nostdlib", "-static", "-fuse-ld=lld", "-Wl,-e,_start", cPath, "-o", elfPath]),
    asmSys: `
static inline long sys_write(int fd, const void *buf, unsigned long len) {
  register long a0 __asm__("a0") = fd;
  register long a1 __asm__("a1") = (long)buf;
  register long a2 __asm__("a2") = (long)len;
  register long a7 __asm__("a7") = 64;
  __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) : "memory");
  return a0;
}
static inline __attribute__((noreturn)) void sys_exit(int code) {
  register long a0 __asm__("a0") = code;
  register long a7 __asm__("a7") = 94;
  __asm__ volatile("ecall" : : "r"(a0), "r"(a7));
  __builtin_unreachable();
}`,
  },
  {
    arch: "arm32",
    compile: (cPath, elfPath) =>
      execFileSync("clang", ["--target=armv7a-linux-gnueabihf", "-marm", "-O2", "-nostdlib", "-static", "-fuse-ld=lld", "-Wl,-e,_start", cPath, "-o", elfPath]),
    asmSys: `
static inline long sys_write(int fd, const void *buf, unsigned long len) {
  register long r0 __asm__("r0") = fd;
  register long r1 __asm__("r1") = (long)buf;
  register long r2 __asm__("r2") = (long)len;
  register long r7 __asm__("r7") = 4;
  __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
  return r0;
}
static inline __attribute__((noreturn)) void sys_exit(int code) {
  register long r0 __asm__("r0") = code;
  register long r7 __asm__("r7") = 248;
  __asm__ volatile("svc #0" : : "r"(r0), "r"(r7));
  __builtin_unreachable();
}`,
  },
  {
    arch: "arm32",
    label: "arm32-thumb2",
    compile: (cPath, elfPath) =>
      execFileSync("clang", ["--target=armv7a-linux-gnueabihf", "-march=armv7ve", "-mfpu=none", "-mthumb", "-O2", "-nostdlib", "-static", "-fuse-ld=lld", "-Wl,-e,_start", cPath, "-o", elfPath]),
    asmSys: `
static inline long sys_write(int fd, const void *buf, unsigned long len) {
  register long r0 __asm__("r0") = fd;
  register long r1 __asm__("r1") = (long)buf;
  register long r2 __asm__("r2") = (long)len;
  register long r7 __asm__("r7") = 4;
  __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
  return r0;
}
static inline __attribute__((noreturn)) void sys_exit(int code) {
  register long r0 __asm__("r0") = code;
  register long r7 __asm__("r7") = 248;
  __asm__ volatile("svc #0" : : "r"(r0), "r"(r7));
  __builtin_unreachable();
}`,
  },
];

for (const spec of ARCH_SPECS) {
  const label = spec.label || spec.arch;
  test(`MultiArch ${label} -> Wasm JIT executes compute, fib(18), div/mod, and syscalls in V8`, async () => {
    const workDir = fs.mkdtempSync(path.join(os.tmpdir(), `wafex-${label}-`));
    const cPath = path.join(workDir, "prog.c");
    const elfPath = path.join(workDir, "prog.elf");
    fs.writeFileSync(
      cPath,
      `
${spec.asmSys}
static void write_u32(unsigned int v) {
  char buf[16];
  int i = 15;
  buf[i--] = '\\n';
  if (v == 0) buf[i--] = '0';
  else while (v > 0) { buf[i--] = '0' + (v % 10); v /= 10; }
  sys_write(1, &buf[i + 1], (unsigned long)(15 - i));
}
__attribute__((noinline)) static unsigned int fib(unsigned int n) {
  if (n <= 1) return n;
  return fib(n - 1) + fib(n - 2);
}
__attribute__((noinline)) static unsigned int loop_sum(unsigned int n) {
  unsigned int acc = 0;
  for (unsigned int i = 1; i <= n; ++i) acc += (i * 7U) ^ (i >> 1);
  return acc;
}
void _start(void) {
  unsigned int f = fib(18);
  unsigned int s = loop_sum(10000);
  unsigned int dm = (s / 377U) + (s % 377U);
  sys_write(1, "${label.toUpperCase()}_OK\\n", ${label.length + 4});
  write_u32(f);
  write_u32(s);
  write_u32(dm);
  sys_exit(0);
}
`
    );
    spec.compile(cPath, elfPath);
    const res = await runGuestElfInV8(elfPath, spec.arch, workDir);
    assert.equal(res.exitCode, 0);
    assert.equal(res.stdout, `${label.toUpperCase()}_OK\n2584\n352251840\n934360\n`);
    console.log(`[${label} V8] elapsed=${res.elapsedMs.toFixed(2)}ms, blocks=${res.meta.blockCount}, insns=${res.meta.totalInsns}`);
    fs.rmSync(workDir, { recursive: true, force: true });
  });
}
