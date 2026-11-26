# SPDX-License-Identifier: MIT
# Install this valid x86 ELF as blocked-exec.elf with mode 0644.
.text
.globl _start
_start:
  mov $60, %eax
  mov $39, %edi
  syscall
.section .note.GNU-stack,"",@progbits
