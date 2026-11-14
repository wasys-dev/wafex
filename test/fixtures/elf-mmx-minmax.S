# SPDX-License-Identifier: MIT
.section .rodata
.balign 8
signed_a:
  .word 0x8000, 0x7fff, 0xfffe, 0x1234
signed_b:
  .word 0x7fff, 0x8000, 0x0001, 0xedcc
unsigned_a:
  .byte 0x80, 0xff, 0x00, 0x01, 0x7f, 0x80, 0xfe, 0x10
unsigned_b:
  .byte 0x7f, 0x01, 0xff, 0x00, 0x80, 0x7f, 0x10, 0x20

.section .data
.balign 8
result:
  .zero 8

.macro CHECK_MMX_MINMAX operation, left, right, expected
  movq \left(%rip), %mm0
  movq \right(%rip), %mm1
  \operation %mm1, %mm0
  movq %mm0, result(%rip)
  movabsq $\expected, %rax
  cmpq %rax, result(%rip)
  jne fail
.endm

.section .text
.global _start
.type _start,@function
_start:
  # Signed endpoints and negative values across all four 16-bit lanes.
  CHECK_MMX_MINMAX pminsw, signed_a, signed_b, 0xedccfffe80008000
  CHECK_MMX_MINMAX pmaxsw, signed_a, signed_b, 0x123400017fff7fff

  # Unsigned comparisons include high-bit-set values so signed ordering differs.
  CHECK_MMX_MINMAX pminub, unsigned_a, unsigned_b, 0x10107f7f0000017f
  CHECK_MMX_MINMAX pmaxub, unsigned_a, unsigned_b, 0x20fe808001ffff80

  emms
  xor %edi, %edi
  jmp exit
fail:
  emms
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
