// SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .text
_start:
  # An all-clear mask suppresses every access even when the base is unmapped.
  vxorps %xmm0, %xmm0, %xmm0
  mov $-4096, %rax
  vmaskmovps (%rax), %xmm0, %xmm1
  vmaskmovps %xmm1, %xmm0, (%rax)
  vmaskmovpd (%rax), %xmm0, %xmm1
  vmaskmovpd %xmm1, %xmm0, (%rax)

  # Dword loads zero masked-off lanes; stores leave those destinations intact.
  vmovdqa load_mask32(%rip), %xmm0
  vmaskmovps load_data32(%rip), %xmm0, %xmm1
  vmovdqu %xmm1, result+0(%rip)

  vmovdqa store_mask32(%rip), %xmm0
  vmovdqa store_data32(%rip), %xmm1
  vmaskmovps %xmm1, %xmm0, target32(%rip)
  vmovdqu target32(%rip), %xmm1
  vmovdqu %xmm1, result+16(%rip)

  # Qword forms use the same high-bit mask rule for two lanes.
  vmovdqa load_mask64(%rip), %xmm0
  vmaskmovpd load_data64(%rip), %xmm0, %xmm1
  vmovdqu %xmm1, result+32(%rip)

  vmovdqa store_mask64(%rip), %xmm0
  vmovdqa store_data64(%rip), %xmm1
  vmaskmovpd %xmm1, %xmm0, target64(%rip)
  vmovdqu target64(%rip), %xmm1
  vmovdqu %xmm1, result+48(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $64, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start

.section .data
.p2align 4
load_mask32:  .long 0x80000000, 0, 0x80000000, 0
load_data32:  .long 0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00
store_mask32: .long 0, 0x80000000, 0, 0x80000000
store_data32: .long 0xaaaa0000, 0xbbbb1111, 0xcccc2222, 0xdddd3333
target32:     .long 0x11111111, 0x22222222, 0x33333333, 0x44444444

load_mask64:  .quad 0x8000000000000000, 0
load_data64:  .quad 0x0123456789abcdef, 0xfedcba9876543210
store_mask64: .quad 0, 0x8000000000000000
store_data64: .quad 0x1111222233334444, 0x5555666677778888
target64:     .quad 0x9999aaaabbbbcccc, 0xddddeeeeffff0000
result:       .zero 64

.section .note.GNU-stack,"",@progbits
