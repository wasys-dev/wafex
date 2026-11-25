# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .rodata
.p2align 5
packed_singles:
  .long 0, 0x80000000, 0x3f800000, 0xffc00000
  .long 0x80000000, 0, 0xbf800000, 0x7fc00000
packed_doubles:
  .quad 0, 0x8000000000000000
  .quad 0xbff0000000000000, 0x7ff8000000000000
packed_bytes:
  .set lane,0
  .rept 16
  .byte (0x30 + lane) | (((0xc381 >> lane) & 1) << 7)
  .set lane,lane+1
  .endr
  .set lane,0
  .rept 16
  .byte (0x60 + lane) | (((0xa25d >> lane) & 1) << 7)
  .set lane,lane+1
  .endr
success: .ascii "X86_VEX_MOVMSK_OK\n"
.set success_len, .-success

.section .text
.macro check_mask instruction,src,expected,stage
  mov $\stage, %edi
  mov $-1, %rax
  \instruction \src, %eax
  mov $\expected, %edx
  cmp %rdx, %rax
  jne .Lexit
.endm

_start:
  vmovdqu packed_singles(%rip), %ymm0
  check_mask vmovmskps,%xmm0,0x0a,1
  check_mask vmovmskps,%ymm0,0x5a,2

  vmovdqu packed_doubles(%rip), %ymm0
  check_mask vmovmskpd,%xmm0,0x02,3
  check_mask vmovmskpd,%ymm0,0x06,4

  vmovdqu packed_bytes(%rip), %ymm0
  check_mask vpmovmskb,%xmm0,0xc381,5
  check_mask vpmovmskb,%ymm0,0xa25dc381,6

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
