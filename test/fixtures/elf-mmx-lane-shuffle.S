# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .rodata
.p2align 4
lhs_words: .short 32767, -1, 1, 7, -32768, 1, 2, -32768
rhs_words: .short 10, 1, 7, -4, 0, 0, -1, 32767
xmm_words: .short -32768, -6, 32767, -32766, 9, 11, 0, -32768
lhs_dwords: .long -2147483648, 1, 1, 7
rhs_dwords: .long 2147483647, -1, -3, -4
xmm_dwords: .long 2147483647, -6, -2147483648, 1
mmx_words: .short -32768, -6, 9, 11
mmx_alias: .short -32768, -6, -32768, -6
mmx_dwords: .long 2147483647, -2147483648
lhs_bytes: .byte 1, 2, 3, 4, 5, 6, 7, 8
rhs_bytes: .byte 17, 18, 19, 20, 21, 22, 23, 24
mmx_bytes_low: .byte 1, 17, 2, 18, 3, 19, 4, 20
mmx_bytes_high: .byte 5, 21, 6, 22, 7, 23, 8, 24
mmx_dwords_high: .byte 5, 6, 7, 8, 21, 22, 23, 24
success: .ascii "X86_MMX_LANE_SHUFFLE_OK\n"
.set success_len, .-success

.section .bss
.p2align 4
result: .zero 16

.section .text
.macro check_mmx expected
  movq %mm0, result(%rip)
  movq result(%rip), %rax
  cmpq \expected(%rip), %rax
  jne .Lexit
.endm

.macro check_xmm expected
  movdqu %xmm0, result(%rip)
  movq result(%rip), %rax
  cmpq \expected(%rip), %rax
  jne .Lexit
  movq result+8(%rip), %rax
  cmpq \expected+8(%rip), %rax
  jne .Lexit
.endm

_start:
  mov $1, %edi
  movq lhs_words(%rip), %mm0
  phsubw rhs_words(%rip), %mm0
  check_mmx mmx_words

  mov $2, %edi
  movq lhs_words(%rip), %mm0
  phsubw %mm0, %mm0
  check_mmx mmx_alias

  mov $3, %edi
  movq lhs_dwords(%rip), %mm0
  movq rhs_dwords(%rip), %mm1
  phsubd %mm1, %mm0
  check_mmx mmx_dwords

  mov $4, %edi
  movq lhs_bytes(%rip), %mm0
  punpcklbw rhs_bytes(%rip), %mm0
  check_mmx mmx_bytes_low

  mov $5, %edi
  movq lhs_bytes(%rip), %mm0
  punpckhbw rhs_bytes(%rip), %mm0
  check_mmx mmx_bytes_high

  mov $6, %edi
  movq lhs_bytes(%rip), %mm0
  punpckhdq rhs_bytes(%rip), %mm0
  check_mmx mmx_dwords_high

  mov $7, %edi
  movdqu lhs_words(%rip), %xmm0
  phsubw rhs_words(%rip), %xmm0
  check_xmm xmm_words

  mov $8, %edi
  movdqu lhs_dwords(%rip), %xmm0
  phsubd rhs_dwords(%rip), %xmm0
  check_xmm xmm_dwords

  mov $1, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_len, %edx
  syscall
  mov $9, %edi
  cmp $success_len, %rax
  jne .Lexit
  xor %edi, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
