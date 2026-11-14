// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-signal-control.S -o /tmp/elf-signal-control
.global _start
.type _start,@function

.section .data
.balign 8
ignore_action:
  .quad 1                      // SIG_IGN
  .quad 0                      // flags
  .quad 0                      // restorer
  .quad (1 << 8) | (1 << 18)  // SIGKILL and SIGSTOP must be removed
default_action:
  .zero 32
query_action:
  .zero 32

.section .rodata
pass_token:
  .ascii "RT_SIGACTION_COPY_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // Query the current guest action.
  mov $10, %edi                // SIGUSR1
  xor %esi, %esi
  lea query_action(%rip), %rdx
  mov $8, %r10d
  mov $13, %eax                // __NR_rt_sigaction
  syscall
  test %rax, %rax
  jne .Lfail_query

  // Exercise act == oldact. The input must be snapshotted before oldaction
  // copyout overwrites the same record.
  mov $10, %edi
  lea ignore_action(%rip), %rsi
  lea ignore_action(%rip), %rdx
  mov $8, %r10d
  mov $13, %eax
  syscall
  test %rax, %rax
  jne .Lfail_alias

  // SIG_IGN must have been installed, and the unmaskable signals removed from
  // its sa_mask despite their presence in the input record.
  mov $10, %edi
  xor %esi, %esi
  lea query_action(%rip), %rdx
  mov $8, %r10d
  mov $13, %eax
  syscall
  test %rax, %rax
  jne .Lfail_query_ignore
  cmpq $1, query_action(%rip)
  jne .Lfail_handler
  cmpq $0, query_action+24(%rip)
  jne .Lfail_mask

  // Install SIG_DFL with an invalid oldaction destination. Linux returns
  // -EFAULT after installing the new action; the operation is not rolled back.
  mov $10, %edi
  lea default_action(%rip), %rsi
  movabs $-1, %rdx
  mov $8, %r10d
  mov $13, %eax
  syscall
  cmp $-14, %rax
  jne .Lfail_oldcopy

  mov $10, %edi
  xor %esi, %esi
  lea query_action(%rip), %rdx
  mov $8, %r10d
  mov $13, %eax
  syscall
  test %rax, %rax
  jne .Lfail_query_default
  cmpq $0, query_action(%rip)
  jne .Lfail_default

  mov $1, %eax
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %rax
  jne .Lfail_write

  mov $60, %eax
  mov $7, %edi
  syscall

.Lfail_query:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_alias:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_query_ignore:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_handler:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_mask:
  mov $5, %edi
  jmp .Lexit_failure
.Lfail_oldcopy:
  mov $6, %edi
  jmp .Lexit_failure
.Lfail_query_default:
  mov $7, %edi
  jmp .Lexit_failure
.Lfail_default:
  mov $8, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $9, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
