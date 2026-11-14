# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.balign 16
xmm_left:     .word 1, 2, 3, 4, 5, 6, 7, 8
xmm_right:    .word 10, 20, 30, 40, 50, 60, 70, 80
xmm_result:   .zero 16
mmx_left:     .word 2, 3, 4, 5
mmx_right:    .word 7, 11, 13, 17
mmx_result:   .zero 8

.section .text
_start:
  # XMM PMADDWD lowers the pairwise accumulation to 128-bit VAddP.
  movdqu xmm_left(%rip), %xmm0
  movdqu xmm_right(%rip), %xmm1
  pmaddwd %xmm1, %xmm0
  movdqu %xmm0, xmm_result(%rip)
  cmpl $50, xmm_result(%rip)
  jne fail
  cmpl $250, xmm_result+4(%rip)
  jne fail
  cmpl $610, xmm_result+8(%rip)
  jne fail
  cmpl $1130, xmm_result+12(%rip)
  jne fail
  mov $1, %eax
  mov $1, %edi
  lea xmm_result(%rip), %rsi
  mov $16, %edx
  syscall

  # MMX PMADDWD also exercises the 64-bit register form.
  movq mmx_left(%rip), %mm0
  movq mmx_right(%rip), %mm1
  pmaddwd %mm1, %mm0
  movq %mm0, mmx_result(%rip)
  cmpl $47, mmx_result(%rip)
  jne fail
  cmpl $137, mmx_result+4(%rip)
  jne fail
  mov $1, %eax
  mov $1, %edi
  lea mmx_result(%rip), %rsi
  mov $8, %edx
  syscall

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
