// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-quota-fd.S -o /tmp/elf-quota-fd
.global _start
.type _start,@function

.section .rodata
root_path:
  .asciz "/"
success_token:
  .ascii "QUOTA_FD_OK\n"
.set success_token_len, .-success_token

.section .text
_start:
  cld

  // Keep the opened descriptor valid for the type-validation checks below.
  mov $257, %eax                 // __NR_openat
  mov $-100, %edi                // AT_FDCWD
  lea root_path(%rip), %rsi
  xor %edx, %edx                 // O_RDONLY
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %ebx

  // quotactl_fd checks the descriptor before reading an output buffer.
  mov $443, %eax                 // __NR_quotactl_fd
  mov $-1, %edi
  mov $0x80000400, %esi          // QCMD(Q_GETFMT, USRQUOTA)
  xor %edx, %edx
  mov $-1, %r10
  syscall
  cmp $-9, %rax                  // -EBADF
  jne .Lfail_getfmt_fd_order

  // A valid descriptor is followed by the quota-type check before copyout.
  mov $443, %eax
  mov %ebx, %edi
  mov $0x80000403, %esi          // invalid type 3
  xor %edx, %edx
  mov $-1, %r10
  syscall
  cmp $-22, %rax                 // -EINVAL
  jne .Lfail_getfmt_type_order

  // Input commands use the same fd/type ordering when the guest buffer is
  // inaccessible. The kernel must encounter EFAULT only after those checks.
  mov $443, %eax
  mov $-1, %edi
  mov $0x80000600, %esi          // QCMD(Q_SETINFO, USRQUOTA)
  xor %edx, %edx
  mov $-1, %r10
  syscall
  cmp $-9, %rax
  jne .Lfail_setinfo_fd_order

  mov $443, %eax
  mov %ebx, %edi
  mov $0x80000603, %esi          // QCMD(Q_SETINFO, invalid type 3)
  xor %edx, %edx
  mov $-1, %r10
  syscall
  cmp $-22, %rax
  jne .Lfail_setinfo_type_order

  mov %ebx, %edi
  mov $3, %eax                   // __NR_close
  syscall

  mov $1, %eax                   // __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  syscall
  cmp $success_token_len, %rax
  jne .Lfail_write

  mov $60, %eax                  // __NR_exit
  mov $7, %edi
  syscall

.Lfail_open:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_getfmt_fd_order:
  mov $2, %edi
  jmp .Lclose_and_fail
.Lfail_getfmt_type_order:
  mov $3, %edi
  jmp .Lclose_and_fail
.Lfail_setinfo_fd_order:
  mov $4, %edi
  jmp .Lclose_and_fail
.Lfail_setinfo_type_order:
  mov $5, %edi
  jmp .Lclose_and_fail
.Lfail_write:
  mov $6, %edi
.Lclose_and_fail:
  mov %edi, %r12d
  mov %ebx, %edi
  mov $3, %eax
  syscall
  mov %r12d, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
