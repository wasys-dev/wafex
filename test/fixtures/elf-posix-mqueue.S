// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-posix-mqueue.S -o /tmp/elf-posix-mqueue && /tmp/elf-posix-mqueue
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_getpid, 39
.equ SYS_write, 1
.equ SYS_mq_open, 240
.equ SYS_mq_unlink, 241
.equ SYS_mq_timedsend, 242
.equ SYS_mq_timedreceive, 243
.equ SYS_exit, 60

.equ O_RDWR, 2
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ QUEUE_PREFIX_LEN, 12

.section .text
_start:
  # Use a pid-suffixed queue name so repeated or concurrent fixture runs do not
  # collide. Raw mq_open receives the name form expected by the syscall ABI.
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

  # Remove any stale name left by an interrupted run; ENOENT is expected.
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

  # Send a message with a non-default priority and an already-expired absolute
  # timeout. The queue has room, so Linux must complete without waiting.
  mov $SYS_mq_timedsend, %eax
  mov queue_fd(%rip), %edi
  lea message(%rip), %rsi
  mov $(message_end-message), %edx
  mov $42, %r10d
  lea timeout_zero(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_send

  mov $SYS_mq_timedreceive, %eax
  mov queue_fd(%rip), %edi
  lea receive_buffer(%rip), %rsi
  mov $64, %edx
  lea receive_priority(%rip), %r10
  lea timeout_zero(%rip), %r8
  syscall
  cmp $(message_end-message), %rax
  jne .Lfail_receive
  cmpl $42, receive_priority(%rip)
  jne .Lfail_priority
  cld
  lea message(%rip), %rsi
  lea receive_buffer(%rip), %rdi
  mov $(message_end-message), %ecx
  repe cmpsb
  jne .Lfail_payload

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
  xor %edi, %edi
  jmp .Lexit

.Lfail_open:    mov $1, %r12d; jmp .Lcleanup
.Lfail_send:    mov $2, %r12d; jmp .Lcleanup
.Lfail_receive: mov $3, %r12d; jmp .Lcleanup
.Lfail_priority:mov $4, %r12d; jmp .Lcleanup
.Lfail_payload: mov $5, %r12d; jmp .Lcleanup
.Lfail_close:   mov $6, %r12d; jmp .Lcleanup
.Lfail_unlink:  mov $7, %r12d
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
  .ascii "fex-wasm-mq-"
queue_prefix_end:
message:
  .ascii "wasm-mqueue"
message_end:
success:
  .ascii "posix mqueue: open, timed send/receive, priority and cleanup pass\n"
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
timeout_zero:
  .quad 0, 0
receive_priority:
  .long 0
receive_buffer:
  .zero 64

.section .note.GNU-stack,"",@progbits
