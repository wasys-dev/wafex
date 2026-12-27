# SPDX-License-Identifier: MIT
# Real x86-64 ELF trigger fixture for wafex#5 (IR passes soundness):
#   - WasmGuestOptPass.cpp: OP_LSHR (32/33/48/63, masked variable 64 -> 0,
#     and 32-bit masked 32 -> 0) and zero-extension propagation.
#   - BranchFoldingPass.cpp: NormalizeWasmFlagSelects OP_ASHR width guard
#     (i64 sarq $31 feeding i32 xorl/subl vs true cdq/cqo abs), plus
#     IsFlagNeutralGap / IsNZCVReaderOp keeping flags live across memory
#     stores/loads, x87 ops, cmov, and conditional branches.
# Baseline x86-64 + x87 only (no AVX/FMA/BMI2). Emits 160 deterministic bytes
# on stdout via write(1, out_buf, 160) so native and WasmIRProbe+V8 compare
# byte-for-byte via cmp in scripts/check-elf-reference.sh.
.text
.global _start
.type _start,@function
_start:
  # --- 1. WasmGuestOptPass: OP_LSHR immediate & masked variable counts ---
  movq val_pattern(%rip), %rax
  shrq $32, %rax
  movq %rax, out_buf+0(%rip)

  movq val_pattern(%rip), %rax
  shrq $33, %rax
  movq %rax, out_buf+8(%rip)

  movq val_pattern(%rip), %rax
  shrq $48, %rax
  movq %rax, out_buf+16(%rip)

  movq val_pattern(%rip), %rax
  shrq $63, %rax
  movq %rax, out_buf+24(%rip)

  # Critical IsKnownZeroExt32 guard: masked i64 shift count 64 -> 0 preserves upper 32 bits.
  movq val_pattern(%rip), %rax
  movl shift_64(%rip), %ecx
  shrq %cl, %rax
  movq %rax, out_buf+32(%rip)

  # 32-bit masked shift count 32 -> 0 zero-extends low 32 bits into %rax.
  movq val_pattern(%rip), %rax
  movl shift_32(%rip), %ecx
  shrl %cl, %eax
  movq %rax, out_buf+40(%rip)

  # 64-bit shr $32 followed by 32-bit copy and 64-bit add.
  movq val_pattern(%rip), %rax
  shrq $32, %rax
  movl %eax, %edx
  addq val_one_hi(%rip), %rdx
  movq %rdx, out_buf+48(%rip)

  # --- 2. BranchFoldingPass: i64 OP_ASHR(x, 31) feeding i32 (x^m)-m vs true abs ---
  # Positive counterexample: x = 0x0000000200000005 -> m=4, (5^4)-4 = 0xfffffffd (!= 5).
  movq abs_ce_pos(%rip), %rax
  movq %rax, %rcx
  sarq $31, %rcx
  xorl %ecx, %eax
  subl %ecx, %eax
  movq %rax, out_buf+56(%rip)

  # Negative counterexample: x = 0xfffffffdfffffff5 -> m=0xfffffffb, (-11^-5)-(-5) = 0x13 (!= 11).
  movq abs_ce_neg(%rip), %rax
  movq %rax, %rcx
  sarq $31, %rcx
  xorl %ecx, %eax
  subl %ecx, %eax
  movq %rax, out_buf+64(%rip)

  # True 32-bit abs (cdq; xorl; subl) on 5, -5, INT32_MIN.
  movl abs_i32_pos(%rip), %eax
  cdq
  xorl %edx, %eax
  subl %edx, %eax
  movq %rax, out_buf+72(%rip)

  movl abs_i32_neg(%rip), %eax
  cdq
  xorl %edx, %eax
  subl %edx, %eax
  movq %rax, out_buf+80(%rip)

  movl abs_i32_min(%rip), %eax
  cdq
  xorl %edx, %eax
  subl %edx, %eax
  movq %rax, out_buf+88(%rip)

  # True 64-bit abs (cqo; xorq; subq) on -5, 0x0000000200000005, INT64_MIN.
  movq abs_i64_neg(%rip), %rax
  cqo
  xorq %rdx, %rax
  subq %rdx, %rax
  movq %rax, out_buf+96(%rip)

  movq abs_ce_pos(%rip), %rax
  cqo
  xorq %rdx, %rax
  subq %rdx, %rax
  movq %rax, out_buf+104(%rip)

  movq abs_i64_min(%rip), %rax
  cqo
  xorq %rdx, %rax
  subq %rdx, %rax
  movq %rax, out_buf+112(%rip)

  # --- 3. BranchFoldingPass: flags live across memory store/load & x87 barriers ---
  # cmpq -7, 3 -> SF=1, OF=0 -> cmovl selects 0x2222 across memory store.
  movq cmp_lhs(%rip), %rax
  cmpq cmp_rhs(%rip), %rax
  movq %rax, scratch_mem(%rip)
  movq $0x1111, %rcx
  movq $0x2222, %rdx
  cmovl %rdx, %rcx
  movq %rcx, out_buf+120(%rip)

  # addl 0x7fffffff, 1 -> res=0x80000000, OF|SF|AF|PF = 0x894 preserved across x87 store.
  movl add_a(%rip), %eax
  addl add_b(%rip), %eax
  fldl x87_one(%rip)
  fstpl scratch_x87(%rip)
  pushfq
  popq %rbx
  andl $0x8d5, %ebx
  movq %rbx, out_buf+128(%rip)

  # addl 0xffffffff, 1 -> res=0, ZF|CF|AF|PF = 0x55 preserved across x87 fsqrt + cmovz + jnc.
  movl add_neg(%rip), %eax
  addl add_b(%rip), %eax
  fldl x87_one(%rip)
  fsqrt
  fstpl scratch_x87(%rip)
  movl $0x3333, %ecx
  movl $0x4444, %edx
  cmovz %edx, %ecx
  jnc .Lskip_carry
  addl $0x100, %ecx
.Lskip_carry:
  movq %rcx, out_buf+136(%rip)

  # testq across store and load feeds cmovs.
  movq scratch_mem(%rip), %rax
  testq %rax, %rax
  movq %rax, scratch_mem2(%rip)
  movq scratch_x87(%rip), %r8
  movq $0x5555, %rcx
  movq $0x6666, %rdx
  cmovs %rdx, %rcx
  movq %rcx, out_buf+144(%rip)

  # subq equal values -> ZF=1 across load feeds cmovz.
  movq val_pattern(%rip), %rax
  subq val_pattern(%rip), %rax
  movq scratch_x87(%rip), %r9
  movq $0x7777, %rcx
  movq $0x8888, %rdx
  cmovz %rdx, %rcx
  movq %rcx, out_buf+152(%rip)

  # Emit all 160 deterministic bytes before inline self-checks.
  movl $1, %eax
  movl $1, %edi
  leaq out_buf(%rip), %rsi
  movl $160, %edx
  syscall
  cmpq $160, %rax
  jne .Lfail

  # Inline self-checks against exact expected 64-bit values.
  leaq out_buf(%rip), %rsi
  leaq expected_buf(%rip), %rdi
  movl $20, %ecx
.Lcheck_loop:
  movq (%rsi), %rax
  cmpq (%rdi), %rax
  jne .Lfail
  addq $8, %rsi
  addq $8, %rdi
  decl %ecx
  jnz .Lcheck_loop

  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
.size _start, .-_start

.section .rodata
.balign 8
expected_buf:
  .quad 0x00000000deadbeef
  .quad 0x000000006f56df77
  .quad 0x000000000000dead
  .quad 0x0000000000000001
  .quad 0xdeadbeefcafebabe
  .quad 0x00000000cafebabe
  .quad 0x00000001deadbeef
  .quad 0x00000000fffffffd
  .quad 0x0000000000000013
  .quad 0x0000000000000005
  .quad 0x0000000000000005
  .quad 0x0000000080000000
  .quad 0x0000000000000005
  .quad 0x0000000200000005
  .quad 0x8000000000000000
  .quad 0x0000000000002222
  .quad 0x0000000000000894
  .quad 0x0000000000004544
  .quad 0x0000000000006666
  .quad 0x0000000000008888

.data
.balign 16
val_pattern:   .quad 0xdeadbeefcafebabe
val_one_hi:    .quad 0x0000000100000000
abs_ce_pos:    .quad 0x0000000200000005
abs_ce_neg:    .quad 0xfffffffdfffffff5
abs_i64_neg:   .quad -5
abs_i64_min:   .quad 0x8000000000000000
cmp_lhs:       .quad -7
cmp_rhs:       .quad 3
x87_one:       .double 1.0
shift_64:      .long 64
shift_32:      .long 32
abs_i32_pos:   .long 5
abs_i32_neg:   .long -5
abs_i32_min:   .long 0x80000000
add_a:         .long 0x7fffffff
add_b:         .long 1
add_neg:       .long 0xffffffff
scratch_mem:   .quad 0
scratch_mem2:  .quad 0
scratch_x87:   .double 0.0
.balign 16
out_buf:       .zero 160

.section .note.GNU-stack,"",@progbits
