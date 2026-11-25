# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .rodata
.p2align 5
lhs:
  .short -32768, -32768, 32767, -1, -1, 16384, -32768, 32767
  .short -32768, 1, -1, 16384, -16384, 16384, 32767, -32768
rhs:
  .short -32768, 32767, 32767, 16385, 16384, -1, -32767, 2
  .short -32768, 16384, 16385, 16384, 16384, 16385, -32768, -32767
xmm_result:
  .short -32768, -32767, 32766, -1, 0, 0, 32767, 2
  .zero 16
ymm_result:
  .short -32768, -32767, 32766, -1, 0, 0, 32767, 2
  .short -32768, 1, -1, 8192, -8192, 8193, -32767, 32767
ymm_alias:
  .short -32768, -32768, 32766, 0, 0, 8192, -32768, 32766
  .short -32768, 0, 0, 8192, 8192, 8192, 32766, -32768
success: .ascii "X86_VPMULHRSW_OK\n"
.set success_len, .-success

.section .bss
.p2align 5
result: .zero 32

.section .text
.macro check_ymm reg,expected,failure
  vmovdqu \reg, result(%rip)
  .irp offset,0,8,16,24
  movq result+\offset(%rip), %rax
  cmpq \expected+\offset(%rip), %rax
  jne \failure
  .endr
.endm

_start:
  vmovdqu lhs(%rip), %ymm0
  vpmulhrsw rhs(%rip), %xmm0, %xmm0
  check_ymm %ymm0,xmm_result,.Lfail_xmm

  vmovdqu lhs(%rip), %ymm0
  vpmulhrsw rhs(%rip), %ymm0, %ymm1
  check_ymm %ymm1,ymm_result,.Lfail_ymm

  vpmulhrsw %ymm0, %ymm0, %ymm0
  check_ymm %ymm0,ymm_alias,.Lfail_alias

  mov $1, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_len, %edx
  syscall
  mov $4, %edi
  cmp $success_len, %rax
  jne .Lexit
  xor %edi, %edi
  jmp .Lexit
.Lfail_xmm:
  mov $1, %edi
  jmp .Lexit
.Lfail_ymm:
  mov $2, %edi
  jmp .Lexit
.Lfail_alias:
  mov $3, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
