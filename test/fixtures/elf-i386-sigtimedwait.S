# SPDX-License-Identifier: MIT
# i386 sigtimedwait time32/time64 and compat siginfo layout exercise.

.section .text
.globl _start
.type _start,@function
_start:
  # With no pending signal, both zero-timeout ABIs report -EAGAIN and leave
  # the optional siginfo buffer unchanged.
  movl $177, %eax               # rt_sigtimedwait
  movl $wait_set, %ebx
  movl $info_buffer, %ecx
  movl $timeout32, %edx
  movl $8, %esi
  int $0x80
  cmpl $-11, %eax               # -EAGAIN
  jne .Lfail_time32_empty
  cmpb $0xa5, info_buffer
  jne .Lfail_info_changed
  cmpb $0xa5, info_buffer+127
  jne .Lfail_info_changed

  movl $177, %eax               # sigsetsize must be eight bytes
  movl $wait_set, %ebx
  xorl %ecx, %ecx
  movl $timeout32, %edx
  movl $4, %esi
  int $0x80
  cmpl $-22, %eax               # -EINVAL
  jne .Lfail_sigset_size

  movl $421, %eax               # rt_sigtimedwait_time64
  movl $wait_set, %ebx
  xorl %ecx, %ecx               # info may be null
  movl $timeout64, %edx
  movl $8, %esi
  int $0x80
  cmpl $-11, %eax
  jne .Lfail_time64_empty

  # Block SIGUSR1 through the common rt_sigprocmask implementation.
  movl $175, %eax               # rt_sigprocmask
  xorl %ebx, %ebx               # SIG_BLOCK
  movl $wait_set, %ecx
  movl $old_mask, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_block

  movl $20, %eax                # getpid
  int $0x80
  movl %eax, sender_pid
  movl $24, %eax                # getuid
  int $0x80
  movl %eax, sender_uid

  # Queue one SIGUSR1 and consume it with info == NULL. The helper must not
  # validate or write that optional guest pointer.
  movl $37, %eax                # kill(getpid(), SIGUSR1)
  movl sender_pid, %ebx
  movl $10, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_kill_null

  movl $177, %eax
  movl $wait_set, %ebx
  xorl %ecx, %ecx
  movl $timeout32, %edx
  movl $8, %esi
  int $0x80
  cmpl $10, %eax
  jne .Lfail_wait_null

  # Queue another SI_USER signal and verify the packed i386 siginfo: its
  # union starts at byte 12, so PID/UID must appear at offsets 12 and 16.
  movl $37, %eax
  movl sender_pid, %ebx
  movl $10, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_kill_info

  movl $421, %eax
  movl $wait_set, %ebx
  movl $info_buffer, %ecx
  movl $timeout64, %edx
  movl $8, %esi
  int $0x80
  cmpl $10, %eax
  jne .Lfail_wait_info
  cmpl $10, info_buffer         # si_signo
  jne .Lfail_info_signo
  cmpl $0, info_buffer+4        # si_errno
  jne .Lfail_info_errno
  cmpl $0, info_buffer+8        # SI_USER
  jne .Lfail_info_code
  movl sender_pid, %eax
  cmpl %eax, info_buffer+12     # i386 si_pid
  jne .Lfail_info_pid
  movl sender_uid, %eax
  cmpl %eax, info_buffer+16     # i386 si_uid
  jne .Lfail_info_uid
  cmpl $0, info_buffer+20       # reserved bytes are zeroed
  jne .Lfail_info_padding

  movl $175, %eax               # restore the previous signal mask
  movl $2, %ebx                 # SIG_SETMASK
  movl $old_mask, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_restore

  movl $4, %eax                 # write(1, success, success_len)
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write
  movl $1, %eax                 # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_time32_empty:
  movl $11, %ebx
  jmp .Lexit_failure
.Lfail_info_changed:
  movl $12, %ebx
  jmp .Lexit_failure
.Lfail_sigset_size:
  movl $27, %ebx
  jmp .Lexit_failure
.Lfail_time64_empty:
  movl $13, %ebx
  jmp .Lexit_failure
.Lfail_block:
  movl $14, %ebx
  jmp .Lexit_failure
.Lfail_kill_null:
  movl $15, %ebx
  jmp .Lexit_failure
.Lfail_wait_null:
  movl $16, %ebx
  jmp .Lexit_failure
.Lfail_kill_info:
  movl $17, %ebx
  jmp .Lexit_failure
.Lfail_wait_info:
  movl $18, %ebx
  jmp .Lexit_failure
.Lfail_info_signo:
  movl $19, %ebx
  jmp .Lexit_failure
.Lfail_info_errno:
  movl $20, %ebx
  jmp .Lexit_failure
.Lfail_info_code:
  movl $21, %ebx
  jmp .Lexit_failure
.Lfail_info_pid:
  movl $22, %ebx
  jmp .Lexit_failure
.Lfail_info_uid:
  movl $23, %ebx
  jmp .Lexit_failure
.Lfail_info_padding:
  movl $24, %ebx
  jmp .Lexit_failure
.Lfail_restore:
  movl $25, %ebx
  jmp .Lexit_failure
.Lfail_write:
  movl $26, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .data
.align 8
wait_set:
  .quad 1 << 9                 # SIGUSR1
old_mask:
  .quad 0
timeout32:
  .long 0, 0
timeout64:
  .quad 0, 0
sender_pid:
  .long 0
sender_uid:
  .long 0
info_buffer:
  .fill 128, 1, 0xa5

.section .rodata
success:
  .ascii "RT_SIGTIMEDWAIT32_OK\n"
.set success_len, .-success

.section .note.GNU-stack,"",@progbits
