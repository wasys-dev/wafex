# SPDX-License-Identifier: MIT
.global _start
.section .text
_start:
  # Forward REPNE SCASB finds byte 3 and leaves one element remaining.
  lea scan_bytes(%rip), %rdi
  mov $'X', %al
  mov $4, %rcx
  cld
  repne scasb
  jne fail_forward
  cmp $1, %rcx
  jne fail_forward
  lea scan_bytes+3(%rip), %rax
  cmp %rax, %rdi
  jne fail_forward

  # Reverse REPNE SCASB finds the first byte from the end and decrements RDI.
  lea scan_bytes+3(%rip), %rdi
  mov $'a', %al
  mov $4, %rcx
  std
  repne scasb
  cld
  jne fail_reverse
  test %rcx, %rcx
  jne fail_reverse
  lea scan_bytes-1(%rip), %rax
  cmp %rax, %rdi
  jne fail_reverse

  # With RCX zero the REP instruction must preserve prior arithmetic flags
  # and leave RDI unchanged.
  lea scan_bytes(%rip), %rdi
  mov %rdi, %r8
  xor %eax, %eax
  xor %ecx, %ecx
  cmp $1, %eax                 # CF=1, ZF=0
  repne scasb
  setc %r9b
  setz %r10b
  cmp %r8, %rdi
  jne fail_zero_pointer
  test %rcx, %rcx
  jne fail_zero_rcx
  cmp $1, %r9b
  jne fail_zero_carry
  test %r10b, %r10b
  jne fail_zero_zero

  mov $1, %eax
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

fail_forward:
  mov $21, %edi
  jmp .Lfail
fail_reverse:
  mov $22, %edi
  jmp .Lfail
fail_zero_pointer:
  mov $23, %edi
  jmp .Lfail
fail_zero_rcx:
  mov $24, %edi
  jmp .Lfail
fail_zero_carry:
  mov $25, %edi
  jmp .Lfail
fail_zero_zero:
  mov $26, %edi
.Lfail:
  mov %edi, %r12d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r12d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
scan_bytes:
  .ascii "abXc"
success_message:
  .ascii "SCAS_OK\n"
success_message_end:
failure_message:
  .ascii "SCAS_FAIL\n"
failure_message_end:

.section .note.GNU-stack,"",@progbits
