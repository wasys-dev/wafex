# SPDX-License-Identifier: MIT
# Verify CMP/Jcc direct-comparison lowering under full SMC while preserving the
# original arithmetic flags for the following carry branches.

.section .text
.global _start
.type _start,@function
_start:
  # 32-bit register compare: equal gives ZF=1 and CF=0.
  movl $0x12345678, %eax
  movl $0x12345678, %ebx
  cmpl %ebx, %eax
  jne .Lfail
  jc .Lfail

  # 32-bit register compare: 4 - 5 is nonzero with CF=1.
  movl $4, %eax
  movl $5, %ebx
  cmpl %ebx, %eax
  je .Lfail
  jnc .Lfail

  # 32-bit immediate compare, followed by a carry observation.
  movl $0x23456789, %eax
  cmpl $0x23456789, %eax
  jne .Lfail
  jc .Lfail

  # 64-bit register compare, followed by a carry observation.
  movabsq $0x123456789abcdef0, %rax
  movabsq $0x123456789abcdef0, %rbx
  cmpq %rbx, %rax
  jne .Lfail
  jc .Lfail

  # 64-bit immediate compare. The imm32 is sign-extended by CMP r/m64, imm32.
  movq $-7, %rax
  cmpq $-7, %rax
  jne .Lfail
  jc .Lfail

  xorl %edi, %edi
  jmp .Lexit

.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
