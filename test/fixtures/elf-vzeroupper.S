# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .text
_start:
  vzeroupper
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
