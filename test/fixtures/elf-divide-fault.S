# SPDX-License-Identifier: MIT
.global _start
.global fault_instruction
.section .text
_start:
#if defined(DIVIDE_SIGNED_MIN)
  mov $-1, %rdx
  mov $-1, %rcx
  movabs $0x8000000000000000, %rax
fault_instruction:
  idiv %rcx
#else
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
#endif
  ud2
.section .note.GNU-stack,"",@progbits
