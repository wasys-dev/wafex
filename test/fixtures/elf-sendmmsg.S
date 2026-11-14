# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-sendmmsg.S -o /tmp/elf-sendmmsg && /tmp/elf-sendmmsg
.global _start
.type _start,@function

.section .text
_start:
  mov $53, %eax                  # __NR_socketpair
  mov $1, %edi                   # AF_UNIX
  mov $2, %esi                   # SOCK_DGRAM
  xor %edx, %edx                 # protocol = 0
  lea socket_fds(%rip), %r10
  syscall
  test %rax, %rax
  js fail_socketpair

  # Patch all pointer fields at runtime for a relocation-free static PIE.
  lea bad_iov(%rip), %rax
  mov %rax, bad_mmsg+16(%rip)
  movq $-1, bad_mmsg+80(%rip)    # UINT64_MAX is outside the guest address range
  lea bad_payload(%rip), %rax
  mov %rax, bad_iov(%rip)

  lea normal_iov_first(%rip), %rax
  mov %rax, normal_mmsg+16(%rip)
  lea normal_iov_second(%rip), %rax
  mov %rax, normal_mmsg+80(%rip)
  lea normal_payload_first(%rip), %rax
  mov %rax, normal_iov_first(%rip)
  lea normal_payload_second(%rip), %rax
  mov %rax, normal_iov_second(%rip)

  # The first datagram is sent; the invalid second entry must leave msg_len
  # untouched and make sendmmsg return the successful prefix length.
  mov $307, %eax                 # __NR_sendmmsg
  mov socket_fds(%rip), %edi
  lea bad_mmsg(%rip), %rsi
  mov $2, %edx
  xor %r10d, %r10d
  syscall
  cmp $1, %rax
  jne fail_prefix_result
  cmpl $5, bad_mmsg+56(%rip)
  jne fail_first_msg_len
  cmpl $0xaabbccdd, bad_mmsg+120(%rip)
  jne fail_second_msg_len_changed

  mov $45, %eax                  # __NR_recvfrom
  mov socket_fds+4(%rip), %edi
  lea recv_buffer(%rip), %rsi
  mov $16, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d                  # src_addr = NULL
  xor %r9d, %r9d                  # addrlen = NULL
  syscall
  cmp $5, %rax
  jne fail_prefix_receive
  cmpl $0x53524946, recv_buffer(%rip) # "FIRS"
  jne fail_prefix_payload
  cmpb $'T', recv_buffer+4(%rip)
  jne fail_prefix_payload

  # No second datagram may have been emitted from the invalid second entry.
  mov $45, %eax
  mov socket_fds+4(%rip), %edi
  lea recv_buffer(%rip), %rsi
  mov $16, %edx
  mov $0x40, %r10d               # MSG_DONTWAIT
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-11, %rax                 # -EAGAIN
  jne fail_unexpected_datagram

  # Both well-formed messages now complete and update their individual
  # msg_len fields before sendmmsg reports a count of two.
  mov $307, %eax
  mov socket_fds(%rip), %edi
  lea normal_mmsg(%rip), %rsi
  mov $2, %edx
  xor %r10d, %r10d
  syscall
  cmp $2, %rax
  jne fail_batch_result
  cmpl $6, normal_mmsg+56(%rip)
  jne fail_normal_first_length
  cmpl $5, normal_mmsg+120(%rip)
  jne fail_normal_second_length

  mov $45, %eax                  # receive "SECOND"
  mov socket_fds+4(%rip), %edi
  lea recv_buffer(%rip), %rsi
  mov $16, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $6, %rax
  jne fail_normal_first_receive
  cmpl $0x4f434553, recv_buffer(%rip) # "SECO"
  jne fail_normal_first_payload
  cmpw $0x444e, recv_buffer+4(%rip)   # "ND"
  jne fail_normal_first_payload

  mov $45, %eax                  # receive "THIRD"
  mov socket_fds+4(%rip), %edi
  lea recv_buffer(%rip), %rsi
  mov $16, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $5, %rax
  jne fail_normal_second_receive
  cmpl $0x52494854, recv_buffer(%rip) # "THIR"
  jne fail_normal_second_payload
  cmpb $'D', recv_buffer+4(%rip)
  jne fail_normal_second_payload

  mov $3, %eax                   # __NR_close
  mov socket_fds(%rip), %edi
  syscall
  mov $3, %eax
  mov socket_fds+4(%rip), %edi
  syscall
  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_socketpair:               mov $21, %edi; jmp .Lfail
fail_prefix_result:            mov $22, %edi; jmp .Lfail
fail_first_msg_len:             mov $23, %edi; jmp .Lfail
fail_second_msg_len_changed:    mov $24, %edi; jmp .Lfail
fail_prefix_receive:            mov $25, %edi; jmp .Lfail
fail_prefix_payload:            mov $26, %edi; jmp .Lfail
fail_unexpected_datagram:       mov $27, %edi; jmp .Lfail
fail_batch_result:              mov $28, %edi; jmp .Lfail
fail_normal_first_length:       mov $29, %edi; jmp .Lfail
fail_normal_second_length:      mov $30, %edi; jmp .Lfail
fail_normal_first_receive:      mov $31, %edi; jmp .Lfail
fail_normal_first_payload:      mov $32, %edi; jmp .Lfail
fail_normal_second_receive:     mov $33, %edi; jmp .Lfail
fail_normal_second_payload:     mov $34, %edi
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
bad_payload:
  .ascii "FIRST"
normal_payload_first:
  .ascii "SECOND"
normal_payload_second:
  .ascii "THIRD"
success_message:
  .ascii "SENDMMSG_OK\n"
success_message_end:
failure_message:
  .ascii "SENDMMSG_FAIL\n"
failure_message_end:

.section .data
.balign 8
socket_fds:
  .long 0, 0
bad_mmsg:
  # First entry: valid 56-byte msghdr plus 8-byte mmsghdr tail.
  .quad 0                         # msg_name
  .long 0                         # msg_namelen
  .long 0                         # padding
  .quad 0                         # patched msg_iov
  .quad 1                         # msg_iovlen
  .quad 0                         # msg_control
  .quad 0                         # msg_controllen
  .long 0                         # msg_flags
  .long 0                         # padding
  .long 0                         # msg_len
  .long 0                         # padding
  # Second entry: invalid msg_iov pointer, with a sentinel msg_len.
  .quad 0                         # msg_name
  .long 0                         # msg_namelen
  .long 0                         # padding
  .quad 0                         # patched to UINT64_MAX
  .quad 1                         # msg_iovlen
  .quad 0                         # msg_control
  .quad 0                         # msg_controllen
  .long 0                         # msg_flags
  .long 0                         # padding
  .long 0xaabbccdd                # msg_len sentinel
  .long 0                         # padding
bad_iov:
  .quad 0                         # patched iov_base
  .quad 5
normal_mmsg:
  # Two valid one-iovec datagrams.
  .quad 0
  .long 0
  .long 0
  .quad 0                         # patched msg_iov
  .quad 1
  .quad 0
  .quad 0
  .long 0
  .long 0
  .long 0xcccccccc
  .long 0
  .quad 0
  .long 0
  .long 0
  .quad 0                         # patched msg_iov
  .quad 1
  .quad 0
  .quad 0
  .long 0
  .long 0
  .long 0xcccccccc
  .long 0
normal_iov_first:
  .quad 0                         # patched iov_base
  .quad 6
normal_iov_second:
  .quad 0                         # patched iov_base
  .quad 5

.section .bss
.balign 8
recv_buffer:
  .zero 16

.section .note.GNU-stack,"",@progbits
