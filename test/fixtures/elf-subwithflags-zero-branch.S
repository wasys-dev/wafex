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
