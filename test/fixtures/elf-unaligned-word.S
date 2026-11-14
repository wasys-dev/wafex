# SPDX-License-Identifier: MIT
.text
.global _start
_start:
  movw $0xa1b2, word+1(%rip)
  movzwl word+1(%rip), %eax
  cmp $0xa1b2, %eax
  jne fail
  movabs $0x1122334455a1b288, %rax
  cmp %rax, word(%rip)
  jne fail

  movabs $0x1122334455667788, %rax
  mov %rax, word(%rip)
  movl $0x89abcdef, word+3(%rip)
  mov word+3(%rip), %eax
  cmp $0x89abcdef, %eax
  jne fail
  movabs $0x1189abcdef667788, %rax
  cmp %rax, word(%rip)
  jne fail

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.data
.balign 16
word:
  .quad 0x1122334455667788
.section .note.GNU-stack,"",@progbits
