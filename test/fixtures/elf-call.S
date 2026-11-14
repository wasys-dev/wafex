# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  call print_message
  xor %edi, %edi
  mov $60, %eax
  syscall
print_message:
  mov $1, %edi
  lea message(%rip), %rsi
  mov $(message_end-message), %edx
  mov $1, %eax
  syscall
  ret
.section .rodata
message:
  .ascii "FEX on Wasm\n"
message_end:
.section .note.GNU-stack,"",@progbits
