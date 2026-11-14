# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -nostdlib -no-pie -Wl,--build-id=none test/fixtures/elf-vector-widen.S -o /tmp/elf-vector-widen
#   /tmp/elf-vector-widen

.global _start
.type _start,@function

.section .data
.p2align 4
source_bytes:
  .byte 0x80, 0xff, 0x7f, 0x01, 0x81, 0x02, 0xfe, 0x55
  .byte 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x88
source_words:
  .short 0x8000, 0xffff, 0x7fff, 0x1234, 0x8765, 0x0102, 0xfedc, 0x55aa
source_dwords:
  .long 0x80000000, 0xffffffff, 0x7fffffff, 0x12345678
dot_unsigned:
  .byte 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
dot_signed:
  .byte 0xff, 0x80, 0x7f, 0x01, 0x02, 0xfe, 0xff, 0x7f
  .byte 0x03, 0xfc, 0x80, 0x40, 0x7f, 0xff, 0x01, 0xfe
.p2align 4
result:
  .zero 112

.section .text
_start:
  # The SSE4.1 sign/zero-extend moves exercise 8->16, 16->32, and 32->64.
  pmovsxbw source_bytes(%rip), %xmm0
  movdqu %xmm0, result(%rip)
  pmovzxbw source_bytes(%rip), %xmm0
  movdqu %xmm0, result+16(%rip)

  pmovsxwd source_words(%rip), %xmm0
  movdqu %xmm0, result+32(%rip)
  pmovzxwd source_words(%rip), %xmm0
  movdqu %xmm0, result+48(%rip)

  pmovsxdq source_dwords(%rip), %xmm0
  movdqu %xmm0, result+64(%rip)
  pmovzxdq source_dwords(%rip), %xmm0
  movdqu %xmm0, result+80(%rip)

  # PMADDUBSW lowers through both low- and high-half signed/unsigned widens.
  movdqa dot_unsigned(%rip), %xmm0
  movdqa dot_signed(%rip), %xmm1
  pmaddubsw %xmm1, %xmm0
  movdqu %xmm0, result+96(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $112, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
