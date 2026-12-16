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

// MultiArchGuestState offsets (must match Source/MultiArch/GuestArch.h)
const OFF_GPR = 0;
const OFF_PC = 256;
const OFF_FLAGS = 264;
const OFF_TPIDR = 272;
const OFF_SYSCALL_NR = 296;
const OFF_SYSCALL_ARGS = 304;
const OFF_SYSCALL_RET = 352;
const OFF_EXIT_REASON = 360;
const OFF_TRAP_PC = 392;
const OFF_TRAP_INSN = 400;

async function runArm64ElfInV8(elfPath, workDir) {
  const wasmPath = path.join(workDir, "prog.wasm");
  const memPath = path.join(workDir, "prog.mem");
  const metaPath = path.join(workDir, "prog.meta.json");

  execFileSync(MULTIARCH_BIN, ["--compile-elf", elfPath, wasmPath, memPath, metaPath], {
    stdio: "pipe",
  });

  const meta = JSON.parse(fs.readFileSync(metaPath, "utf8"));
  const wasmBytes = fs.readFileSync(wasmPath);
  const memBytes = fs.readFileSync(memPath);

  const guestPages = Math.ceil(memBytes.length / 65536);
  // Extra 16 pages (1 MiB) above guestMem for MultiArchGuestState + dynamic mmap/brk
  const totalPages = BigInt(guestPages + 16);
  const memory = new WebAssembly.Memory({
    initial: totalPages,
    maximum: 16384n,
    shared: true,
    address: "i64",
  });
  const u8 = new Uint8Array(memory.buffer);
  u8.set(memBytes, 0);

  const statePtr = memBytes.length;
  const dv = new DataView(memory.buffer);
  const baseVAddr = BigInt(meta.guestMemBaseVAddr);
  let currentBrk = BigInt(meta.brkBase);
  let mmapCursor = currentBrk + 0x200000n;
  const entryPC = BigInt(meta.entryPC);
  const stackPtr = BigInt(meta.stackPointer);

  // Initialize MultiArchGuestState
  dv.setBigUint64(statePtr + OFF_PC, entryPC, true);
  dv.setBigUint64(statePtr + OFF_GPR + 31 * 8, stackPtr, true);

  const table = new WebAssembly.Table({ initial: 8192, element: "anyfunc" });
  const pcToSlot = new Map();
  let nextSlot = 0;

  let stdout = "";
  let stderr = "";
  let exited = false;
  let exitCode = -1;
  let syscallCount = 0;

  const toOffset = (vaddr) => Number(vaddr - baseVAddr);

  const registerExports = (exports) => {
    for (const [name, val] of Object.entries(exports)) {
      if (name.startsWith("b_") && typeof val === "function") {
        const pc = BigInt("0x" + name.slice(2));
        if (!pcToSlot.has(pc)) {
          const slot = nextSlot++;
          table.set(slot, val);
          pcToSlot.set(pc, slot);
        }
      }
    }
  };

  let instanceRef = null;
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
        const a3 = dv.getBigUint64(ptr + OFF_SYSCALL_ARGS + 24, true);
        syscallCount++;

        let ret = -38n; // -ENOSYS
        if (nr === 64) {
          // write(fd, buf, count)
          const fd = Number(a0);
          const off = toOffset(a1);
          const len = Number(a2);
          const text = Buffer.from(u8.subarray(off, off + len)).toString("utf8");
          if (fd === 1) stdout += text;
          else if (fd === 2) stderr += text;
          ret = BigInt(len);
        } else if (nr === 66) {
          // writev(fd, iov, iovcnt)
          const fd = Number(a0);
          const iovOff = toOffset(a1);
          const iovcnt = Number(a2);
          let total = 0;
          for (let i = 0; i < iovcnt; i++) {
            const base = dv.getBigUint64(iovOff + i * 16, true);
            const len = Number(dv.getBigUint64(iovOff + i * 16 + 8, true));
            if (len > 0) {
              const off = toOffset(base);
              const text = Buffer.from(u8.subarray(off, off + len)).toString("utf8");
              if (fd === 1) stdout += text;
              else if (fd === 2) stderr += text;
              total += len;
            }
          }
          ret = BigInt(total);
        } else if (nr === 93 || nr === 94) {
          // exit / exit_group
          exited = true;
          exitCode = Number(BigInt.asIntN(32, a0));
          return 1;
        } else if (nr === 214) {
          // brk
          if (a0 === 0n || a0 < currentBrk) {
            ret = currentBrk;
          } else {
            currentBrk = a0;
            ret = currentBrk;
          }
        } else if (nr === 222) {
          // mmap
          const len = (a1 + 4095n) & ~4095n;
          const addr = mmapCursor;
          mmapCursor += len;
          ret = addr;
        } else if (nr === 215 || nr === 226) {
          // munmap / mprotect
          ret = 0n;
        } else if (nr === 96 || nr === 99 || nr === 134 || nr === 135) {
          // set_tid_address / set_robust_list / rt_sigaction / rt_sigprocmask
          ret = nr === 96 ? 1000n : 0n;
        } else if (nr === 172 || nr === 178) {
          // getpid / gettid
          ret = 1000n;
        } else if (nr === 174 || nr === 175 || nr === 176 || nr === 177) {
          // getuid / geteuid / getgid / getegid
          ret = 1000n;
        } else if (nr === 160) {
          // uname
          const off = toOffset(a0);
          u8.fill(0, off, off + 390);
          const writeStr = (fieldIdx, s) => {
            const b = Buffer.from(s);
            u8.set(b, off + fieldIdx * 65);
          };
          writeStr(0, "Linux");
          writeStr(1, "wafex-arm64");
          writeStr(2, "6.12.0-wasm");
          writeStr(4, "aarch64");
          ret = 0n;
        } else if (nr === 113) {
          // clock_gettime
          const off = toOffset(a1);
          const ns = BigInt(Math.floor(performance.now() * 1e6));
          dv.setBigInt64(off, ns / 1000000000n, true);
          dv.setBigInt64(off + 8, ns % 1000000000n, true);
          ret = 0n;
        } else if (nr === 278) {
          // getrandom
          const off = toOffset(a0);
          const len = Number(a1);
          for (let i = 0; i < len; i++) u8[off + i] = (i * 37 + 13) & 0xff;
          ret = BigInt(len);
        } else if (nr === 261) {
          // prlimit64
          ret = 0n;
        } else if (nr === 29) {
          // ioctl
          ret = -25n; // -ENOTTY
        }

        dv.setBigInt64(ptr + OFF_SYSCALL_RET, ret, true);
        return 0;
      },
      resolve_block: (_sPtr, pcBig) => {
        const pc = BigInt.asUintN(64, pcBig);
        const existing = pcToSlot.get(pc);
        if (existing !== undefined) return existing;

        const blockWasmPath = path.join(workDir, `dyn_${pc.toString(16)}.wasm`);
        execFileSync(
          MULTIARCH_BIN,
          ["--compile-block", "arm64", memPath, meta.guestMemBaseVAddr, "0x" + pc.toString(16), blockWasmPath],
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
  instanceRef = inst;
  registerExports(inst.exports);

  const t0 = performance.now();
  const reason = Number(inst.exports.run(BigInt(statePtr)));
  const elapsedMs = performance.now() - t0;

  if (!exited) {
    const trapPC = dv.getBigUint64(statePtr + OFF_TRAP_PC, true);
    const trapInsn = dv.getUint32(statePtr + OFF_TRAP_INSN, true);
    throw new Error(
      `ARM64 guest did not exit cleanly: reason=${reason}, pc=0x${dv.getBigUint64(statePtr + OFF_PC, true).toString(16)}, trapPC=0x${trapPC.toString(16)}, trapInsn=0x${trapInsn.toString(16)}`
    );
  }

  return { exitCode, stdout, stderr, elapsedMs, syscallCount, meta };
}

test("ARM64 -> Wasm JIT executes freestanding ELF compute, loops, FP, NEON, and syscalls in V8", async () => {
  const workDir = fs.mkdtempSync(path.join(os.tmpdir(), "wafex-arm64-free-"));
  const cPath = path.join(workDir, "test.c");
  const elfPath = path.join(workDir, "test.elf");

  fs.writeFileSync(
    cPath,
    `
typedef unsigned long uint64_t;
typedef long int64_t;

static inline int64_t sys_write(int fd, const void *buf, uint64_t len) {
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
}

static void write_u64(uint64_t v) {
  char buf[32];
  int i = 31;
  buf[i--] = '\\n';
  if (v == 0) {
    buf[i--] = '0';
  } else {
    while (v > 0) {
      buf[i--] = '0' + (v % 10);
      v /= 10;
    }
  }
  sys_write(1, &buf[i + 1], (uint64_t)(31 - i));
}

__attribute__((noinline))
static uint64_t fib(uint64_t n) {
  if (n <= 1) return n;
  return fib(n - 1) + fib(n - 2);
}

__attribute__((noinline))
static uint64_t sum_loop(uint64_t n) {
  uint64_t acc = 0;
  for (uint64_t i = 1; i <= n; ++i) {
    acc += (i * 3ULL) ^ (i >> 2);
  }
  return acc;
}

void _start(void) {
  uint64_t f = fib(20);
  uint64_t s = sum_loop(100000);
  double d = 3.5 * 4.0 + 1.25;
  uint64_t di = (uint64_t)(d * 100.0);
  sys_write(1, "ARM64_OK\\n", 9);
  write_u64(f);
  write_u64(s);
  write_u64(di);
  sys_exit(0);
}
`
  );

  execFileSync("aarch64-linux-gnu-gcc", ["-O2", "-nostdlib", "-static", "-fno-stack-protector", cPath, "-o", elfPath]);
  const res = await runArm64ElfInV8(elfPath, workDir);
  assert.equal(res.exitCode, 0);
  assert.equal(res.stdout, "ARM64_OK\n6765\n15041859736\n1525\n");
  console.log(
    `[ARM64 freestanding V8] elapsed=${res.elapsedMs.toFixed(2)}ms, blocks=${res.meta.blockCount}, insns=${res.meta.totalInsns}`
  );
  fs.rmSync(workDir, { recursive: true, force: true });
});

test("ARM64 -> Wasm JIT executes full glibc static ELF (printf, memcpy, uname, getpid) in V8", async () => {
  const workDir = fs.mkdtempSync(path.join(os.tmpdir(), "wafex-arm64-glibc-"));
  const cPath = path.join(workDir, "glibc_test.c");
  const elfPath = path.join(workDir, "glibc_test.elf");

  fs.writeFileSync(
    cPath,
    `
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

int main(void) {
  char buf[128];
  memset(buf, 'A', 16);
  memcpy(buf + 16, "WAFEX_GLIBC_ARM64", 18);
  struct utsname u;
  uname(&u);
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  printf("GLIBC_OK:%s:%zu:pid=%d:arch=%s\\n", buf + 16, strlen(buf + 16), getpid(), u.machine);
  return 0;
}
`
  );

  execFileSync("aarch64-linux-gnu-gcc", ["-O2", "-static", cPath, "-o", elfPath]);
  const res = await runArm64ElfInV8(elfPath, workDir);
  assert.equal(res.exitCode, 0);
  assert.match(res.stdout, /^GLIBC_OK:WAFEX_GLIBC_ARM64:17:pid=1000:arch=aarch64\n$/);
  console.log(
    `[ARM64 glibc static V8] elapsed=${res.elapsedMs.toFixed(2)}ms, blocks=${res.meta.blockCount}, insns=${res.meta.totalInsns}, syscalls=${res.syscallCount}`
  );
  fs.rmSync(workDir, { recursive: true, force: true });
});
