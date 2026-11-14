// SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .text
_start:
  # Use a RIP-relative address so the fixture has no absolute code pointer.
  lea guest_token(%rip), %rsi
  mov $1, %eax
  mov $1, %edi
  mov $guest_token_length, %edx
  syscall

  mov $60, %eax
  mov $7, %edi
  syscall
.size _start, .-_start

.section .rodata
guest_token:
  .ascii "FEX_WASM_STATIC_PIE_WRITE_OK\n"
.equ guest_token_length, .-guest_token

.section .note.GNU-stack,"",@progbits
