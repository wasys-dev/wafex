# Exercise 32- and 64-bit SUB-with-flags zero branches with live register
# results. The final subtraction has a later carry consumer and must retain
# its flag write.
.section .text
.global _start
.type _start,@function
_start:
  # The launcher starts the guest without extra arguments, so argc is one.
  # Keep the source dynamic to the translator and observe the result register.
  movl (%rsp), %eax
  subl $1, %eax
  jz .L32_zero
  jmp .Lfail
.L32_zero:
  testl %eax, %eax
  jnz .Lfail

  movq (%rsp), %rax
  subq $1, %rax
  jz .L64_zero
  jmp .Lfail
.L64_zero:
  testq %rax, %rax
  jnz .Lfail

  # Set CF first; SUB must clear it for 1 - 1. JZ cannot be rewritten to a
  # direct result comparison because JNC in its successor still reads CF.
  stc
  movl (%rsp), %eax
  subl $1, %eax
  jz .Lflags_zero
  jmp .Lfail
.Lflags_zero:
  jnc .Lcarry_cleared
  jmp .Lfail
.Lcarry_cleared:
  # High garbage must not contribute to a 32-bit operation. Observe both
  # the flags and the zero-extended register after signed overflow.
  movabsq $0x123456787fffffff, %rdx
  addl (%rsp), %edx
  jno .Lfail
  jnc .Ladd_no_carry
  jmp .Lfail
.Ladd_no_carry:
  jns .Lfail
  movl $0x80000000, %eax
  cmpq %rax, %rdx
  jne .Lfail

  movabsq $0xabcdef1280000000, %rdx
  subl (%rsp), %edx
  jno .Lfail
  jc .Lfail
  js .Lfail
  cmpq $0x7fffffff, %rdx
  jne .Lfail

  # Same source and destination. Doubling INT_MIN produces zero, carry
  # and signed overflow together.
  movl $0x80000000, %edx
  addl %edx, %edx
  jnz .Lfail
  jnc .Lfail
  jno .Lfail
  testq %rdx, %rdx
  jnz .Lfail

  movl $1, %eax
  movl $1, %edi
  leaq .Lok_message(%rip), %rsi
  movl $.Lok_length, %edx
  syscall
  cmpl $.Lok_length, %eax
  jne .Lfail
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
  .ascii "SUBWITHFLAGS_ZERO_BRANCH_OK\n"
.set .Lok_length, .-.Lok_message
