# SPDX-License-Identifier: MIT
.global _start
.global fault_instruction
.section .text
_start:
  movabs $0x123456789abcdef0, %rax
#if defined(DIVIDE_OVERFLOW)
  mov $1, %edx
  mov $1, %ecx
#else
  xor %edx, %edx
  xor %ecx, %ecx
#endif
fault_instruction:
  div %rcx
  ud2
.section .note.GNU-stack,"",@progbits
