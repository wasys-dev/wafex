# SPDX-License-Identifier: MIT
# i386 legacy sigaction and rt_sigaction wire-format/handler-return exercise.

.section .text
.globl _start
.type _start,@function
_start:
  # Legacy sigaction uses {handler, mask32, flags, restorer}.
  movl $67, %eax                  # sigaction
  movl $10, %ebx                  # SIGUSR1
  movl $legacy_action, %ecx
  movl $legacy_old, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_legacy_install

  # Query and verify the exact old ABI structure conversion.
  movl $67, %eax
  movl $10, %ebx
  xorl %ecx, %ecx
  movl $legacy_query, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_legacy_query
  cmpl $.Llegacy_handler, legacy_query
  jne .Lfail_legacy_handler_field
  cmpl $0x04000000, legacy_query+8
  jne .Lfail_legacy_flags
  cmpl $.Lold_sigreturn, legacy_query+12
  jne .Lfail_legacy_restorer

  # SIG_IGN must remain a disposition and not invoke the guest handler.
  movl $67, %eax
  movl $10, %ebx
  movl $legacy_ignore, %ecx
  movl $legacy_old, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_legacy_ignore_install
  cmpl $.Llegacy_handler, legacy_old
  jne .Lfail_legacy_ignore_old
  movl $20, %eax                  # getpid
  int $0x80
  movl %eax, self_pid
  movl $37, %eax
  movl self_pid, %ebx
  movl $10, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_legacy_ignore_kill
  cmpl $0, legacy_calls
  jne .Lfail_legacy_ignore_called

  # Restore SIG_DFL for SIGUSR1.
  movl $67, %eax
  movl $10, %ebx
  movl $legacy_default, %ecx
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_legacy_restore

  # rt_sigaction uses {handler, flags, restorer, mask64}.
  movl $174, %eax                 # sigsetsize must be exactly eight
  movl $12, %ebx
  movl $rt_action, %ecx
  xorl %edx, %edx
  movl $4, %esi
  int $0x80
  cmpl $-22, %eax
  jne .Lfail_rt_sigset_size

  movl $174, %eax                 # an invalid action pointer is EFAULT
  movl $12, %ebx
  movl $1, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_rt_bad_pointer

  movl $174, %eax                 # rt_sigaction
  movl $12, %ebx                 # SIGUSR2
  movl $rt_action, %ecx
  movl $rt_old, %edx
  movl $8, %esi                  # sigsetsize
  int $0x80
  testl %eax, %eax
  jne .Lfail_rt_install

  movl $37, %eax
  movl self_pid, %ebx
  movl $12, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_rt_kill
  cmpl $1, rt_calls
  jne .Lfail_rt_handler
  cmpl $1, rt_info_arg_seen
  jne .Lfail_rt_siginfo_arg

  # Query the compat 20-byte structure, including the 64-bit signal mask.
  movl $174, %eax
  movl $12, %ebx
  xorl %ecx, %ecx
  movl $rt_query, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_rt_query
  cmpl $.Lrt_handler, rt_query
  jne .Lfail_rt_handler_field
  cmpl $0x04000004, rt_query+4
  jne .Lfail_rt_flags
  cmpl $.Lrt_sigreturn, rt_query+8
  jne .Lfail_rt_restorer
  cmpl $(1 << 13), rt_query+12
  jne .Lfail_rt_mask_low
  cmpl $0, rt_query+16
  jne .Lfail_rt_mask_high

  # act == oldact: input must be captured before the previous action is copied
  # back over the same guest buffer.
  movl $174, %eax
  movl $12, %ebx
  movl $rt_inplace, %ecx
  movl $rt_inplace, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_alias_update
  cmpl $.Lrt_handler, rt_inplace
  jne .Lfail_alias_old_handler
  cmpl $0x04000004, rt_inplace+4
  jne .Lfail_alias_old_flags

  movl $174, %eax
  movl $12, %ebx
  xorl %ecx, %ecx
  movl $rt_query, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_alias_query
  cmpl $.Lrt_handler3, rt_query
  jne .Lfail_alias_new_handler
  cmpl $0x04000004, rt_query+4
  jne .Lfail_alias_new_flags
  cmpl $.Lrt_sigreturn, rt_query+8
  jne .Lfail_alias_new_restorer

  movl $37, %eax
  movl self_pid, %ebx
  movl $12, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_alias_kill
  cmpl $1, rt_handler3_calls
  jne .Lfail_alias_handler

  # Restore SIG_DFL for SIGUSR2.
  movl $174, %eax
  movl $12, %ebx
  movl $rt_default, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_rt_restore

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

.Lfail_legacy_install: movl $11, %ebx; jmp .Lexit_failure
.Lfail_legacy_kill: movl $12, %ebx; jmp .Lexit_failure
.Lfail_legacy_handler: movl $13, %ebx; jmp .Lexit_failure
.Lfail_legacy_query: movl $14, %ebx; jmp .Lexit_failure
.Lfail_legacy_handler_field: movl $15, %ebx; jmp .Lexit_failure
.Lfail_legacy_flags: movl $16, %ebx; jmp .Lexit_failure
.Lfail_legacy_restorer: movl $17, %ebx; jmp .Lexit_failure
.Lfail_legacy_ignore_install: movl $18, %ebx; jmp .Lexit_failure
.Lfail_legacy_ignore_old: movl $19, %ebx; jmp .Lexit_failure
.Lfail_legacy_ignore_kill: movl $20, %ebx; jmp .Lexit_failure
.Lfail_legacy_ignore_called: movl $21, %ebx; jmp .Lexit_failure
.Lfail_legacy_restore: movl $22, %ebx; jmp .Lexit_failure
.Lfail_rt_sigset_size: movl $42, %ebx; jmp .Lexit_failure
.Lfail_rt_bad_pointer: movl $43, %ebx; jmp .Lexit_failure
.Lfail_rt_install: movl $23, %ebx; jmp .Lexit_failure
.Lfail_rt_kill: movl $24, %ebx; jmp .Lexit_failure
.Lfail_rt_handler: movl $25, %ebx; jmp .Lexit_failure
.Lfail_rt_siginfo_arg: movl $26, %ebx; jmp .Lexit_failure
.Lfail_rt_query: movl $27, %ebx; jmp .Lexit_failure
.Lfail_rt_handler_field: movl $28, %ebx; jmp .Lexit_failure
.Lfail_rt_flags: movl $29, %ebx; jmp .Lexit_failure
.Lfail_rt_restorer: movl $30, %ebx; jmp .Lexit_failure
.Lfail_rt_mask_low: movl $31, %ebx; jmp .Lexit_failure
.Lfail_rt_mask_high: movl $32, %ebx; jmp .Lexit_failure
.Lfail_alias_update: movl $33, %ebx; jmp .Lexit_failure
.Lfail_alias_old_handler: movl $34, %ebx; jmp .Lexit_failure
.Lfail_alias_old_flags: movl $35, %ebx; jmp .Lexit_failure
.Lfail_alias_query: movl $36, %ebx; jmp .Lexit_failure
.Lfail_alias_new_handler: movl $37, %ebx; jmp .Lexit_failure
.Lfail_alias_new_flags: movl $44, %ebx; jmp .Lexit_failure
.Lfail_alias_new_restorer: movl $45, %ebx; jmp .Lexit_failure
.Lfail_alias_kill: movl $38, %ebx; jmp .Lexit_failure
.Lfail_alias_handler: movl $39, %ebx; jmp .Lexit_failure
.Lfail_rt_restore: movl $40, %ebx; jmp .Lexit_failure
.Lfail_write: movl $41, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.Lold_sigreturn:
  movl $119, %eax                 # sigreturn
  int $0x80

.Lrt_sigreturn:
  movl $173, %eax                 # rt_sigreturn
  int $0x80

.Llegacy_handler:
  incl legacy_calls
  ret

.Lrt_handler:
  cmpl $12, 4(%esp)
  jne .Lrt_bad_args
  cmpl $0, 8(%esp)
  je .Lrt_bad_args
  movl $1, rt_info_arg_seen
  incl rt_calls
  ret
.Lrt_bad_args:
  movl $1, rt_bad_args
  ret

.Lrt_handler3:
  incl rt_handler3_calls
  ret

.section .data
.align 8
self_pid: .long 0
legacy_calls: .long 0
rt_calls: .long 0
rt_handler3_calls: .long 0
rt_info_arg_seen: .long 0
rt_bad_args: .long 0

legacy_action:
  .long .Llegacy_handler
  .long 0
  .long 0x04000000              # SA_RESTORER
  .long .Lold_sigreturn
legacy_ignore:
  .long 1                        # SIG_IGN
  .long 0
  .long 0
  .long 0
legacy_default:
  .zero 16
legacy_old: .zero 16
legacy_query: .zero 16

rt_action:
  .long .Lrt_handler
  .long 0x04000004              # SA_RESTORER | SA_SIGINFO
  .long .Lrt_sigreturn
  .long (1 << 13)                # mask SIGTERM
  .long 0
rt_inplace:
  .long .Lrt_handler3
  .long 0x04000004              # SA_RESTORER | SA_SIGINFO
  .long .Lrt_sigreturn
  .quad 0
rt_default:
  .zero 20
rt_old: .zero 20
rt_query: .zero 20

.section .rodata
success:
  .ascii "SIGACTION32_OK\n"
.set success_len, .-success

.section .note.GNU-stack,"",@progbits
