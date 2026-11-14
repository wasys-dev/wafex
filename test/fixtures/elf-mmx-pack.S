# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
sswb_lower: .short -32768, -129, -128, 127
sswb_upper: .short 128, -1, 0, 32767
ssdw_lower: .long -2147483648, -32769
ssdw_upper: .long 32768, 2147483647
uswb_lower: .short -32768, -1, 0, 255
uswb_upper: .short 256, 32767, 128, -1
alias_words: .short -129, -1, 127, 128
result: .zero 32

.section .text
_start:
  # PACKSSWB: signed saturation on both distinct MMX operands.
  lea sswb_lower(%rip), %rax
  movq (%rax), %mm0
  lea sswb_upper(%rip), %rax
  movq (%rax), %mm1
  packsswb %mm1, %mm0
  movq %mm0, result+0(%rip)

  # PACKSSDW: signed dword-to-word saturation at both limits.
  lea ssdw_lower(%rip), %rax
  movq (%rax), %mm0
  lea ssdw_upper(%rip), %rax
  movq (%rax), %mm1
  packssdw %mm1, %mm0
  movq %mm0, result+8(%rip)

  # PACKUSWB: signed words clamp to the unsigned byte range.
  lea uswb_lower(%rip), %rax
  movq (%rax), %mm0
  lea uswb_upper(%rip), %rax
  movq (%rax), %mm1
  packuswb %mm1, %mm0
  movq %mm0, result+16(%rip)

  # Both operands and the destination alias the same MMX register.
  lea alias_words(%rip), %rax
  movq (%rax), %mm2
  packsswb %mm2, %mm2
  movq %mm2, result+24(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $32, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
