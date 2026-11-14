# SPDX-License-Identifier: MIT
# i386 times(2) compat_tms output layout and NULL/error behavior.

.section .text
.globl _start
.type _start,@function
_start:
  # Consume some actual CPU time before sampling the kernel counters.
  movl $50000000, %ecx
.Lburn_cpu:
  decl %ecx
  jne .Lburn_cpu

  # Linux i386 SYS_times writes four signed 32-bit tms fields.
  movl $43, %eax                  # times
  movl $tms_buffer, %ebx
  int $0x80
  cmpl $-14, %eax                 # a valid output must not fault
  je .Lfail_valid

  # All four tms words must have been copied, while the bytes after the
  # 16-byte compat_tms must remain untouched.
  cmpl $0xa5a5a5a5, tms_buffer
  je .Lfail_user_time
  cmpl $0xa5a5a5a5, tms_buffer+4
  je .Lfail_system_time
  cmpl $0xa5a5a5a5, tms_buffer+8
  je .Lfail_child_user_time
  cmpl $0xa5a5a5a5, tms_buffer+12
  je .Lfail_child_system_time
  cmpl $0xa5a5a5a5, tms_buffer+16
  jne .Lfail_tail_changed
  cmpl $0xa5a5a5a5, tms_buffer+20
  jne .Lfail_tail_changed

  # A null tms pointer is permitted and still returns the elapsed tick count.
  movl $43, %eax
  xorl %ebx, %ebx
  int $0x80
  cmpl $-14, %eax
  je .Lfail_null

  # An invalid non-null output pointer reports EFAULT.
  movl $43, %eax
  movl $1, %ebx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_bad_pointer

  movl $4, %eax                   # write success token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write
  movl $1, %eax                   # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_valid: movl $11, %ebx; jmp .Lexit_failure
.Lfail_user_time: movl $12, %ebx; jmp .Lexit_failure
.Lfail_system_time: movl $13, %ebx; jmp .Lexit_failure
.Lfail_child_user_time: movl $14, %ebx; jmp .Lexit_failure
.Lfail_child_system_time: movl $15, %ebx; jmp .Lexit_failure
.Lfail_tail_changed: movl $16, %ebx; jmp .Lexit_failure
.Lfail_null: movl $17, %ebx; jmp .Lexit_failure
.Lfail_bad_pointer: movl $18, %ebx; jmp .Lexit_failure
.Lfail_write: movl $19, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .data
.align 8
tms_buffer:
  .fill 24, 1, 0xa5

.section .rodata
success:
  .ascii "TIMES32_OK\n"
.set success_len, .-success

.section .note.GNU-stack,"",@progbits
