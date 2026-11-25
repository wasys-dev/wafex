# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .rodata
.p2align 4
xmm_src: .byte 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
xmm_dest: .byte 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32
          .zero 16
mmx_src: .byte 1, 2, 3, 4, 5, 6, 7, 8
mmx_dest: .byte 17, 18, 19, 20, 21, 22, 23, 24
          .zero 8
mmx_alias: .byte 8, 1, 2, 3, 4, 5, 6, 7
success: .ascii "X86_MMX_PALIGNR_OK\n"
.set success_len, .-success

.section .bss
.p2align 4
result: .zero 16

.section .text
.macro check_mmx count
  movq mmx_dest(%rip), %mm0
  palignr $\count, mmx_src(%rip), %mm0
  movq %mm0, result(%rip)
  movq result(%rip), %rax
  .if \count < 16
  cmpq mmx_src+\count(%rip), %rax
  .else
  test %rax, %rax
  .endif
  jne .Lfail
.endm

_start:
  .irp count,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,31,255
  check_mmx \count
  .endr

  movq mmx_src(%rip), %mm1
  palignr $7, %mm1, %mm1
  movq %mm1, result(%rip)
  movq result(%rip), %rax
  cmpq mmx_alias(%rip), %rax
  jne .Lfail

  movdqu xmm_dest(%rip), %xmm0
  palignr $17, xmm_src(%rip), %xmm0
  movdqu %xmm0, result(%rip)
  movq result(%rip), %rax
  cmpq xmm_src+17(%rip), %rax
  jne .Lfail
  movq result+8(%rip), %rax
  cmpq xmm_src+25(%rip), %rax
  jne .Lfail

  mov $1, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_len, %edx
  syscall
  cmp $success_len, %rax
  jne .Lfail
  xor %edi, %edi
  jmp .Lexit
.Lfail:
  mov $1, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
