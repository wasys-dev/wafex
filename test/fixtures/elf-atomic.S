# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  lea value(%rip), %rsi
  mov $1, %rax
  lock xadd %rax, (%rsi)
  cmp $1, %rax
  jne fail
  mov $2, %rax
  mov $7, %rbx
  lock cmpxchg %rbx, (%rsi)
  jne fail
  cmpq $7, (%rsi)
  jne fail
  # A failed compare writes the old memory value back to RAX and leaves
  # memory unchanged.
  mov $8, %rax
  mov $9, %rbx
  lock cmpxchg %rbx, (%rsi)
  je fail
  cmp $7, %rax
  jne fail
  cmpq $7, (%rsi)
  jne fail
  # XCHG returns the old memory value in its register operand.
  mov $11, %rbx
  xchg %rbx, (%rsi)
  cmp $7, %rbx
  jne fail
  cmpq $11, (%rsi)
  jne fail
  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.data
.balign 8
value:
  .quad 1
.section .note.GNU-stack,"",@progbits
