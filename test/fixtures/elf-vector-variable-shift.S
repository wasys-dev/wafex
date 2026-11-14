# SPDX-License-Identifier: MIT
.global _start
.text

.macro CHECK32 address, value
  cmpl $\value, \address(%rip)
  jne fail
.endm

.macro CHECK64 address, value
  mov \address(%rip), %rax
  movabs $\value, %rdx
  cmp %rdx, %rax
  jne fail
.endm

_start:
  movdqu data32_left(%rip), %xmm0
  movdqu count32_left(%rip), %xmm1
  vpsllvd %xmm1, %xmm0, %xmm2
  movdqu %xmm2, result32_left(%rip)
  CHECK32 result32_left + 0, 1
  CHECK32 result32_left + 4, 0
  CHECK32 result32_left + 8, 0x80000000
  CHECK32 result32_left + 12, 0

  movdqu data32_right(%rip), %xmm0
  movdqu count32_right(%rip), %xmm1
  vpsrlvd %xmm1, %xmm0, %xmm2
  movdqu %xmm2, result32_right(%rip)
  CHECK32 result32_right + 0, 0x80000000
  CHECK32 result32_right + 4, 0x40000000
  CHECK32 result32_right + 8, 1
  CHECK32 result32_right + 12, 0

  movdqu data32_arithmetic(%rip), %xmm0
  movdqu count32_arithmetic(%rip), %xmm1
  vpsravd %xmm1, %xmm0, %xmm2
  movdqu %xmm2, result32_arithmetic(%rip)
  CHECK32 result32_arithmetic + 0, 0xffffffff
  CHECK32 result32_arithmetic + 4, 0xffffffff
  CHECK32 result32_arithmetic + 8, 0xffffffff
  CHECK32 result32_arithmetic + 12, 0

  movdqu data64_left(%rip), %xmm0
  movdqu count64_left(%rip), %xmm1
  vpsllvq %xmm1, %xmm0, %xmm2
  movdqu %xmm2, result64_left(%rip)
  CHECK64 result64_left + 0, 0x8000000000000000
  CHECK64 result64_left + 8, 0

  movdqu data64_right(%rip), %xmm0
  movdqu count64_right(%rip), %xmm1
  vpsrlvq %xmm1, %xmm0, %xmm2
  movdqu %xmm2, result64_right(%rip)
  CHECK64 result64_right + 0, 1
  CHECK64 result64_right + 8, 0

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
data32_left:
  .long 1, 0x80000000, 0xffffffff, 0x12345678
count32_left:
  .long 0, 1, 31, 32
data32_right:
  .long 0x80000000, 0x80000001, 0xffffffff, 0x12345678
count32_right:
  .long 0, 1, 31, 0xffffffff
data32_arithmetic:
  .long 0xffffffff, 0xfffffffe, 0x80000000, 0x7fffffff
count32_arithmetic:
  .long 0, 1, 31, 32
data64_left:
  .quad 1, 0x8000000000000000
count64_left:
  .quad 63, 64
data64_right:
  .quad 0x8000000000000000, 0xffffffffffffffff
count64_right:
  .quad 63, 100
result32_left: .zero 16
result32_right: .zero 16
result32_arithmetic: .zero 16
result64_left: .zero 16
result64_right: .zero 16

.section .note.GNU-stack,"",@progbits
