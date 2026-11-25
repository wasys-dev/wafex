# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .rodata
.balign 32
words_left:
  .short 30000, 10000, -30000, -10000, 32767, -10, -32768, 1
  .short -32768, -32768, 32767, 32767, -32000, 1000, 12, -40
words_right:
  .short 1, 2, -4, 8, -32768, -1, 32767, 1
  .short 200, -100, -40, -50, 10, -32768, -32768, 100
ymm_add:
  .short 32767, -32768, 32757, -32767, 3, 4, -32768, 32767
  .short -32768, 32767, -31000, -28, 100, -90, -32758, -32668
ymm_sub:
  .short 20000, -20000, 32767, -32768, -1, -12, -32767, 32766
  .short 0, 0, -32768, 52, 300, 10, 32767, -32768
xmm_add:
  .short 32767, -32768, 32757, -32767, 32767, -32768, 32757, -32767
  .zero 16
xmm_sub:
  .short 20000, -20000, 32767, -32768, -1, -12, -32767, 32766
  .zero 16
shuffle_source:
  .byte 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
  .byte 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48
  .byte 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x50
shuffle_indices:
  .byte 0x1f, 0x80, 0x27, 0x00, 0xff, 0x34, 0x68, 0x01
  .byte 0x13, 0x40, 0x7e, 0x0f, 0x90, 0x72, 0x0a, 0x3b
  .byte 0x00, 0x1f, 0x21, 0x82, 0x7d, 0x0b, 0x9f, 0x40
  .byte 0x02, 0x13, 0x24, 0x35, 0x66, 0xf7, 0x08, 0x79
ymm_shuffle:
  .byte 16, 0, 8, 1, 0, 5, 9, 2, 4, 1, 15, 16, 0, 3, 11, 12
  .byte 0x41, 0x50, 0x42, 0, 0x4e, 0x4c, 0, 0x41
  .byte 0x43, 0x44, 0x45, 0x46, 0x47, 0, 0x49, 0x4a
xmm_shuffle:
  .byte 16, 0, 8, 1, 0, 5, 9, 2, 4, 1, 15, 16, 0, 3, 11, 12
  .zero 16
success: .ascii "X86_VEX_PACKED_LANES_OK\n"
.set success_len, .-success

.section .bss
.balign 32
result: .zero 32

.section .text
.macro check dest, expected
  vmovdqu \dest, result(%rip)
  .irp offset, 0, 8, 16, 24
    movq result+\offset(%rip), %rax
    cmpq \expected+\offset(%rip), %rax
    jne .Lexit
  .endr
.endm

_start:
  mov $1, %edi
  vmovdqu words_left(%rip), %ymm0
  vphaddsw words_right(%rip), %ymm0, %ymm0
  check %ymm0, ymm_add

  mov $2, %edi
  vmovdqu words_left(%rip), %ymm0
  vmovdqu words_right(%rip), %ymm1
  vphsubsw %ymm1, %ymm0, %ymm1
  check %ymm1, ymm_sub

  # Seed the upper destination before the VEX.128 forms.
  mov $3, %edi
  vmovdqu words_left(%rip), %ymm0
  vphaddsw %xmm0, %xmm0, %xmm0
  check %ymm0, xmm_add

  mov $4, %edi
  vmovdqu words_left(%rip), %ymm0
  vphsubsw words_right(%rip), %xmm0, %xmm0
  check %ymm0, xmm_sub

  mov $5, %edi
  vmovdqu shuffle_source(%rip), %ymm0
  vpshufb shuffle_indices(%rip), %ymm0, %ymm0
  check %ymm0, ymm_shuffle

  mov $6, %edi
  vmovdqu shuffle_source(%rip), %ymm0
  vmovdqu shuffle_indices(%rip), %ymm1
  vpshufb %xmm1, %xmm0, %xmm1
  check %ymm1, xmm_shuffle

  mov $1, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_len, %edx
  syscall
  mov $7, %edi
  cmp $success_len, %rax
  jne .Lexit
  xor %edi, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
