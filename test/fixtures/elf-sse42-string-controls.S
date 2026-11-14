# SPDX-License-Identifier: MIT
.global _start
.section .text
.macro SAVE_FLAGS offset
  setc \offset(%rdi)
  setz \offset+1(%rdi)
  sets \offset+2(%rdi)
  seto \offset+3(%rdi)
.endm
.macro COMPARE control
  movdqa lhs(%rip), %xmm0
  movdqa rhs(%rip), %xmm1
  pcmpistri $\control, %xmm1, %xmm0
  mov %ecx, 0(%rdi)
  SAVE_FLAGS 4
  pcmpistrm $\control, %xmm1, %xmm0
  movdqu %xmm0, 8(%rdi)
  SAVE_FLAGS 24
  movdqa lhs(%rip), %xmm0
  mov $5, %eax
  mov $-3, %edx
  pcmpestri $\control, %xmm1, %xmm0
  mov %ecx, 28(%rdi)
  SAVE_FLAGS 32
  pcmpestrm $\control, %xmm1, %xmm0
  movdqu %xmm0, 36(%rdi)
  SAVE_FLAGS 52
  add $56, %rdi
.endm
_start:
  lea result(%rip), %rdi
  COMPARE 0
  COMPARE 4
  COMPARE 8
  COMPARE 12
  COMPARE 16
  COMPARE 20
  COMPARE 24
  COMPARE 28
  COMPARE 48
  COMPARE 52
  COMPARE 56
  COMPARE 60
  COMPARE 3
  COMPARE 7
  COMPARE 11
  COMPARE 15
  COMPARE 64
  COMPARE 76
  COMPARE 127
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $1064, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.section .data
.p2align 4
lhs: .byte 0x61, 0x7a, 0x80, 0xff, 0x62, 0, 0x41, 0x5a, 0, 0, 0, 0, 0, 0, 0, 0
rhs: .byte 0x62, 0x7b, 0xff, 0, 0x61, 0x80, 0x7a, 0, 0, 0, 0, 0, 0, 0, 0, 0
result: .zero 1064
.section .note.GNU-stack,"",@progbits
