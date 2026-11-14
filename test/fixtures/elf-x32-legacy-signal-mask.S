# SPDX-License-Identifier: MIT
# Exercises the legacy i386 signal-mask syscalls and their 32-bit wire layout.
# Build with: clang-18 -m32 -nostdlib -static -Wl,-m,elf_i386 -Wl,-e,_start \
#   test/fixtures/elf-x32-legacy-signal-mask.S -o /tmp/elf-x32-legacy-signal-mask

.section .text
.global _start
.type _start,@function
_start:
  # Install a minimal SA_RESTORER handler for SIGUSR1.
  mov $174, %eax                    # rt_sigaction
  mov $10, %ebx
  mov $action, %ecx
  xor %edx, %edx
  mov $8, %esi
  int $0x80
  test %eax, %eax
  js fail_action

  mov $68, %eax                     # sgetmask
  int $0x80
  mov %eax, original_mask

  mov $69, %eax                     # ssetmask(SIGUSR1)
  mov $0x200, %ebx
  int $0x80
  test %eax, %eax
  js fail_setmask
  cmp original_mask, %eax
  jne fail_setmask_old
  mov $68, %eax                     # sgetmask confirms the update
  int $0x80
  cmp $0x200, %eax
  jne fail_getmask

  mov $20, %eax                     # getpid
  int $0x80
  mov %eax, %ebx
  mov $37, %eax                     # kill(getpid(), SIGUSR1)
  mov $10, %ecx
  int $0x80
  test %eax, %eax
  js fail_kill

  mov $73, %eax                     # sigpending: only four bytes are writable
  mov $pending_and_canary, %ebx
  int $0x80
  test %eax, %eax
  js fail_pending
  cmpl $0x200, pending_and_canary
  jne fail_pending_bits
  cmpl $0x12345678, pending_and_canary+4
  jne fail_pending_width

  mov $72, %eax                     # sigsuspend(0), deliver pending SIGUSR1
  xor %ebx, %ebx
  int $0x80
  cmp $-4, %eax                     # -EINTR
  jne fail_suspend
  cmpl $1, handler_count
  jne fail_handler

  mov $68, %eax                     # sigsuspend restored the blocked mask
  int $0x80
  cmp $0x200, %eax
  jne fail_restore

  # Legacy syscall 126 has 32-bit set/oldset pointers and no size argument.
  # Input/output aliasing must snapshot the input first, and oldset may write
  # only four bytes (the following canary belongs to the caller).
  movl $0, legacy_mask_and_canary
  movl $0x89abcdef, legacy_mask_and_canary+4
  mov $126, %eax                    # sigprocmask(SIG_SETMASK, &word, &word)
  mov $2, %ebx
  mov $legacy_mask_and_canary, %ecx
  mov $legacy_mask_and_canary, %edx
  int $0x80
  test %eax, %eax
  js fail_legacy_mask
  cmpl $0x200, legacy_mask_and_canary
  jne fail_legacy_oldset
  cmpl $0x89abcdef, legacy_mask_and_canary+4
  jne fail_legacy_width
  mov $68, %eax
  int $0x80
  test %eax, %eax
  jne fail_legacy_newset

  mov $4, %eax                      # write success token
  mov $1, %ebx
  mov $success_token, %ecx
  mov $(success_token_end-success_token), %edx
  int $0x80
  cmp $(success_token_end-success_token), %eax
  jne fail_token
  mov $1, %eax                      # exit(7), the FEX fixture success status
  mov $7, %ebx
  int $0x80

fail_action:          mov $31, %ebx; jmp fail
fail_setmask:         mov $32, %ebx; jmp fail
fail_getmask:         mov $33, %ebx; jmp fail
fail_kill:            mov $34, %ebx; jmp fail
fail_pending:         mov $35, %ebx; jmp fail
fail_pending_bits:    mov $36, %ebx; jmp fail
fail_pending_width:   mov $37, %ebx; jmp fail
fail_suspend:         mov $38, %ebx; jmp fail
fail_handler:         mov $39, %ebx; jmp fail
fail_restore:         mov $40, %ebx; jmp fail
fail_legacy_mask:     mov $41, %ebx; jmp fail
fail_legacy_oldset:   mov $42, %ebx; jmp fail
fail_legacy_width:    mov $43, %ebx; jmp fail
fail_legacy_newset:   mov $44, %ebx; jmp fail
fail_token:           mov $45, %ebx; jmp fail
fail_setmask_old:     mov $46, %ebx
fail:
  mov $1, %eax
  int $0x80

signal_handler:
  incl handler_count
  ret

signal_restorer:
  mov $173, %eax                    # rt_sigreturn
  int $0x80

.section .rodata
success_token:
  .ascii "X32_LEGACY_SIGNAL_MASK_OK\n"
success_token_end:

.section .data
.align 4
action:
  .long signal_handler
  .long 0x04000004                  # SA_RESTORER | SA_SIGINFO
  .long signal_restorer
  .long 0, 0                        # sigset_t, 8 bytes for rt_sigaction
original_mask:
  .long 0
.align 8
pending_and_canary:
  .long 0xcccccccc
  .long 0x12345678
legacy_mask_and_canary:
  .long 0
  .long 0x89abcdef

.section .bss
.align 4
handler_count:
  .long 0
