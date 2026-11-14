# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
bytes:  .quad 0x40c00100ff81807f
words:  .quad 0x00017fff80018000
dwords: .quad 0x8000000180000000
result: .zero 24

.section .text
_start:
  # In-place aliases cover PABSB/PABSW/PABSD; INT_MIN remains unchanged.
  movq bytes(%rip), %mm0
  pabsb %mm0, %mm0
  movq %mm0, result+0(%rip)

  movq words(%rip), %mm0
  pabsw %mm0, %mm0
  movq %mm0, result+8(%rip)

  movq dwords(%rip), %mm0
  pabsd %mm0, %mm0
  movq %mm0, result+16(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $24, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
