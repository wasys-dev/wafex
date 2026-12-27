# SPDX-License-Identifier: MIT
# Baseline x86-64 ELF regression fixture for Z2-w454 (IR passes soundness):
#   - BranchFoldingPass.cpp TryFoldAndZero: single-bit (0x4, 0x40, 0x80000000,
#     0x100000000), multi-bit (0x3, 0x5), and non-constant (x & y) tests.
#   - WasmGuestOptPass.cpp UnwrapVal OP_BFE(32,0): i64 three-way-cmp -1
#     truncated to 32-bit zero-extended (0x00000000ffffffff) compared as
#     signed 64-bit against 0 must NOT test negative!
# Baseline x86-64 only (no AVX/FMA/BMI2). Emits 64 deterministic bytes on stdout.
.text
.global _start
.type _start,@function
_start:
  # 1. (0x4 & 0x4) == 0 -> false (0); old buggy TSTZ(x, 4) tested bit 4 (0x10) -> true (1)!
  movl $0x4, %eax
  testl $0x4, %eax
  sete %bl
  movzbl %bl, %ebx
  movq %rbx, out_buf+0(%rip)

  # 2. (0x10 & 0x4) == 0 -> true (1); old buggy TSTZ(x, 4) tested bit 4 -> false (0)!
  movl $0x10, %eax
  testl $0x4, %eax
  sete %bl
  movzbl %bl, %ebx
  movq %rbx, out_buf+8(%rip)

  # 3. (0x40 & 0x40) != 0 -> true (1)
  movl $0x40, %eax
  testl $0x40, %eax
  setne %bl
  movzbl %bl, %ebx
  movq %rbx, out_buf+16(%rip)

  # 4. 32-bit sign bit (0x80000000 & 0x80000000) != 0 -> true (1)
  movl $0x80000000, %eax
  testl $0x80000000, %eax
  setne %bl
  movzbl %bl, %ebx
  movq %rbx, out_buf+24(%rip)

  # 5. 64-bit bit 32 (0x100000000 & 0x100000000) != 0 -> true (1)
  movabsq $0x100000000, %rax
  movabsq $0x100000000, %rcx
  testq %rcx, %rax
  setne %bl
  movzbl %bl, %ebx
  movq %rbx, out_buf+32(%rip)

  # 6. Multi-bit (0x2 & 0x3) == 0 -> false (0)
  movl $0x2, %eax
  testl $0x3, %eax
  sete %bl
  movzbl %bl, %ebx
  movq %rbx, out_buf+40(%rip)

  # 7. Non-constant (0x12 & 0x20) == 0 -> true (1)
  movl $0x12, %eax
  movl $0x20, %ecx
  testl %ecx, %eax
  sete %bl
  movzbl %bl, %ebx
  movq %rbx, out_buf+48(%rip)

  # 8. i64 three-way-cmp (-1), zero-extended from 32-bit (0x00000000ffffffff),
  #    compared signed 64-bit < 0 -> MUST be false (0), not true (1)!
  movq $1, %rdi
  movq $2, %rsi
  xorq %rax, %rax
  cmpq %rsi, %rdi
  setg %al
  setl %cl
  movzbl %cl, %ecx
  subq %rcx, %rax          # %rax = -1 (0xffffffffffffffff)
  movl %eax, %eax          # OP_BFE(32, 0) -> 0x00000000ffffffff (+4294967295)
  cmpq $0, %rax
  setl %bl
  movzbl %bl, %ebx
  movq %rbx, out_buf+56(%rip)

  # write(1, out_buf, 64)
  movq $1, %rax
  movq $1, %rdi
  leaq out_buf(%rip), %rsi
  movq $64, %rdx
  syscall

  # exit(0)
  movq $60, %rax
  xorq %rdi, %rdi
  syscall

.bss
.align 16
out_buf:
  .space 64
