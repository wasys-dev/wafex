# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-inotify-watch.S -o /tmp/elf-inotify-watch && /tmp/elf-inotify-watch
.global _start
.section .text
_start:
  # Give this run an exclusive pathname so cleanup never touches another file.
  mov $39, %eax                   # __NR_getpid
  syscall
  mov %eax, %edi
  mov $10, %esi
  lea inotify_path+27(%rip), %r8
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
  lea inotify_path(%rip), %rsi
  mov $0x800c2, %edx              # O_CLOEXEC|O_CREAT|O_EXCL|O_RDWR
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfailed
  mov %eax, %r12d

  mov $294, %eax                  # __NR_inotify_init1
  mov $0x80800, %edi              # IN_CLOEXEC|IN_NONBLOCK
  syscall
  test %rax, %rax
  js .Lcleanup_failed
  mov %eax, %r13d

  mov $254, %eax                  # __NR_inotify_add_watch
  mov %r13d, %edi
  lea inotify_path(%rip), %rsi
  mov $0x2, %edx                  # IN_MODIFY
  syscall
  test %rax, %rax
  js .Lcleanup_watch_failed
  mov %eax, %r14d

  mov $1, %eax                    # __NR_write to the watched file
  mov %r12d, %edi
  lea payload(%rip), %rsi
  mov $4, %edx
  syscall
  cmp $4, %rax
  jne .Lcleanup_watch_failed

  mov $0, %eax                    # __NR_read the owned inotify queue
  mov %r13d, %edi
  lea event_buffer(%rip), %rsi
  mov $128, %edx
  syscall
  cmp $16, %rax                   # one nameless file event
  jne .Lcleanup_watch_failed
  cmp %r14d, event_buffer(%rip)   # watch descriptor
  jne .Lcleanup_watch_failed
  cmpl $0x2, event_buffer+4(%rip) # IN_MODIFY
  jne .Lcleanup_watch_failed
  cmpl $0, event_buffer+12(%rip)  # file watch has no event name
  jne .Lcleanup_watch_failed

  mov $255, %eax                  # __NR_inotify_rm_watch
  mov %r13d, %edi
  mov %r14d, %esi
  syscall
  test %rax, %rax
  js .Lcleanup_watch_failed

  mov $3, %eax                    # close inotify fd
  mov %r13d, %edi
  syscall
  mov $3, %eax                    # close watched file
  mov %r12d, %edi
  syscall
  mov $263, %eax                  # __NR_unlinkat
  mov $-100, %edi
  lea inotify_path(%rip), %rsi
  xor %edx, %edx
  syscall
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  mov $7, %r10d
  jmp .Lwrite_token

.Lcleanup_watch_failed:
  mov $3, %eax
  mov %r13d, %edi
  syscall
.Lcleanup_failed:
  mov $3, %eax
  mov %r12d, %edi
  syscall
  mov $263, %eax
  mov $-100, %edi
  lea inotify_path(%rip), %rsi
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
payload: .ascii "edit"
success_token: .ascii "INOTIFY_WATCH_OK\n"
.set success_token_len, .-success_token
failed_token: .ascii "INOTIFY_WATCH_FAILED\n"
.set failed_token_len, .-failed_token

.section .data
.balign 16
inotify_path:
  .ascii "/tmp/fex-inotify-0000000000\0"

.section .bss
.balign 16
event_buffer:
  .zero 128
