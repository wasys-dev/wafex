# SPDX-License-Identifier: MIT
# i386 legacy sigpending writes a 32-bit mask through the owned Wasm copyout path.

.section .text
.globl _start
.type _start,@function
_start:
  # Block SIGUSR1 with the i386 real-time mask API.
  movl $175, %eax                # rt_sigprocmask
  xorl %ebx, %ebx                # SIG_BLOCK
  movl $blocked_set, %ecx
  xorl %edx, %edx                # oldset = NULL
  movl $8, %esi                  # sigsetsize
  int $0x80
  testl %eax, %eax
  jne .Lfail_block

  # Queue SIGUSR1 to this exact host thread while it is blocked.
  movl $20, %eax                 # getpid
  int $0x80
  movl %eax, %ebx
  movl $224, %eax                # gettid
  int $0x80
  movl %eax, %ecx
  movl $10, %edx                 # SIGUSR1
  movl $270, %eax                # tgkill
  int $0x80
  testl %eax, %eax
  jne .Lfail_queue

  # Legacy sigpending returns only the lower 32 signals.
  movl $73, %eax                 # sigpending
  movl $pending_mask, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_pending
  testl $(1 << 9), pending_mask  # SIGUSR1 is signal 10
  jz .Lfail_missing_signal

  # Allocate a genuine guest PROT_NONE page for the copyout failure check.
  movl $192, %eax                # mmap2
  xorl %ebx, %ebx                # address = NULL
  movl $4096, %ecx               # length
  xorl %edx, %edx                # PROT_NONE
  movl $0x22, %esi               # MAP_PRIVATE | MAP_ANONYMOUS
  movl $-1, %edi                 # fd = -1
  xorl %ebp, %ebp                # page offset = 0
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail_mmap
  movl %eax, inaccessible_page

  movl $73, %eax                 # sigpending to PROT_NONE must fault
  movl inaccessible_page, %ebx
  int $0x80
  cmpl $-14, %eax                # -EFAULT
  jne .Lfail_bad_output

  # The failed output copy must leave the pending signal untouched.
  movl $73, %eax
  movl $pending_after_fault, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_pending_after_fault
  testl $(1 << 9), pending_after_fault
  jz .Lfail_signal_consumed

  movl $4, %eax                  # write
  movl $1, %ebx                  # stdout
  movl $success_message, %ecx
  movl $success_message_end-success_message, %edx
  int $0x80
  cmpl $success_message_end-success_message, %eax
  jne .Lfail_write
  movl $1, %eax                  # exit
  movl $7, %ebx
  int $0x80

.Lfail_block:
  movl $21, %ebx
  jmp .Lexit_failure
.Lfail_queue:
  movl $22, %ebx
  jmp .Lexit_failure
.Lfail_pending:
  movl $23, %ebx
  jmp .Lexit_failure
.Lfail_missing_signal:
  movl $24, %ebx
  jmp .Lexit_failure
.Lfail_mmap:
  movl $25, %ebx
  jmp .Lexit_failure
.Lfail_bad_output:
  movl $26, %ebx
  jmp .Lexit_failure
.Lfail_pending_after_fault:
  movl $27, %ebx
  jmp .Lexit_failure
.Lfail_signal_consumed:
  movl $28, %ebx
  jmp .Lexit_failure
.Lfail_write:
  movl $29, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .rodata
success_message:
  .ascii "SIGPENDING32_OK\n"
success_message_end:

.section .data
.align 8
blocked_set:
  .long (1 << 9)
  .long 0
pending_mask:
  .long 0
pending_after_fault:
  .long 0
inaccessible_page:
  .long 0
