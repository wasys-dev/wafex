# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 4
mmx_lhs: .short -32768, -32768, 32767, -1
mmx_rhs: .short -32768, 32767, 32767, 16385
mmx_expected: .short -32768, -32767, 32766, -1

sse_lhs: .short -32768, -32768, 32767, -1, -1, 16384, -32768, 32767
sse_rhs: .short -32768, 32767, 32767, 16385, 16384, -1, -32767, 2
sse_expected: .short -32768, -32767, 32766, -1, 0, 0, 32767, 2

alias_words: .short -32768, -1, 32767, 0
alias_expected: .short -32768, 0, 32766, 0

result_mmx: .zero 8
result_sse: .zero 16
result_alias: .zero 8

.section .text
_start:
  # PMULHRSW rounds the signed products, including the -32768 * -32768 wrap case.
  movq mmx_lhs(%rip), %mm0
  movq mmx_rhs(%rip), %mm1
  pmulhrsw %mm1, %mm0
  movq %mm0, result_mmx(%rip)
  movq result_mmx(%rip), %rax
  cmpq mmx_expected(%rip), %rax
  jne fail

  # The SSE form covers all eight words and negative products around the rounding tie.
  movdqu sse_lhs(%rip), %xmm0
  movdqu sse_rhs(%rip), %xmm1
  pmulhrsw %xmm1, %xmm0
  movdqu %xmm0, result_sse(%rip)
  movq result_sse(%rip), %rax
  cmpq sse_expected(%rip), %rax
  jne fail
  movq result_sse+8(%rip), %rax
  cmpq sse_expected+8(%rip), %rax
  jne fail

  # The destination also aliases both inputs for a second MMX case.
  movq alias_words(%rip), %mm2
  pmulhrsw %mm2, %mm2
  movq %mm2, result_alias(%rip)
  movq result_alias(%rip), %rax
  cmpq alias_expected(%rip), %rax
  jne fail

  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
