# SPDX-License-Identifier: MIT
# Baseline x86-64 reference probe for BranchFoldingPass.cpp:
#   - FoldDeadCompareBranch / IsFlagNeutralGap must NOT delete or downgrade
#     flag producers across OP_LOADMEM / OP_STOREMEM (preserving exact flags).
#   - NormalizeWasmFlagSelects must preserve exact cmov results after cmp/sub
#     and pf_raw/af_raw stores.
# Uses strictly write(1) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming. Emits 48 deterministic bytes on stdout.
.text
.global _start
.type _start,@function

_start:
  leaq data_buf(%rip), %rsi
  leaq out_buf(%rip), %rdi

  # Case 1: testq followed by load before je (ZF=1 taken).
  xorl %eax, %eax
  testq %rax, %rax
  movq 0(%rsi), %rbx
  je .Lc1_eq
  movq $0, %rcx
  jmp .Lc1_done
.Lc1_eq:
  movq %rbx, %rcx
.Lc1_done:
  movq %rcx, 0(%rdi)

  # Case 2: testq followed by store before jne (ZF=0 taken).
  movq $0x55, %rax
  testq %rax, %rax
  movq %rax, 16(%rsi)
  jne .Lc2_ne
  movq $0, %rcx
  jmp .Lc2_done
.Lc2_ne:
  movq 16(%rsi), %rcx
.Lc2_done:
  movq %rcx, 8(%rdi)

  # Case 3: cmpq followed by load before jb (unsigned borrow taken).
  movq $3, %rax
  movq $9, %rdx
  cmpq %rdx, %rax
  movq 8(%rsi), %rbx
  jb .Lc3_lt
  movq $0, %rcx
  jmp .Lc3_done
.Lc3_lt:
  movq %rbx, %rcx
.Lc3_done:
  movq %rcx, 16(%rdi)

  # Case 4: subq followed by store before cmovb/cmovae.
  movq $4, %rax
  movq $10, %rdx
  movq $0x1111, %r8
  movq $0x2222, %r9
  subq %rdx, %rax
  movq %rax, 24(%rsi)
  cmovbq %r8, %r9
  movq %r9, 24(%rdi)

  # Case 5: addq producing CF=1 followed by load before jae/jb.
  movabsq $0xfffffffffffffff0, %rax
  addq $0x20, %rax
  movq 0(%rsi), %rbx
  jb .Lc5_cf
  movq $0, %rcx
  jmp .Lc5_done
.Lc5_cf:
  movq %rax, %rcx
.Lc5_done:
  movq %rcx, 32(%rdi)

  # Case 6: cmpq signed SF!=OF followed by load before jl.
  movq $-7, %rax
  movq $5, %rdx
  cmpq %rdx, %rax
  movq 8(%rsi), %rbx
  jl .Lc6_lt
  movq $0, %rcx
  jmp .Lc6_done
.Lc6_lt:
  movq $0xcafebabe, %rcx
.Lc6_done:
  movq %rcx, 40(%rdi)

  # Emit 48 deterministic bytes on stdout.
  movl $1, %eax
  movl $1, %edi
  leaq out_buf(%rip), %rsi
  movl $48, %edx
  syscall
  cmpq $48, %rax
  jne .Lfail

  # Inline self-check against expected_buf (6 qwords = 48 bytes).
  leaq out_buf(%rip), %rsi
  leaq expected_buf(%rip), %rdi
  movl $6, %ecx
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
.balign 16
expected_buf:
  .quad 0x1122334455667788
  .quad 0x0000000000000055
  .quad 0x99aabbccddeeff00
  .quad 0x0000000000001111
  .quad 0x0000000000000010
  .quad 0x00000000cafebabe

.data
.balign 16
data_buf:
  .quad 0x1122334455667788
  .quad 0x99aabbccddeeff00
  .quad 0
  .quad 0
.balign 16
out_buf:
  .zero 48

.section .note.GNU-stack,"",@progbits
