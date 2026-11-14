# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-message-rights.S -o /tmp/elf-message-rights && /tmp/elf-message-rights
.global _start
.type _start,@function

.section .text
_start:
  # Keep two payload iovecs and one SCM_RIGHTS control message in flight.
  mov $53, %eax                  # __NR_socketpair
  mov $1, %edi                   # AF_UNIX
  mov $2, %esi                   # SOCK_DGRAM
  xor %edx, %edx                 # protocol = 0
  lea socket_fds(%rip), %r10
  syscall
  test %rax, %rax
  js fail_socketpair

  mov $293, %eax                 # __NR_pipe2
  lea pipe_fds(%rip), %rdi
  xor %esi, %esi                 # flags = 0
  syscall
  test %rax, %rax
  js fail_pipe

  # Build the pointer fields at runtime so the static PIE needs no dynamic
  # relocations.
  lea send_iov(%rip), %rax
  mov %rax, send_message+16(%rip)
  lea send_control(%rip), %rax
  mov %rax, send_message+32(%rip)
  lea send_first(%rip), %rax
  mov %rax, send_iov(%rip)
  lea send_second(%rip), %rax
  mov %rax, send_iov+16(%rip)
  lea recv_iov(%rip), %rax
  mov %rax, recv_message+16(%rip)
  lea recv_control(%rip), %rax
  mov %rax, recv_message+32(%rip)
  lea recv_first(%rip), %rax
  mov %rax, recv_iov(%rip)
  lea recv_second(%rip), %rax
  mov %rax, recv_iov+16(%rip)

  mov pipe_fds+4(%rip), %eax
  mov %eax, send_control+16(%rip)
  mov $46, %eax                  # __NR_sendmsg
  mov socket_fds(%rip), %edi
  lea send_message(%rip), %rsi
  xor %edx, %edx
  syscall
  cmp $8, %rax
  jne fail_sendmsg

  mov $47, %eax                  # __NR_recvmsg
  mov socket_fds+4(%rip), %edi
  lea recv_message(%rip), %rsi
  mov $0x40000000, %edx         # MSG_CMSG_CLOEXEC
  syscall
  cmp $8, %rax
  jne fail_recvmsg

  # The payload spans both receive iovecs without changing byte order.
  cmpl $0x44434241, recv_first(%rip)   # "ABCD"
  jne fail_payload_first
  cmpl $0x48474645, recv_second(%rip)  # "EFGH"
  jne fail_payload_second

  # x86-64 cmsghdr has a 64-bit cmsg_len and 8-byte alignment.
  cmpq $20, recv_control(%rip)
  jne fail_control_length
  cmpl $1, recv_control+8(%rip)       # SOL_SOCKET
  jne fail_control_level
  cmpl $1, recv_control+12(%rip)      # SCM_RIGHTS
  jne fail_control_type
  cmpq $24, recv_message+40(%rip)     # aligned returned controllen
  jne fail_returned_control_length

  mov recv_control+16(%rip), %r12d   # received pipe write descriptor
  test %r12d, %r12d
  js fail_received_fd
  mov $72, %eax                 # __NR_fcntl
  mov %r12d, %edi
  mov $1, %esi                  # F_GETFD
  xor %edx, %edx
  syscall
  test $1, %eax                 # FD_CLOEXEC
  jz fail_cloexec

  # Prove the received descriptor refers to the original pipe's write end.
  mov $1, %eax                  # __NR_write
  mov %r12d, %edi
  lea pipe_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne fail_pipe_write
  mov $0, %eax                  # __NR_read
  mov pipe_fds(%rip), %edi
  lea pipe_readback(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne fail_pipe_read
  cmpb $'X', pipe_readback(%rip)
  jne fail_pipe_contents

  # Close every descriptor created or delivered by this fixture.
  mov $3, %eax                  # __NR_close
  mov %r12d, %edi
  syscall
  mov $3, %eax
  mov socket_fds(%rip), %edi
  syscall
  mov $3, %eax
  mov socket_fds+4(%rip), %edi
  syscall
  mov $3, %eax
  mov pipe_fds(%rip), %edi
  syscall
  mov $3, %eax
  mov pipe_fds+4(%rip), %edi
  syscall

  mov $1, %eax                  # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                 # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_socketpair:                mov $21, %edi; jmp .Lfail
fail_pipe:                      mov $22, %edi; jmp .Lfail
fail_sendmsg:                   mov $23, %edi; jmp .Lfail
fail_recvmsg:                   mov $24, %edi; jmp .Lfail
fail_payload_first:             mov $25, %edi; jmp .Lfail
fail_payload_second:            mov $26, %edi; jmp .Lfail
fail_control_length:            mov $27, %edi; jmp .Lfail
fail_control_level:             mov $28, %edi; jmp .Lfail
fail_control_type:               mov $29, %edi; jmp .Lfail
fail_returned_control_length:    mov $30, %edi; jmp .Lfail
fail_received_fd:                mov $31, %edi; jmp .Lfail
fail_cloexec:                    mov $32, %edi; jmp .Lfail
fail_pipe_write:                 mov $33, %edi; jmp .Lfail
fail_pipe_read:                  mov $34, %edi; jmp .Lfail
fail_pipe_contents:              mov $35, %edi
.Lfail:
  mov %edi, %r13d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r13d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
.p2align 3
send_first:
  .ascii "ABCD"
send_second:
  .ascii "EFGH"
pipe_byte:
  .ascii "X"
success_message:
  .ascii "MESSAGE_RIGHTS_OK\n"
success_message_end:
failure_message:
  .ascii "MESSAGE_RIGHTS_FAIL\n"
failure_message_end:

.section .data
.balign 8
socket_fds:
  .long 0, 0
pipe_fds:
  .long 0, 0
send_message:
  .quad 0                         # msg_name
  .long 0                         # msg_namelen
  .long 0                         # x86-64 padding
  .quad 0                         # patched msg_iov
  .quad 2                         # msg_iovlen
  .quad 0                         # patched msg_control
  .quad 24                        # msg_controllen
  .long 0                         # msg_flags
  .long 0                         # x86-64 padding
send_iov:
  .quad 0                         # patched iov_base
  .quad 4
  .quad 0                         # patched iov_base
  .quad 4
send_control:
  .quad 20                        # cmsg_len = header + one int fd
  .long 1                         # SOL_SOCKET
  .long 1                         # SCM_RIGHTS
  .long 0                         # patched with pipe write fd
  .long 0                         # cmsg alignment padding
recv_message:
  .quad 0                         # msg_name
  .long 0                         # msg_namelen
  .long 0                         # x86-64 padding
  .quad 0                         # patched msg_iov
  .quad 2                         # msg_iovlen
  .quad 0                         # patched msg_control
  .quad 24                        # msg_controllen
  .long 0                         # msg_flags
  .long 0                         # x86-64 padding
recv_iov:
  .quad 0                         # patched iov_base
  .quad 4
  .quad 0                         # patched iov_base
  .quad 4

.section .bss
.balign 8
recv_control:
  .zero 24
recv_first:
  .zero 4
recv_second:
  .zero 4
pipe_readback:
  .zero 1

.section .note.GNU-stack,"",@progbits
