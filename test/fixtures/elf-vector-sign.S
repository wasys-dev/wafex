# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -nostdlib -no-pie -Wl,--build-id=none test/fixtures/elf-vector-sign.S -o /tmp/elf-vector-sign
#   /tmp/elf-vector-sign

.global _start
.type _start,@function

.section .data
.p2align 4
data_bytes:
  .byte 0x80, 0x02, 0x03, 0x04, 0x80, 0x7f, 0x01, 0x80
  .byte 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18
control_bytes:
  .byte 0x00, 0x01, 0xff, 0x80, 0x00, 0xff, 0x01, 0x80
  .byte 0x01, 0x00, 0x80, 0xff, 0x01, 0x00, 0xff, 0x80
data_words:
  .short 0x8000, 0x0002, 0x0003, 0x8000, 0x7fff, 0xffff, 0x1234, 0x8000
control_words:
  .short 0x0000, 0x0001, 0xffff, 0x8000, 0x0000, 0xffff, 0x0001, 0x8000
data_dwords:
  .long 0x80000000, 0x00000002, 0x80000000, 0x80000000
control_dwords:
  .long 0x00000000, 0x00000001, 0xffffffff, 0x80000000
.p2align 4
result:
  .zero 72

.section .text
_start:
  # MMX PSIGN instructions update their destination in place (Src/Dst alias).
  movq data_bytes(%rip), %mm0
  movq control_bytes(%rip), %mm1
  psignb %mm1, %mm0
  movq %mm0, result+0(%rip)

  movq data_words(%rip), %mm0
  movq control_words(%rip), %mm1
  psignw %mm1, %mm0
  movq %mm0, result+8(%rip)

  movq data_dwords(%rip), %mm0
  movq control_dwords(%rip), %mm1
  psignd %mm1, %mm0
  movq %mm0, result+16(%rip)

  # XMM forms exercise all lanes with zero, positive, negative, and INT_MIN
  # controls; negating an INT_MIN data lane must wrap back to INT_MIN.
  movdqa data_bytes(%rip), %xmm0
  movdqa control_bytes(%rip), %xmm1
  psignb %xmm1, %xmm0
  movdqu %xmm0, result+24(%rip)

  movdqa data_words(%rip), %xmm0
  movdqa control_words(%rip), %xmm1
  psignw %xmm1, %xmm0
  movdqu %xmm0, result+40(%rip)

  movdqa data_dwords(%rip), %xmm0
  movdqa control_dwords(%rip), %xmm1
  psignd %xmm1, %xmm0
  movdqu %xmm0, result+56(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $72, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
