# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-terminal-settings.S -o /tmp/elf-terminal-settings && /tmp/elf-terminal-settings
.global _start
.section .text
_start:
  # Allocate and use only our own PTY master; close releases the pair.
  mov $257, %eax                  # __NR_openat
  mov $-100, %edi                 # AT_FDCWD
  lea ptmx_path(%rip), %rsi
  mov $0x80102, %edx              # O_CLOEXEC|O_NOCTTY|O_RDWR
  xor %r10d, %r10d                # mode = 0
  syscall
  test %rax, %rax
  js .Lfailed
  mov %eax, %r12d

  # Save the exact 36-byte x86 kernel termios image.
  mov $16, %eax                   # __NR_ioctl
  mov %r12d, %edi
  mov $0x5401, %esi               # TCGETS
  lea original_termios(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lclose_failed

  # Each setter receives the saved wire image, and each GET verifies it.
  mov $16, %eax
  mov %r12d, %edi
  mov $0x5402, %esi               # TCSETS
  lea original_termios(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lclose_failed
  call .Lget_and_compare
  test %eax, %eax
  jnz .Lclose_failed

  mov $16, %eax
  mov %r12d, %edi
  mov $0x5403, %esi               # TCSETSW
  lea original_termios(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lclose_failed
  call .Lget_and_compare
  test %eax, %eax
  jnz .Lclose_failed

  mov $16, %eax
  mov %r12d, %edi
  mov $0x5404, %esi               # TCSETSF
  lea original_termios(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lclose_failed
  call .Lget_and_compare
  test %eax, %eax
  jnz .Lclose_failed

  mov $3, %eax                    # close the owned PTY master
  mov %r12d, %edi
  syscall
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  mov $7, %r10d
  jmp .Lwrite_token

.Lget_and_compare:
  mov $16, %eax
  mov %r12d, %edi
  mov $0x5401, %esi               # TCGETS
  lea observed_termios(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lcompare_failed
  lea original_termios(%rip), %rsi
  lea observed_termios(%rip), %rdi
  mov $36, %ecx                   # x86 kernel struct termios wire size
  cld
  repe cmpsb
  jne .Lcompare_failed
  xor %eax, %eax
  ret
.Lcompare_failed:
  mov $1, %eax
  ret

.Lclose_failed:
  mov $3, %eax
  mov %r12d, %edi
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
ptmx_path: .asciz "/dev/ptmx"
success_token: .ascii "TTY_TERMIOS_OK\n"
.set success_token_len, .-success_token
failed_token: .ascii "TTY_TERMIOS_FAILED\n"
.set failed_token_len, .-failed_token

.section .bss
.balign 16
original_termios: .zero 36
observed_termios: .zero 36
