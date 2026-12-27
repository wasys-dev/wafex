// SPDX-License-Identifier: MIT
#include "Interpreter/ColdIR2BExecute.h"
#include "Runtime/SnapshotFrame.h"

#include <stddef.h>
#include <stdint.h>

enum {
  // FEX TestGuestIR Run.gpr slots: RAX=0, RCX=1, RBX=3, RSP=4, RSI=6, RDI=7.
  GPR_RAX = 0,
  GPR_RCX = 1,
  GPR_RBX = 3,
  GPR_RSP = WAFEX_CIR3_RSP_SLOT,
  GPR_RSI = 6,
  GPR_RDI = 7,
  STACK_BYTES = 4096,
  MAX_BLOB_BYTES = WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_MAX_RECORDS * WAFEX_CIR3_RECORD_BYTES,
  FLAG_CF = 1u << 0,
  FLAG_PF = 1u << 2,
  FLAG_AF = 1u << 4,
  FLAG_ZF = 1u << 6,
  FLAG_SF = 1u << 7,
  FLAG_OF = 1u << 11,
  TEST_FLAG_MASK = FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF | FLAG_SF | FLAG_OF,
};

#define INITIAL_RAX UINT64_C(0x123456789abcdef0)
#define STACK_BASE UINT64_C(0x700000)

typedef struct TestMemory {
  uint64_t base;
  uint8_t bytes[STACK_BYTES];
  uint32_t reads;
  uint32_t probes;
  uint32_t writes;
} TestMemory;

static uint8_t GuestFrame[SnapshotFrameSize];
static uint8_t GuestFrameBefore[SnapshotFrameSize];
static uint8_t Blob[MAX_BLOB_BYTES];
static WafexColdIR2BResult Result;
static TestMemory Stack;
static uint32_t FrameUnchanged;

static void write_u64(uint8_t *dst, uint64_t value) {
  for (uint32_t i = 0; i < 8u; ++i) dst[i] = (uint8_t)(value >> (i * 8u));
}

static uint64_t read_u64(const uint8_t *src) {
  uint64_t value = 0;
  for (uint32_t i = 0; i < 8u; ++i) value |= (uint64_t)src[i] << (i * 8u);
  return value;
}

static void write_u32(uint8_t *dst, uint32_t value) {
  for (uint32_t i = 0; i < 4u; ++i) dst[i] = (uint8_t)(value >> (i * 8u));
}

static uint32_t read_u32(const uint8_t *src) {
  uint32_t value = 0;
  for (uint32_t i = 0; i < 4u; ++i) value |= (uint32_t)src[i] << (i * 8u);
  return value;
}

static void seed_rflags(uint8_t *frame, uint64_t rflags) {
  const uint8_t sf = (uint8_t)((rflags >> 7) & 1u);
  const uint8_t zf = (uint8_t)((rflags >> 6) & 1u);
  const uint8_t cf = (uint8_t)(rflags & 1u);
  const uint8_t of = (uint8_t)((rflags >> 11) & 1u);

  // Match SnapshotDispatch: the FEX NZCV byte is N,Z,!C,V.
  frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] =
    (uint8_t)((sf << 7) | (zf << 6) | ((cf ^ 1u) << 5) | (of << 4));
  // FEX stores parity inverted; AF is reconstructed as (pf_raw ^ af_raw)&0x10.
  write_u32(frame + SnapshotParity, (rflags & FLAG_PF) ? 0u : 1u);
  write_u32(frame + SnapshotAux, (uint32_t)(rflags & FLAG_AF));
}

static int stack_range(const TestMemory *memory, uint64_t address, uint8_t width) {
  if (width != 1u && width != 2u && width != 4u && width != 8u) return 0;
  if (address < memory->base) return 0;
  const uint64_t offset = address - memory->base;
  return offset <= STACK_BYTES && width <= STACK_BYTES - offset;
}

static int memory_read(void *ctx, uint64_t address, uint8_t width, uint64_t *out_value) {
  TestMemory *memory = (TestMemory *)ctx;
  ++memory->reads;
  if (!out_value || !stack_range(memory, address, width)) return -1;
  const uint64_t offset = address - memory->base;
  uint64_t value = 0;
  for (uint8_t i = 0; i < width; ++i) value |= (uint64_t)memory->bytes[offset + i] << (i * 8u);
  *out_value = value;
  return 0;
}

static int memory_probe_write(void *ctx, uint64_t address, uint8_t width) {
  TestMemory *memory = (TestMemory *)ctx;
  ++memory->probes;
  return stack_range(memory, address, width) ? 0 : -1;
}

static int memory_write(void *ctx, uint64_t address, uint8_t width, uint64_t value) {
  TestMemory *memory = (TestMemory *)ctx;
  ++memory->writes;
  if (!stack_range(memory, address, width)) return -1;
  const uint64_t offset = address - memory->base;
  for (uint8_t i = 0; i < width; ++i) memory->bytes[offset + i] = (uint8_t)(value >> (i * 8u));
  return 0;
}

static int frames_equal(const uint8_t *left, const uint8_t *right) {
  for (size_t i = 0; i < (size_t)SnapshotFrameSize; ++i) {
    if (left[i] != right[i]) return 0;
  }
  return 1;
}

__attribute__((export_name("cir_blob_ptr")))
uint32_t cir_blob_ptr(void) {
  return (uint32_t)(uintptr_t)Blob;
}

__attribute__((export_name("cir_blob_capacity")))
uint32_t cir_blob_capacity(void) {
  return (uint32_t)sizeof(Blob);
}

static uint32_t cir_run_impl(uint32_t blob_length, uint64_t pc, uint32_t budget,
                             uint64_t rbx, uint64_t rcx, uint64_t rdi, uint64_t rsi,
                             uint64_t return_pc, const uint64_t *initial_rflags) {
  if (blob_length > (uint32_t)sizeof(Blob)) return WAFEX_CIR3_ERR_BAD_LENGTH;

  for (size_t i = 0; i < (size_t)SnapshotFrameSize; ++i) GuestFrame[i] = 0;
  for (size_t i = 0; i < (size_t)STACK_BYTES; ++i) Stack.bytes[i] = 0;
  Stack.base = STACK_BASE;
  Stack.reads = 0;
  Stack.probes = 0;
  Stack.writes = 0;
  const uint64_t rsp = STACK_BASE + (uint64_t)STACK_BYTES - 8u;
  write_u64(Stack.bytes + (size_t)(rsp - Stack.base), return_pc);

  write_u64(GuestFrame + SnapshotRip, pc);
  write_u64(GuestFrame + SnapshotGpr + GPR_RAX * 8u, INITIAL_RAX);
  write_u64(GuestFrame + SnapshotGpr + GPR_RCX * 8u, rcx);
  write_u64(GuestFrame + SnapshotGpr + GPR_RBX * 8u, rbx);
  write_u64(GuestFrame + SnapshotGpr + GPR_RSP * 8u, rsp);
  write_u64(GuestFrame + SnapshotGpr + GPR_RSI * 8u, rsi);
  write_u64(GuestFrame + SnapshotGpr + GPR_RDI * 8u, rdi);
  // NULL preserves the original cir_run() byte-for-byte zero-initialized flags.
  if (initial_rflags) seed_rflags(GuestFrame, *initial_rflags);
  for (size_t i = 0; i < (size_t)SnapshotFrameSize; ++i) GuestFrameBefore[i] = GuestFrame[i];

  const WafexColdIRMemOps mem_ops = {&Stack, memory_read, memory_probe_write, memory_write};
  (void)WafexColdIR2BExecute(GuestFrame, sizeof(GuestFrame), Blob, blob_length,
                             budget, &mem_ops, &Result);
  FrameUnchanged = (uint32_t)frames_equal(GuestFrame, GuestFrameBefore);
  return Result.status;
}

__attribute__((export_name("cir_run")))
uint32_t cir_run(uint32_t blob_length, uint64_t pc, uint32_t budget,
                 uint64_t rbx, uint64_t rcx, uint64_t rdi, uint64_t rsi,
                 uint64_t return_pc) {
  return cir_run_impl(blob_length, pc, budget, rbx, rcx, rdi, rsi, return_pc, NULL);
}

__attribute__((export_name("cir_run_flags")))
uint32_t cir_run_flags(uint32_t blob_length, uint64_t pc, uint32_t budget,
                       uint64_t rbx, uint64_t rcx, uint64_t rdi, uint64_t rsi,
                       uint64_t return_pc, uint64_t initial_rflags) {
  return cir_run_impl(blob_length, pc, budget, rbx, rcx, rdi, rsi, return_pc, &initial_rflags);
}

__attribute__((export_name("cir_status")))
uint32_t cir_status(void) { return Result.status; }
__attribute__((export_name("cir_completed_insns")))
uint32_t cir_completed_insns(void) { return Result.completed_insns; }
__attribute__((export_name("cir_next_rip")))
uint64_t cir_next_rip(void) { return Result.next_rip; }
__attribute__((export_name("cir_taken")))
uint32_t cir_taken(void) { return Result.taken; }
__attribute__((export_name("cir_committed_store")))
uint32_t cir_committed_store(void) { return Result.committed_store; }
__attribute__((export_name("cir_frame_unchanged")))
uint32_t cir_frame_unchanged(void) { return FrameUnchanged; }
__attribute__((export_name("cir_rax")))
uint64_t cir_rax(void) { return read_u64(GuestFrame + SnapshotGpr + GPR_RAX * 8u); }
__attribute__((export_name("cir_rsp")))
uint64_t cir_rsp(void) { return read_u64(GuestFrame + SnapshotGpr + GPR_RSP * 8u); }
__attribute__((export_name("cir_rip")))
uint64_t cir_rip(void) { return read_u64(GuestFrame + SnapshotRip); }
__attribute__((export_name("cir_rflags_arch")))
uint32_t cir_rflags_arch(void) {
  const uint8_t nzcv = GuestFrame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET];
  const uint32_t pf_raw = read_u32(GuestFrame + SnapshotParity);
  const uint32_t af_raw = read_u32(GuestFrame + SnapshotAux);
  uint32_t flags = 0;
  flags |= (uint32_t)((nzcv >> 7) & 1u) << 7;
  flags |= (uint32_t)((nzcv >> 6) & 1u) << 6;
  flags |= (uint32_t)(((nzcv >> 5) & 1u) ^ 1u);
  flags |= (uint32_t)(__builtin_parity((pf_raw & 0xffu) ^ 1u) & 1) << 2;
  flags |= (uint32_t)((pf_raw ^ af_raw) & 0x10u);
  flags |= (uint32_t)((nzcv >> 4) & 1u) << 11;
  return flags & TEST_FLAG_MASK;
}
__attribute__((export_name("cir_raw_nzcv")))
uint32_t cir_raw_nzcv(void) { return GuestFrame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET]; }
__attribute__((export_name("cir_raw_pf")))
uint32_t cir_raw_pf(void) { return read_u32(GuestFrame + SnapshotParity); }
__attribute__((export_name("cir_raw_af")))
uint32_t cir_raw_af(void) { return read_u32(GuestFrame + SnapshotAux); }
__attribute__((export_name("cir_mem_reads")))
uint32_t cir_mem_reads(void) { return Stack.reads; }
__attribute__((export_name("cir_mem_probes")))
uint32_t cir_mem_probes(void) { return Stack.probes; }
__attribute__((export_name("cir_mem_writes")))
uint32_t cir_mem_writes(void) { return Stack.writes; }

// Minimal freestanding libc symbols used by the production C interpreter.
void *memcpy(void *dst, const void *src, size_t length) {
  uint8_t *out = (uint8_t *)dst;
  const uint8_t *in = (const uint8_t *)src;
  for (size_t i = 0; i < length; ++i) out[i] = in[i];
  return dst;
}

void *memset(void *dst, int value, size_t length) {
  uint8_t *out = (uint8_t *)dst;
  for (size_t i = 0; i < length; ++i) out[i] = (uint8_t)value;
  return dst;
}
