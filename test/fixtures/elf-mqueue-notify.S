// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-mqueue-notify.S -o /tmp/elf-mqueue-notify && /tmp/elf-mqueue-notify
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_getpid, 39
.equ SYS_write, 1
.equ SYS_rt_sigprocmask, 14
.equ SYS_mq_open, 240
.equ SYS_mq_unlink, 241
.equ SYS_mq_timedsend, 242
.equ SYS_mq_notify, 244
.equ SYS_rt_sigtimedwait, 128
.equ SYS_exit, 60

.equ O_RDWR, 2
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ SIGUSR1, 10
.equ SIGEV_SIGNAL, 0
.equ SIGEV_THREAD, 2
.equ SI_MESGQ, -3
.equ QUEUE_PREFIX_LEN, 12

.section .text
_start:
  # Give each run a unique POSIX message queue name.
  mov $SYS_getpid, %eax
  syscall
  lea pid_digits_end-1(%rip), %rdi
  movb $0, (%rdi)
  mov $10, %r8d
.Lpid_to_ascii:
  dec %rdi
  xor %edx, %edx
  div %r8
  addb $'0', %dl
  movb %dl, (%rdi)
  test %rax, %rax
  jnz .Lpid_to_ascii
  mov %rdi, %r12

  lea queue_prefix(%rip), %rsi
  lea queue_name(%rip), %rdi
  mov $QUEUE_PREFIX_LEN, %ecx
  rep movsb
  mov %r12, %rsi
  lea queue_name+QUEUE_PREFIX_LEN(%rip), %rdi
.Lcopy_pid:
  lodsb
  stosb
  test %al, %al
  jnz .Lcopy_pid

  # Remove a stale name if a prior run was interrupted.
  mov $SYS_mq_unlink, %eax
  lea queue_name(%rip), %rdi
  syscall

  mov $SYS_mq_open, %eax
  lea queue_name(%rip), %rdi
  mov $(O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC), %esi
  mov $0600, %edx
  lea queue_attr(%rip), %r10
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, queue_fd(%rip)

  # Exercise the kernel's SIGEV_THREAD validation order without starting a
  # callback: the 32-byte cookie is copied before the netlink fd is looked up.
  movq $1, thread_event(%rip)
  movl $-1, thread_event+8(%rip)
  movl $SIGEV_THREAD, thread_event+12(%rip)
  mov $SYS_mq_notify, %eax
  mov queue_fd(%rip), %edi
  lea thread_event(%rip), %rsi
  syscall
  cmp $-14, %rax
  jne .Lfail_thread_cookie_fault

  lea thread_cookie(%rip), %rax
  mov %rax, thread_event(%rip)
  mov $SYS_mq_notify, %eax
  mov queue_fd(%rip), %edi
  lea thread_event(%rip), %rsi
  syscall
  cmp $-9, %rax
  jne .Lfail_thread_netlink_fd

  # Block SIGUSR1 before registering and sending. This makes the delivery
  # observable through rt_sigtimedwait without a process signal handler.
  movq $(1 << (SIGUSR1 - 1)), signal_set(%rip)
  mov $SYS_rt_sigprocmask, %eax
  xor %edi, %edi
  lea signal_set(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_block_signal

  movabs $0x1122334455667788, %rax
  mov %rax, signal_event(%rip)
  movl $SIGUSR1, signal_event+8(%rip)
  movl $SIGEV_SIGNAL, signal_event+12(%rip)
  mov $SYS_mq_notify, %eax
  mov queue_fd(%rip), %edi
  lea signal_event(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_register

  mov $SYS_mq_timedsend, %eax
  mov queue_fd(%rip), %edi
  lea message(%rip), %rsi
  mov $(message_end-message), %edx
  xor %r10d, %r10d
  lea timeout_zero(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_send

  mov $SYS_rt_sigtimedwait, %eax
  lea signal_set(%rip), %rdi
  lea signal_info(%rip), %rsi
  lea timeout_zero(%rip), %rdx
  mov $8, %r10d
  syscall
  cmp $SIGUSR1, %rax
  jne .Lfail_wait
  cmpl $SI_MESGQ, signal_info+8(%rip)
  jne .Lfail_signal_code
  movabs $0x1122334455667788, %rax
  cmp %rax, signal_info+24(%rip)
  jne .Lfail_signal_value

  # The notification is one-shot. Unregistering after delivery is still a
  # valid no-op for this queue and exercises NULL event handling.
  mov $SYS_mq_notify, %eax
  mov queue_fd(%rip), %edi
  xor %esi, %esi
  syscall
  test %rax, %rax
  jne .Lfail_unregister

  mov $SYS_close, %eax
  mov queue_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  movl $-1, queue_fd(%rip)

  mov $SYS_mq_unlink, %eax
  lea queue_name(%rip), %rdi
  syscall
  test %rax, %rax
  jne .Lfail_unlink

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_open:                 mov $1, %r12d; jmp .Lcleanup
.Lfail_thread_cookie_fault: mov $2, %r12d; jmp .Lcleanup
.Lfail_thread_netlink_fd:   mov $3, %r12d; jmp .Lcleanup
.Lfail_block_signal:        mov $4, %r12d; jmp .Lcleanup
.Lfail_register:            mov $5, %r12d; jmp .Lcleanup
.Lfail_send:                mov $6, %r12d; jmp .Lcleanup
.Lfail_wait:                mov $8, %r12d; jmp .Lcleanup
.Lfail_signal_code:         mov $9, %r12d; jmp .Lcleanup
.Lfail_signal_value:        mov $10, %r12d; jmp .Lcleanup
.Lfail_unregister:          mov $11, %r12d; jmp .Lcleanup
.Lfail_close:               mov $12, %r12d; jmp .Lcleanup
.Lfail_unlink:              mov $13, %r12d
.Lcleanup:
  mov queue_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_unlink
  mov $SYS_close, %eax
  syscall
.Lcleanup_unlink:
  mov $SYS_mq_unlink, %eax
  lea queue_name(%rip), %rdi
  syscall
  mov %r12d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
queue_prefix:
  .ascii "fex-mq-note-"
message:
  .ascii "notify"
message_end:
success:
  .ascii "mq notify: SI_MESGQ payload and cookie order pass\n"
success_end:

.section .data
.balign 8
queue_fd:
  .long -1
  .long 0
queue_name:
  .zero 32
pid_digits:
  .zero 16
pid_digits_end:
queue_attr:
  .quad 0, 2, 64, 0, 0, 0, 0, 0
signal_set:
  .quad 0
timeout_zero:
  .quad 0, 0
signal_info:
  .zero 128
thread_cookie:
  .byte 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48
  .byte 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x50
  .byte 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58
  .byte 0x59, 0x5a, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66
signal_event:
  .quad 0
  .long 0
  .long 0
  .zero 48
thread_event:
  .quad 0
  .long 0
  .long 0
  .zero 48

.section .note.GNU-stack,"",@progbits
