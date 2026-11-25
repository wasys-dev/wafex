# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .rodata
.p2align 4
lhs: .short 30000, 10000, -30000, -10000, 32767, -10, -32768, 1
rhs: .short 1, 2, -4, 8, -32768, -1, 32767, 1
xmm_add: .short 32767, -32768, 32757, -32767, 3, 4, -32768, 32767
xmm_sub: .short 20000, -20000, 32767, -32768, -1, -12, -32767, 32766
xmm_alias: .short 32767, -32768, 32757, -32767, 32767, -32768, 32757, -32767
mmx_add: .short 32767, -32768, 3, 4
mmx_sub: .short 20000, -20000, -1, -12
mmx_alias: .short 20000, -20000, 20000, -20000
success: .ascii "X86_HORIZ_SAT_WORD_OK\n"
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
  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  phaddsw %mm1, %mm0
  check_mmx mmx_add

  mov $2, %edi
  movq lhs(%rip), %mm0
  phsubsw %mm1, %mm0
  check_mmx mmx_sub

  mov $3, %edi
  movq lhs(%rip), %mm0
  phsubsw %mm0, %mm0
  check_mmx mmx_alias

  mov $4, %edi
  movdqu lhs(%rip), %xmm0
  phaddsw rhs(%rip), %xmm0
  check_xmm xmm_add

  mov $5, %edi
  movdqu lhs(%rip), %xmm0
  movdqu rhs(%rip), %xmm1
  phsubsw %xmm1, %xmm0
  check_xmm xmm_sub

  mov $6, %edi
  movdqu lhs(%rip), %xmm0
  phaddsw %xmm0, %xmm0
  check_xmm xmm_alias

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
