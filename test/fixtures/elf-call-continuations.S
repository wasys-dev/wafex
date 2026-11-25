# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  xor %ebx, %ebx
  .rept 60
  call .Ladd
  .endr
  cmp $60, %ebx
  jne .Lfail
  mov $1, %eax
  mov $1, %edi
  lea msg(%rip), %rsi
  mov $(msg_end-msg), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit
.Lfail:
  mov $12, %edi
.Lexit:
  mov $60, %eax
  syscall
.Ladd:
  inc %ebx
  ret
.section .rodata
msg:
  .ascii "MULTIENTRY_CALL_CONTINUATIONS_OK\n"
msg_end:
.section .note.GNU-stack,"",@progbits
