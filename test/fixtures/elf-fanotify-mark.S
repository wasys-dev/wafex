# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-fanotify-mark.S -o /tmp/elf-fanotify-mark && /tmp/elf-fanotify-mark
.global _start
.section .text
_start:
  # Use a per-process file under /tmp; no mount-wide or global marks are made.
  mov $39, %eax                   # __NR_getpid
  syscall
  mov %eax, %edi
  mov $10, %esi
  lea fanotify_path+27(%rip), %r8
  mov $10, %ecx
.Lformat_pid:
  mov %edi, %eax
  xor %edx, %edx
  div %esi
  add $'0', %dl
  mov %dl, (%r8)
  mov %eax, %edi
  dec %r8
  loop .Lformat_pid

  mov $257, %eax                  # __NR_openat
  mov $-100, %edi                 # AT_FDCWD
  lea fanotify_path(%rip), %rsi
  mov $0x800c2, %edx              # O_CLOEXEC|O_CREAT|O_EXCL|O_RDWR
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfailed
  mov %eax, %r12d

  mov $300, %eax                  # __NR_fanotify_init
  xor %edi, %edi                  # FAN_CLASS_NOTIF
  mov $0x80000, %esi              # O_CLOEXEC for event fds
  syscall
  test %rax, %rax
  js .Linit_error
  mov %eax, %r13d

  # FAN_MARK_ADD|FAN_MARK_INODE, FAN_OPEN, on our own absolute pathname.
  mov $301, %eax                  # __NR_fanotify_mark
  mov %r13d, %edi
  mov $1, %esi                    # FAN_MARK_ADD
  mov $0x20, %edx                 # FAN_OPEN
  mov $-100, %r10d                # AT_FDCWD
  lea fanotify_path(%rip), %r8
  syscall
  test %rax, %rax
  js .Lmark_error

  # Remove the inode mark before closing the group and temporary file.
  mov $301, %eax
  mov %r13d, %edi
  mov $2, %esi                    # FAN_MARK_REMOVE
  mov $0x20, %edx                 # FAN_OPEN
  mov $-100, %r10d
  lea fanotify_path(%rip), %r8
  syscall
  test %rax, %rax
  js .Lmark_error

  mov $3, %eax                    # close fanotify group
  mov %r13d, %edi
  syscall
  mov $3, %eax                    # close temporary file
  mov %r12d, %edi
  syscall
  mov $ unlinkat_nr, %eax
  mov $-100, %edi
  lea fanotify_path(%rip), %rsi
  xor %edx, %edx                  # flags = 0
  syscall
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  mov $7, %r10d                   # success exit code used below
  jmp .Lwrite_token

.Lmark_error:
  mov %eax, %ebx
  mov $3, %eax
  mov %r13d, %edi
  syscall
  mov %ebx, %eax
  cmp $-1, %eax                   # EPERM
  je .Lunprivileged
  cmp $-13, %eax                  # EACCES
  je .Lunprivileged
  jmp .Lcleanup_failed

.Linit_error:
  cmp $-1, %eax                   # EPERM
  je .Lcleanup_unprivileged
  cmp $-13, %eax                  # EACCES
  je .Lcleanup_unprivileged
  jmp .Lcleanup_failed

.Lunprivileged:
  mov $3, %eax
  mov %r12d, %edi
  syscall
  mov $unlinkat_nr, %eax
  mov $-100, %edi
  lea fanotify_path(%rip), %rsi
  xor %edx, %edx
  syscall
  lea unprivileged_token(%rip), %rsi
  mov $unprivileged_token_len, %edx
  mov $77, %r10d
  jmp .Lwrite_token

.Lcleanup_unprivileged:
  mov $3, %eax
  mov %r12d, %edi
  syscall
  mov $unlinkat_nr, %eax
  mov $-100, %edi
  lea fanotify_path(%rip), %rsi
  xor %edx, %edx
  syscall
  lea unprivileged_token(%rip), %rsi
  mov $unprivileged_token_len, %edx
  mov $77, %r10d
  jmp .Lwrite_token

.Lcleanup_failed:
  mov $3, %eax
  mov %r12d, %edi
  syscall
  mov $unlinkat_nr, %eax
  mov $-100, %edi
  lea fanotify_path(%rip), %rsi
  xor %edx, %edx
  syscall
.Lfailed:
  lea failed_token(%rip), %rsi
  mov $failed_token_len, %edx
  mov $1, %r10d
.Lwrite_token:
  mov $1, %eax                    # __NR_write
  mov $1, %edi                    # stdout
  syscall
  mov $60, %eax                   # __NR_exit
  mov %r10d, %edi
  syscall

.section .rodata
success_token: .ascii "FANOTIFY_MARK_OK\n"
.set success_token_len, .-success_token
unprivileged_token: .ascii "FANOTIFY_UNPRIVILEGED\n"
.set unprivileged_token_len, .-unprivileged_token
failed_token: .ascii "FANOTIFY_MARK_FAILED\n"
.set failed_token_len, .-failed_token

.section .data
.balign 16
fanotify_path:
  .ascii "/tmp/fex-fanotify-0000000000\0"

.equ unlinkat_nr, 263             # __NR_unlinkat
