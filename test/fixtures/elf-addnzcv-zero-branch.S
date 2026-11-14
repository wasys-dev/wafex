# Exercise zero-branch folding for dead ADD flag producers at both integer
# widths. The input is the process argc so the wrapped-zero result is not a
# compile-time constant. The final case also consumes carry after the zero
# branch and must keep the original flag-producing add.
.section .text
.global _start
.type _start,@function
_start:
  # 32-bit modular wrap to zero: argc + (-argc).
  movl (%rsp), %eax
  movl %eax, %ecx
  notl %ecx
  addl $1, %ecx
  addl %ecx, %eax
  jz .L32_zero
  jmp .Lfail
.L32_zero:

  # 64-bit modular wrap to zero.
  movq (%rsp), %rax
  movq %rax, %rcx
  notq %rcx
  addq $1, %rcx
  addq %rcx, %rax
  jz .L64_zero
  jmp .Lfail
.L64_zero:

  # Carry remains live through the first branch. The condition folder must
  # leave this flag producer intact because JC consumes the same flags.
  movl (%rsp), %eax
  movl %eax, %ecx
  notl %ecx
  addl $1, %ecx
  addl %ecx, %eax
  jz .Lflags_zero
  jmp .Lfail
.Lflags_zero:
  jc .Lflags_carry
  jmp .Lfail
.Lflags_carry:

  movl $1, %eax
  movl $1, %edi
  leaq .Lok_message(%rip), %rsi
  movl $.Lok_length, %edx
  syscall
  testq %rax, %rax
  js .Lfail
  xorl %edi, %edi
  jmp .Lexit

.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .rodata
.Lok_message:
  .ascii "ADDNZCV_ZERO_BRANCH_OK\n"
.set .Lok_length, .-.Lok_message
