// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-udp-options.S -o /tmp/elf-socket-udp-options
// Verifies UDP_CORK, UDP_SEGMENT, and UDP_GRO integer socket options and
// sends/receives one datagram over loopback without external network traffic.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socket, 41
.equ SYS_bind, 49
.equ SYS_getsockname, 51
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_sendto, 44
.equ SYS_recvfrom, 45
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_UDP, 17
.equ UDP_CORK, 1
.equ UDP_SEGMENT, 103
.equ UDP_GRO, 104
.equ MSG_DONTWAIT, 0x40

.macro FAIL label, code
  mov $SYS_write, %eax
  mov $2, %edi
  lea \label(%rip), %rsi
  mov $(\label\()_end-\label), %edx
  syscall
  mov $SYS_exit, %eax
  mov $\code, %edi
  syscall
.endm

.macro CHECK_ZERO label, code
  test %rax, %rax
  jz .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

.macro CHECK_EQ expected, label, code
  cmp $\expected, %rax
  je .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

.macro SETOPT option, value, label, code
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_UDP, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_ZERO \label, \code
.endm

.macro GETOPT option, value, length, label, code
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_UDP, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  lea \length(%rip), %r8
  syscall
  CHECK_ZERO \label, \code
.endm

_start:
  movl $-1, socket_fd(%rip)

  mov $SYS_socket, %eax
  mov $(AF_INET), %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_UDP, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  SETOPT UDP_CORK, cork_value, udp_cork_set_fail, 2
  movl $4, cork_length(%rip)
  GETOPT UDP_CORK, cork_result, cork_length, udp_cork_get_fail, 3
  cmpl $4, cork_length(%rip)
  jne .Lfail_cork_length
  cmpl $1, cork_result(%rip)
  jne .Lfail_cork_value
  movl $0, cork_value(%rip)
  SETOPT UDP_CORK, cork_value, udp_cork_clear_fail, 5
  movl $4, cork_length(%rip)
  GETOPT UDP_CORK, cork_result, cork_length, udp_cork_get_fail, 6
  cmpl $0, cork_result(%rip)
  jne .Lfail_cork_value

  SETOPT UDP_GRO, gro_value, udp_gro_set_fail, 7
  movl $4, gro_length(%rip)
  GETOPT UDP_GRO, gro_result, gro_length, udp_gro_get_fail, 8
  cmpl $4, gro_length(%rip)
  jne .Lfail_gro_length
  cmpl $1, gro_result(%rip)
  jne .Lfail_gro_value
  movl $0, gro_value(%rip)
  SETOPT UDP_GRO, gro_value, udp_gro_clear_fail, 10
  movl $4, gro_length(%rip)
  GETOPT UDP_GRO, gro_result, gro_length, udp_gro_get_fail, 11
  cmpl $0, gro_result(%rip)
  jne .Lfail_gro_value

  SETOPT UDP_SEGMENT, segment_value, udp_segment_set_fail, 12
  movl $4, segment_length(%rip)
  GETOPT UDP_SEGMENT, segment_result, segment_length, udp_segment_get_fail, 13
  cmpl $4, segment_length(%rip)
  jne .Lfail_segment_length
  cmpl $1200, segment_result(%rip)
  jne .Lfail_segment_value

  # A short getsockopt request copies only the requested prefix and reports
  # that exact length, as the UDP handler does.
  movl $0xdeadbeef, segment_short(%rip)
  movl $2, segment_short_length(%rip)
  GETOPT UDP_SEGMENT, segment_short, segment_short_length, udp_segment_get_fail, 14
  cmpl $2, segment_short_length(%rip)
  jne .Lfail_segment_length
  cmpw $1200, segment_short(%rip)
  jne .Lfail_segment_value
  cmpl $0xdead04b0, segment_short(%rip)
  jne .Lfail_segment_short_tail

  movl $65536, segment_value(%rip)
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_UDP, %esi
  mov $UDP_SEGMENT, %edx
  lea segment_value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_EQ -22, udp_segment_range_fail, 15

  # Bind a loopback ephemeral port, then send one datagram to this socket.
  mov $SYS_bind, %eax
  mov socket_fd(%rip), %edi
  lea bind_address(%rip), %rsi
  mov $16, %edx
  syscall
  CHECK_ZERO udp_bind_fail, 16

  movl $16, address_length(%rip)
  mov $SYS_getsockname, %eax
  mov socket_fd(%rip), %edi
  lea bound_address(%rip), %rsi
  lea address_length(%rip), %rdx
  syscall
  CHECK_ZERO udp_getsockname_fail, 17
  cmpw $16, address_length(%rip)
  jne .Lfail_sockaddr_length
  movw bound_address+2(%rip), %ax
  movw %ax, destination_address+2(%rip)

  mov $SYS_sendto, %eax
  mov socket_fd(%rip), %edi
  lea payload(%rip), %rsi
  mov $(payload_end-payload), %edx
  xor %r10d, %r10d
  lea destination_address(%rip), %r8
  mov $16, %r9d
  syscall
  cmp $(payload_end-payload), %rax
  je .Lsend_ok
  FAIL udp_send_fail, 18
.Lsend_ok:

  mov $SYS_recvfrom, %eax
  mov socket_fd(%rip), %edi
  lea receive_buffer(%rip), %rsi
  mov $32, %edx
  mov $MSG_DONTWAIT, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $(payload_end-payload), %rax
  je .Lrecv_size_ok
  FAIL udp_recv_fail, 19
.Lrecv_size_ok:
  lea payload(%rip), %rsi
  lea receive_buffer(%rip), %rdi
  mov $(payload_end-payload), %ecx
  repe cmpsb
  je .Lrecv_data_ok
  FAIL udp_payload_fail, 20
.Lrecv_data_ok:

  mov $SYS_close, %eax
  mov socket_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  movl $-1, socket_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  cmp $(success_end-success), %rax
  jne .Lfail_token
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall

.Lfail_socket:                 mov $1, %r12d; jmp .Lexit_status
.Lfail_cork_length:            mov $4, %r12d; jmp .Lcleanup
.Lfail_cork_value:             mov $5, %r12d; jmp .Lcleanup
.Lfail_gro_length:             mov $8, %r12d; jmp .Lcleanup
.Lfail_gro_value:              mov $9, %r12d; jmp .Lcleanup
.Lfail_segment_length:         mov $13, %r12d; jmp .Lcleanup
.Lfail_segment_value:          mov $14, %r12d; jmp .Lcleanup
.Lfail_segment_short_tail:     mov $21, %r12d; jmp .Lcleanup
.Lfail_sockaddr_length:        mov $22, %r12d; jmp .Lcleanup
.Lfail_close:                  mov $23, %r12d; jmp .Lexit_status
.Lfail_token:                  mov $24, %r12d
.Lcleanup:
  mov socket_fd(%rip), %edi
  test %edi, %edi
  js .Lexit_status
  mov $SYS_close, %eax
  syscall
.Lexit_status:
  mov %r12d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
udp_cork_set_fail:        .ascii "UDP_CORK_SET_FAIL\n"
udp_cork_set_fail_end:
udp_cork_get_fail:        .ascii "UDP_CORK_GET_FAIL\n"
udp_cork_get_fail_end:
udp_cork_clear_fail:      .ascii "UDP_CORK_CLEAR_FAIL\n"
udp_cork_clear_fail_end:
udp_gro_set_fail:         .ascii "UDP_GRO_SET_FAIL\n"
udp_gro_set_fail_end:
udp_gro_get_fail:         .ascii "UDP_GRO_GET_FAIL\n"
udp_gro_get_fail_end:
udp_gro_clear_fail:       .ascii "UDP_GRO_CLEAR_FAIL\n"
udp_gro_clear_fail_end:
udp_segment_set_fail:     .ascii "UDP_SEGMENT_SET_FAIL\n"
udp_segment_set_fail_end:
udp_segment_get_fail:     .ascii "UDP_SEGMENT_GET_FAIL\n"
udp_segment_get_fail_end:
udp_segment_range_fail:   .ascii "UDP_SEGMENT_RANGE_FAIL\n"
udp_segment_range_fail_end:
udp_bind_fail:            .ascii "UDP_BIND_FAIL\n"
udp_bind_fail_end:
udp_getsockname_fail:     .ascii "UDP_GETSOCKNAME_FAIL\n"
udp_getsockname_fail_end:
udp_send_fail:            .ascii "UDP_SEND_FAIL\n"
udp_send_fail_end:
udp_recv_fail:            .ascii "UDP_RECV_FAIL\n"
udp_recv_fail_end:
udp_payload_fail:         .ascii "UDP_PAYLOAD_FAIL\n"
udp_payload_fail_end:
udp_close_fail:           .ascii "UDP_CLOSE_FAIL\n"
udp_close_fail_end:
udp_token_fail:            .ascii "UDP_TOKEN_FAIL\n"
udp_token_fail_end:
success:                  .ascii "SOCKET_UDP_OPTIONS_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1
cork_value: .long 1
cork_result: .long 0
cork_length: .long 0
gro_value: .long 1
gro_result: .long 0
gro_length: .long 0
segment_value: .long 1200
segment_result: .long 0
segment_length: .long 0
segment_short: .long 0
segment_short_length: .long 0
address_length: .long 16

bind_address:
  .word AF_INET
  .word 0
  .long 0x0100007f
  .zero 8
bound_address:
  .word 0
  .word 0
  .zero 12
destination_address:
  .word AF_INET
  .word 0
  .long 0x0100007f
  .zero 8
payload: .ascii "UDP_TEST"
payload_end:
receive_buffer: .zero 32

.section .note.GNU-stack,"",@progbits
