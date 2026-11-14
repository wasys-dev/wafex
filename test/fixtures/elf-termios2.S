# SPDX-License-Identifier: MIT
# Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-termios2.S \
#   -o /tmp/elf-termios2
# Run only in the isolated Linux/Wasm test VM: this opens and configures its
# own PTY pair and must not be run against the host terminal.

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_ioctl, 16
.equ SYS_openat, 257
.equ SYS_exit, 60
.equ AT_FDCWD, -100
.equ O_RDWR, 2
.equ O_NOCTTY, 0x100
.equ O_CLOEXEC, 0x80000
.equ TCGETS2, 0x802C542A
.equ TCSETS2, 0x402C542B
.equ TCSETSW2, 0x402C542C
.equ TCSETSF2, 0x402C542D
.equ TIOCGPTN, 0x80045430
.equ TIOCSPTLCK, 0x40045431
.equ TIOCGPTLCK, 0x80045439
.equ TIOCGPTPEER, 0x5441
.equ CBAUD, 0x100f
.equ BOTHER, 0x1000
.equ BAUD, 123457

.section .rodata
.Lptmx_path:
  .asciz "/dev/ptmx"
.Lsuccess:
  .ascii "TTY_TERMIOS2_BOTHER_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  mov $-1, %r12                    # master fd
  mov $-1, %r13                    # peer fd
  xor %r15d, %r15d                 # original termios2 saved

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lptmx_path(%rip), %rsi
  mov $(O_RDWR|O_NOCTTY|O_CLOEXEC), %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %rax, %r12

  # Check the new PTY is locked and has an allocated number, then unlock it.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGPTN, %esi
  lea .Lpty_number(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_number

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGPTLCK, %esi
  lea .Lpty_lock(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_lock
  cmpl $1, .Lpty_lock(%rip)
  jne .Lfail_initial_lock

  movl $0, .Lunlock_value(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCSPTLCK, %esi
  lea .Lunlock_value(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_unlock

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGPTLCK, %esi
  lea .Lpty_lock(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_unlocked
  cmpl $0, .Lpty_lock(%rip)
  jne .Lfail_unlocked_value

  # TIOCGPTPEER's third argument is scalar open flags, not a pointer.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGPTPEER, %esi
  mov $(O_RDWR|O_NOCTTY), %edx
  syscall
  test %rax, %rax
  js .Lfail_peer
  mov %rax, %r13

  mov $SYS_ioctl, %eax
  mov %r13d, %edi
  mov $TCGETS2, %esi
  lea .Loriginal(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_original
  movl $1, %r15d

  # Preserve the other termios fields and request a non-standard BOTHER rate.
  lea .Loriginal(%rip), %rsi
  lea .Lrequested(%rip), %rdi
  mov $44, %ecx
  cld
  rep movsb
  andl $~CBAUD, .Lrequested+8(%rip)
  orl $BOTHER, .Lrequested+8(%rip)
  movl $BAUD, .Lrequested+36(%rip)
  movl $BAUD, .Lrequested+40(%rip)

  mov $SYS_ioctl, %eax
  mov %r13d, %edi
  mov $TCSETS2, %esi
  lea .Lrequested(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_set
  call .Lverify_bother
  test %eax, %eax
  jnz .Lfail_verify_set

  mov $SYS_ioctl, %eax
  mov %r13d, %edi
  mov $TCSETSW2, %esi
  lea .Lrequested(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_set_wait
  call .Lverify_bother
  test %eax, %eax
  jnz .Lfail_verify_wait

  mov $SYS_ioctl, %eax
  mov %r13d, %edi
  mov $TCSETSF2, %esi
  lea .Lrequested(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_set_flush
  call .Lverify_bother
  test %eax, %eax
  jnz .Lfail_verify_flush

  # Restore the exact initial settings before closing our private PTY.
  mov $SYS_ioctl, %eax
  mov %r13d, %edi
  mov $TCSETS2, %esi
  lea .Loriginal(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_restore
  xor %r15d, %r15d

  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
  test %rax, %rax
  js .Lfail_close_peer
  mov $-1, %r13

  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  js .Lfail_close_master
  mov $-1, %r12

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write
  xor %edi, %edi
  jmp .Lexit

.Lverify_bother:
  mov $SYS_ioctl, %eax
  mov %r13d, %edi
  mov $TCGETS2, %esi
  lea .Lobserved(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lverify_failed
  mov .Lobserved+8(%rip), %eax
  and $CBAUD, %eax
  cmp $BOTHER, %eax
  jne .Lverify_failed
  cmpl $BAUD, .Lobserved+36(%rip)
  jne .Lverify_failed
  cmpl $BAUD, .Lobserved+40(%rip)
  jne .Lverify_failed
  xor %eax, %eax
  ret
.Lverify_failed:
  mov $1, %eax
  ret

.Lfail_open:          mov $1, %r14d; jmp .Lcleanup
.Lfail_get_number:    mov $2, %r14d; jmp .Lcleanup
.Lfail_get_lock:      mov $3, %r14d; jmp .Lcleanup
.Lfail_initial_lock:  mov $4, %r14d; jmp .Lcleanup
.Lfail_unlock:        mov $5, %r14d; jmp .Lcleanup
.Lfail_get_unlocked:  mov $6, %r14d; jmp .Lcleanup
.Lfail_unlocked_value:mov $7, %r14d; jmp .Lcleanup
.Lfail_peer:          mov $8, %r14d; jmp .Lcleanup
.Lfail_get_original:  mov $9, %r14d; jmp .Lcleanup
.Lfail_set:           mov $10, %r14d; jmp .Lcleanup
.Lfail_verify_set:    mov $11, %r14d; jmp .Lcleanup
.Lfail_set_wait:      mov $12, %r14d; jmp .Lcleanup
.Lfail_verify_wait:   mov $13, %r14d; jmp .Lcleanup
.Lfail_set_flush:     mov $14, %r14d; jmp .Lcleanup
.Lfail_verify_flush:  mov $15, %r14d; jmp .Lcleanup
.Lfail_restore:       mov $16, %r14d; jmp .Lcleanup
.Lfail_close_peer:    mov $17, %r14d; jmp .Lcleanup
.Lfail_close_master:  mov $18, %r14d; jmp .Lcleanup
.Lfail_write:         mov $19, %r14d
.Lcleanup:
  test %r15d, %r15d
  jz .Lcleanup_close_peer
  cmp $-1, %r13
  je .Lcleanup_close_peer
  mov $SYS_ioctl, %eax
  mov %r13d, %edi
  mov $TCSETS2, %esi
  lea .Loriginal(%rip), %rdx
  syscall
.Lcleanup_close_peer:
  cmp $-1, %r13
  je .Lcleanup_close_master
  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
.Lcleanup_close_master:
  cmp $-1, %r12
  je .Lexit_fail
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
.Lexit_fail:
  mov %r14d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.section .bss
.balign 8
.Lpty_number:   .zero 4
.Lpty_lock:     .zero 4
.Lunlock_value: .zero 4
.Loriginal:     .zero 44
.Lrequested:    .zero 44
.Lobserved:     .zero 44
