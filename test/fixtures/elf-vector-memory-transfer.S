# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .data
.p2align 4
scalar8:    .byte 0xd3
.p2align 2
scalar16:   .short 0x91e7
scalar32:   .long 0x3f123456
scalar64:   .quad 0x8123456789abcdef
vector128:  .quad 0x0123456789abcdef, 0xfedcba9876543210
.p2align 5
vector256:  .quad 0x1020304050607080, 0x8877665544332211
            .quad 0xdeadbeefcafebabe, 0x123456789abcdef0
result:     .zero 32

.section .text
_start:
  # Each memory broadcast consumes only its scalar source lane.
  vpbroadcastb scalar8(%rip), %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  vpbroadcastw scalar16(%rip), %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  vbroadcastss scalar32(%rip), %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  vbroadcastsd scalar64(%rip), %ymm0
  vmovdqu %ymm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $32, %edx
  syscall

  # VBROADCASTF128 is represented as one 128-bit memory load followed by
  # duplicating that loaded vector into both halves of a YMM register.
  vbroadcastf128 vector128(%rip), %ymm0
  vmovdqu %ymm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $32, %edx
  syscall

  # A YMM non-temporal load lowers to two exact 128-bit loads at +0 and +16.
  vmovntdqa vector256(%rip), %ymm0
  vmovdqu %ymm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $32, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
