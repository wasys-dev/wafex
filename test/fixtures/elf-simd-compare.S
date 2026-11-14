# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  movdqu left(%rip), %xmm0
  movdqu right(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  movabs $0x00ff00000000ff00, %rax
  cmp %rax, result(%rip)
  jne fail
  movdqu left(%rip), %xmm0
  pcmpgtb %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  movabs $0xff000000ffff0000, %rax
  cmp %rax, result(%rip)
  jne fail
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.data
.balign 16
left:
  .byte -1, 0, 1, 127, -128, 4, 5, 6
  .quad 0
right:
  .byte 0, 0, -1, -128, 127, 7, 5, 4
  .quad 0
result:
  .zero 16
.section .note.GNU-stack,"",@progbits
