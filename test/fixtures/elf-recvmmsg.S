// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-recvmmsg.S -o /tmp/elf-recvmmsg && /tmp/elf-recvmmsg
.global _start
.type _start,@function

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_socketpair, 53
.equ SYS_recvmmsg, 299
.equ SYS_exit, 60
.equ AF_UNIX, 1
.equ SOCK_DGRAM, 2
.equ MSG_WAITFORONE, 0x10000

.section .text
_start:
  mov $SYS_socketpair, %eax
  mov $AF_UNIX, %edi
  mov $SOCK_DGRAM, %esi
  xor %edx, %edx
  lea socket_fds(%rip), %r10
  syscall
  test %rax, %rax
  js .Lfail_socketpair

  lea iov_first(%rip), %rax
  mov %rax, messages+16(%rip)
  lea iov_second(%rip), %rax
  mov %rax, messages+80(%rip)
  lea buffer_first(%rip), %rax
  mov %rax, iov_first(%rip)
  lea buffer_second(%rip), %rax
  mov %rax, iov_second(%rip)
  movq $8, iov_first+8(%rip)
  movq $8, iov_second+8(%rip)
  movq $1, messages+24(%rip)
  movq $1, messages+88(%rip)
  movl $0xaabbccdd, messages+56(%rip)
  movl $0xbbccddee, messages+120(%rip)

  mov $SYS_write, %eax
  mov socket_fds(%rip), %edi
  lea first_datagram(%rip), %rsi
  mov $5, %edx
  syscall
  cmp $5, %rax
  jne .Lfail_first_send
  mov $SYS_write, %eax
  mov socket_fds(%rip), %edi
  lea second_datagram(%rip), %rsi
  mov $6, %edx
  syscall
  cmp $6, %rax
  jne .Lfail_second_send

  # Two queued datagrams are returned in one raw recvmmsg call. The kernel
  # writes an independent msg_len and payload for each mmsghdr entry.
  mov $SYS_recvmmsg, %eax
  mov socket_fds+4(%rip), %edi
  lea messages(%rip), %rsi
  mov $2, %edx
  xor %r10d, %r10d
  lea timeout_two(%rip), %r8
  syscall
  cmp $2, %rax
  jne .Lfail_first_batch
  cmpl $5, messages+56(%rip)
  jne .Lfail_first_length
  cmpl $6, messages+120(%rip)
  jne .Lfail_second_length
  cmpb $'F', buffer_first(%rip)
  jne .Lfail_first_payload
  cmpb $'T', buffer_first+4(%rip)
  jne .Lfail_first_payload
  cmpb $'S', buffer_second(%rip)
  jne .Lfail_second_payload
  cmpb $'D', buffer_second+5(%rip)
  jne .Lfail_second_payload
  cmpq $2, timeout_two(%rip)
  jae .Lfail_first_timeout_unchanged

  # Queue one final message and request two with MSG_WAITFORONE. Linux blocks
  # for the first message, then makes the second attempt nonblocking and
  # returns the successful prefix without overwriting its untouched msg_len.
  mov $SYS_write, %eax
  mov socket_fds(%rip), %edi
  lea third_datagram(%rip), %rsi
  mov $5, %edx
  syscall
  cmp $5, %rax
  jne .Lfail_third_send
  movl $0xccddeeff, messages+56(%rip)
  movl $0xddeeffaa, messages+120(%rip)
  movb $0, buffer_first(%rip)
  mov $SYS_recvmmsg, %eax
  mov socket_fds+4(%rip), %edi
  lea messages(%rip), %rsi
  mov $2, %edx
  mov $MSG_WAITFORONE, %r10d
  lea timeout_ten(%rip), %r8
  syscall
  cmp $1, %rax
  jne .Lfail_partial_result
  cmpl $5, messages+56(%rip)
  jne .Lfail_partial_length
  cmpl $0xddeeffaa, messages+120(%rip)
  jne .Lfail_partial_untouched
  cmpb $'T', buffer_first(%rip)
  jne .Lfail_partial_payload
  cmpb $'D', buffer_first+4(%rip)
  jne .Lfail_partial_payload
  cmpq $10, timeout_ten(%rip)
  jae .Lfail_partial_timeout_unchanged

  mov $SYS_close, %eax
  mov socket_fds(%rip), %edi
  syscall
  mov $SYS_close, %eax
  mov socket_fds+4(%rip), %edi
  syscall
  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_end-success, %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lfail_socketpair:                 mov $1, %edi; jmp .Lexit
.Lfail_first_send:                 mov $2, %edi; jmp .Lexit
.Lfail_second_send:                mov $3, %edi; jmp .Lexit
.Lfail_first_batch:                mov $4, %edi; jmp .Lexit
.Lfail_first_length:               mov $5, %edi; jmp .Lexit
.Lfail_second_length:              mov $6, %edi; jmp .Lexit
.Lfail_first_payload:              mov $7, %edi; jmp .Lexit
.Lfail_second_payload:             mov $8, %edi; jmp .Lexit
.Lfail_first_timeout_unchanged:    mov $9, %edi; jmp .Lexit
.Lfail_third_send:                 mov $10, %edi; jmp .Lexit
.Lfail_partial_result:             mov $11, %edi; jmp .Lexit
.Lfail_partial_length:             mov $12, %edi; jmp .Lexit
.Lfail_partial_untouched:           mov $13, %edi; jmp .Lexit
.Lfail_partial_payload:             mov $14, %edi; jmp .Lexit
.Lfail_partial_timeout_unchanged:  mov $15, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
first_datagram:
  .ascii "FIRST"
second_datagram:
  .ascii "SECOND"
third_datagram:
  .ascii "THIRD"
success:
  .ascii "recvmmsg: two-message batch, timeout and MSG_WAITFORONE prefix pass\n"
success_end:

.section .data
.balign 8
socket_fds:
  .long -1
  .long -1
messages:
  .zero 128
iov_first:
  .zero 16
iov_second:
  .zero 16
timeout_two:
  .quad 2
  .quad 0
timeout_ten:
  .quad 10
  .quad 0
buffer_first:
  .zero 8
buffer_second:
  .zero 8

.section .note.GNU-stack,"",@progbits
