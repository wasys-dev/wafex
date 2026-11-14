# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  movdqu input(%rip), %xmm0
  movdqu mask(%rip), %xmm1
  movdqa %xmm0, %xmm2
  pand %xmm1, %xmm0
  pandn %xmm2, %xmm1
  por %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  mov input(%rip), %rax
  cmp result(%rip), %rax
  jne fail
  mov input+8(%rip), %rax
  cmp result+8(%rip), %rax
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
input:
  .quad 0x1122334455667788, 0x99aabbccddeeff00
mask:
  .quad 0x00ff00ff00ff00ff, 0xf0f0f0f0f0f0f0f0
result:
  .zero 16
.section .note.GNU-stack,"",@progbits
