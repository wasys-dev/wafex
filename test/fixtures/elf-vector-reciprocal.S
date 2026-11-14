# SPDX-License-Identifier: MIT
.section .rodata
.balign 16
rcp_input:
  .long 0x40400000, 0xc0000000, 0x00000000, 0x7f800000 # 3, -2, +0, +inf
rsqrt_input:
  .long 0x40800000, 0x41100000, 0x00000000, 0xbf800000 # 4, 9, +0, -1
three: .long 0x40400000
negative_two: .long 0xc0000000
four: .long 0x40800000
nine: .long 0x41100000
one: .long 0x3f800000
rcp_tolerance: .long 0x3a83126f # 0.001
rsqrt_tolerance: .long 0x3ba3d70a # 0.005
.balign 16
absolute_value_mask: .long 0x7fffffff, 0, 0, 0

.section .data
.balign 16
result: .zero 16

.section .text
.global _start
.type _start,@function
_start:
  # Packed reciprocal checks two finite lanes with a relative error bound,
  # then verifies signed-zero and infinity special cases. The destination
  # aliases the source to exercise post-RA lane replacement.
  movups rcp_input(%rip), %xmm0
  rcpps %xmm0, %xmm0
  movups %xmm0, result(%rip)

  movss result(%rip), %xmm1
  mulss three(%rip), %xmm1
  subss one(%rip), %xmm1
  andps absolute_value_mask(%rip), %xmm1
  ucomiss rcp_tolerance(%rip), %xmm1
  jp fail
  ja fail

  movss result+4(%rip), %xmm1
  mulss negative_two(%rip), %xmm1
  subss one(%rip), %xmm1
  andps absolute_value_mask(%rip), %xmm1
  ucomiss rcp_tolerance(%rip), %xmm1
  jp fail
  ja fail
  cmpl $0x7f800000, result+8(%rip)
  jne fail
  cmpl $0x00000000, result+12(%rip)
  jne fail

  # Packed reciprocal square root uses finite relative-error checks plus the
  # x86 zero/negative-input result classes.
  movups rsqrt_input(%rip), %xmm0
  rsqrtps %xmm0, %xmm0
  movups %xmm0, result(%rip)

  movss result(%rip), %xmm1
  mulss result(%rip), %xmm1
  mulss four(%rip), %xmm1
  subss one(%rip), %xmm1
  andps absolute_value_mask(%rip), %xmm1
  ucomiss rsqrt_tolerance(%rip), %xmm1
  jp fail
  ja fail

  movss result+4(%rip), %xmm1
  mulss result+4(%rip), %xmm1
  mulss nine(%rip), %xmm1
  subss one(%rip), %xmm1
  andps absolute_value_mask(%rip), %xmm1
  ucomiss rsqrt_tolerance(%rip), %xmm1
  jp fail
  ja fail
  cmpl $0x7f800000, result+8(%rip)
  jne fail
  cmpl $0xffc00000, result+12(%rip)
  jne fail

  xorl %edi, %edi
  jmp exit
fail:
  movl $1, %edi
exit:
  movl $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
