// SPDX-License-Identifier: MIT
// Included at the end of test/cir-wasm/execute.c. The JavaScript harness
// writes a real-FEX CIR3 export for `div rcx; ret` or `div ecx; ret` to Blob.

enum { DIVWIDE_GPR_RDX = 2u };

static uint32_t divwide_run_case(uint32_t blob_length, uint64_t pc,
                                 uint64_t return_pc, uint32_t bits,
                                 uint64_t rax, uint64_t rdx, uint64_t rcx,
                                 uint32_t expect_fault, uint64_t quotient,
                                 uint64_t remainder, uint32_t error_base) {
  for (size_t i = 0; i < (size_t)SnapshotFrameSize; ++i) GuestFrame[i] = 0;
  for (size_t i = 0; i < (size_t)STACK_BYTES; ++i) Stack.bytes[i] = 0;
  Stack.base = STACK_BASE;
  Stack.reads = 0;
  Stack.probes = 0;
  Stack.writes = 0;

  const uint64_t rsp = STACK_BASE + (uint64_t)STACK_BYTES - 8u;
  write_u64(Stack.bytes + (size_t)(rsp - Stack.base), return_pc);
  write_u64(GuestFrame + SnapshotRip, pc);
  write_u64(GuestFrame + SnapshotGpr + GPR_RAX * 8u, rax);
  write_u64(GuestFrame + SnapshotGpr + GPR_RCX * 8u, rcx);
  write_u64(GuestFrame + SnapshotGpr + DIVWIDE_GPR_RDX * 8u, rdx);
  write_u64(GuestFrame + SnapshotGpr + GPR_RSP * 8u, rsp);
  for (size_t i = 0; i < (size_t)SnapshotFrameSize; ++i) GuestFrameBefore[i] = GuestFrame[i];

  const WafexColdIRMemOps mem_ops = {&Stack, memory_read, memory_probe_write, memory_write};
  Result = (WafexColdIR2BResult){0};
  (void)WafexColdIR2BExecute(GuestFrame, sizeof(GuestFrame), Blob, blob_length,
                             16u, &mem_ops, &Result);
  FrameUnchanged = (uint32_t)frames_equal(GuestFrame, GuestFrameBefore);

  if (expect_fault) {
    if (Result.status != WAFEX_CIR3_ERR_DIV_FAULT) return error_base + 1u;
    if (Result.completed_insns != 0u || Result.next_rip != 0u ||
        Result.taken != 0u || Result.committed_store != 0u) return error_base + 2u;
    if (!FrameUnchanged) return error_base + 3u;
    if (Stack.reads != 0u || Stack.probes != 0u || Stack.writes != 0u) return error_base + 4u;
    return 0u;
  }

  if (Result.status != WAFEX_CIR3_OK) return error_base + 1u;
  const uint64_t next = pc + (bits == 64u ? 3u : 2u);
  if (Result.completed_insns != 1u || Result.next_rip != next ||
      Result.taken != 0u || Result.committed_store != 0u) return error_base + 2u;
  const uint64_t expected_rax = bits == 32u ? (uint64_t)(uint32_t)quotient : quotient;
  const uint64_t expected_rdx = bits == 32u ? (uint64_t)(uint32_t)remainder : remainder;
  if (read_u64(GuestFrame + SnapshotGpr + GPR_RAX * 8u) != expected_rax ||
      read_u64(GuestFrame + SnapshotGpr + DIVWIDE_GPR_RDX * 8u) != expected_rdx ||
      read_u64(GuestFrame + SnapshotGpr + GPR_RCX * 8u) != rcx) return error_base + 3u;
  if (read_u64(GuestFrame + SnapshotRip) != next ||
      read_u64(GuestFrame + SnapshotGpr + GPR_RSP * 8u) != rsp ||
      Stack.reads != 0u || Stack.probes != 0u || Stack.writes != 0u) return error_base + 4u;
  return 0u;
}

// Failure codes are grouped by case (10s=normal wide dividend, 20s=divisor
// zero, 30s=quotient overflow); each offset identifies the failed check.
__attribute__((export_name("cir_verify_divwide")))
uint32_t cir_verify_divwide(uint64_t pc, uint32_t blob_length, uint32_t bits) {
  if (blob_length == 0u || blob_length > (uint32_t)sizeof(Blob)) return 1u;
  if (bits != 32u && bits != 64u) return 2u;
  if (pc > UINT64_MAX - (uint64_t)blob_length - UINT64_C(0x100)) return 3u;
  const uint64_t return_pc = pc + (uint64_t)blob_length + UINT64_C(0x100);
  LeanPrepared = 0u;

  uint32_t error;
  if (bits == 32u) {
    error = divwide_run_case(blob_length, pc, return_pc, 32u,
                             UINT64_C(0xfacebabe00000005), UINT64_C(0x8765432100000002),
                             UINT64_C(0xabcdef0100000003), 0u,
                             UINT64_C(0xaaaaaaac), UINT64_C(1), 10u);
    if (error != 0u) return error;
    error = divwide_run_case(blob_length, pc, return_pc, 32u,
                             UINT64_C(0xfacebabe00000005), UINT64_C(0x8765432100000002),
                             UINT64_C(0xabcdef0100000000), 1u, 0u, 0u, 20u);
    if (error != 0u) return error;
    error = divwide_run_case(blob_length, pc, return_pc, 32u,
                             UINT64_C(0xfacebabe00001234), UINT64_C(0x8765432100000001),
                             UINT64_C(0xabcdef0100000001), 1u, 0u, 0u, 30u);
  } else {
    error = divwide_run_case(blob_length, pc, return_pc, 64u,
                             UINT64_C(5), UINT64_C(2), UINT64_C(3),
                             0u, UINT64_C(0xaaaaaaaaaaaaaaac), UINT64_C(1), 10u);
    if (error != 0u) return error;
    error = divwide_run_case(blob_length, pc, return_pc, 64u,
                             UINT64_C(5), UINT64_C(2), UINT64_C(0),
                             1u, 0u, 0u, 20u);
    if (error != 0u) return error;
    error = divwide_run_case(blob_length, pc, return_pc, 64u,
                             UINT64_C(0x1234), UINT64_C(1), UINT64_C(1),
                             1u, 0u, 0u, 30u);
  }
  if (error != 0u) return error;
  return 0u;
}
