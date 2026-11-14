# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
lhs:    .quad 0xc08000003fc00000  # low=1.5f, high=-4.0f
rhs:    .quad 0x3f00000040100000  # low=2.25f, high=0.5f
result: .zero 24

.section .text
_start:
  # All input values and expected outputs are exactly representable in binary32.
  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  pfadd %mm1, %mm0
  movq %mm0, result+0(%rip)     # [3.75f, -3.5f]

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  pfsub %mm1, %mm0
  movq %mm0, result+8(%rip)     # [-0.75f, -4.5f]

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  pfmul %mm1, %mm0
  movq %mm0, result+16(%rip)    # [3.375f, -2.0f]

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $24, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
