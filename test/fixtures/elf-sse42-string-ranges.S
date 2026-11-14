// SPDX-License-Identifier: MIT
.global _start
.section .text
_start:
  # Unsigned byte range [0x7f, 0x80]: skip 0x7e, then match the lower bound.
  movdqa range_u8(%rip), %xmm0
  movdqa candidates_u8(%rip), %xmm1
  pcmpistri $4, %xmm1, %xmm0
  mov %ecx, result+0(%rip)

  # The same endpoints are reversed in signed order, so signed ranges match none.
  movdqa range_u8(%rip), %xmm0
  movdqa candidate_80(%rip), %xmm1
  pcmpistri $6, %xmm1, %xmm0
  mov %ecx, result+4(%rip)

  # Explicit lengths exercise the same unsigned/signed distinction.
  movdqa range_u8(%rip), %xmm0
  movdqa candidate_80(%rip), %xmm1
  mov $2, %eax
  mov $1, %edx
  pcmpestri $4, %xmm1, %xmm0
  mov %ecx, result+8(%rip)

  movdqa range_u8(%rip), %xmm0
  movdqa candidate_80(%rip), %xmm1
  mov $2, %eax
  mov $1, %edx
  pcmpestri $6, %xmm1, %xmm0
  mov %ecx, result+12(%rip)

  # Unsigned word range [0x7fff, 0x8000] includes 0x8000; signed does not.
  movdqa range_u16(%rip), %xmm0
  movdqa candidate_8000(%rip), %xmm1
  pcmpistri $5, %xmm1, %xmm0
  mov %ecx, result+16(%rip)

  movdqa range_u16(%rip), %xmm0
  movdqa candidate_8000(%rip), %xmm1
  pcmpistri $7, %xmm1, %xmm0
  mov %ecx, result+20(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $24, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start

.section .rodata
.p2align 4
range_u8:        .byte 0x7f, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
candidates_u8:   .byte 0x7e, 0x7f, 0x80, 0x81, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
candidate_80:    .byte 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
range_u16:       .short 0x7fff, 0x8000, 0, 0, 0, 0, 0, 0
candidate_8000:  .short 0x8000, 0, 0, 0, 0, 0, 0, 0

.section .data
.p2align 2
result: .zero 24

.section .note.GNU-stack,"",@progbits
