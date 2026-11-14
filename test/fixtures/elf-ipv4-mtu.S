// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-ipv4-mtu.S -o /tmp/elf-ipv4-mtu
// Runs only local UDP operations; no external network service is required.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socket, 41
.equ SYS_connect, 42
.equ SYS_getsockopt, 55
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_IP, 0
.equ IP_MTU, 14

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

.macro CHECK_NEG errno_value, label, code
  cmp $-\errno_value, %rax
  je .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

.macro GET_MTU value, length
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_MTU, %edx
  lea \value(%rip), %r10
  lea \length(%rip), %r8
  syscall
.endm

_start:
  movl $-1, socket_fd(%rip)
  mov $SYS_socket, %eax
  mov $(AF_INET), %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  # IP_MTU requires a connected IPv4 socket. The kernel reads optlen first,
  # then returns ENOTCONN without writing either output.
  movl $4, optlen(%rip)
  GET_MTU mtu_value, optlen
  CHECK_NEG 107, mtu_unconnected_fail, 2
  cmpl $4, optlen(%rip)
  je .Lok_unconnected_length
  FAIL mtu_unconnected_length_fail, 3
.Lok_unconnected_length:

  # A negative input optlen is rejected before the connected-route check.
  movl $-1, optlen(%rip)
  GET_MTU mtu_value, optlen
  CHECK_NEG 22, mtu_negative_length_fail, 4
  cmpl $-1, optlen(%rip)
  je .Lok_negative_length
  FAIL mtu_negative_length_output_fail, 5
.Lok_negative_length:

  # UDP connect selects a loopback route without requiring a listener.
  mov $SYS_connect, %eax
  mov socket_fd(%rip), %edi
  lea loopback_address(%rip), %rsi
  mov $16, %edx
  syscall
  CHECK_ZERO mtu_connect_fail, 6

  movl $4, optlen(%rip)
  GET_MTU mtu_value, optlen
  CHECK_ZERO mtu_full_get_fail, 7
  cmpl $4, optlen(%rip)
  je .Lok_full_length
  FAIL mtu_full_length_fail, 8
.Lok_full_length:
  cmpl $0, mtu_value(%rip)
  ja .Lok_full_value
  FAIL mtu_full_value_fail, 9
.Lok_full_value:

  # A zero-length request still performs the route lookup and updates optlen,
  # but Linux does not touch optval. Use an invalid address to prove that.
  movq $-1, invalid_output(%rip)
  movl $0, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_MTU, %edx
  mov invalid_output(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  CHECK_ZERO mtu_zero_length_fail, 10
  cmpl $0, optlen(%rip)
  je .Lok_zero_length
  FAIL mtu_zero_length_output_fail, 11
.Lok_zero_length:

  # For a positive short prefix, copyval writes optlen before optval. A bad
  # output address therefore returns EFAULT while preserving length=1.
  movl $1, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_MTU, %edx
  mov invalid_output(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  CHECK_NEG 14, mtu_bad_output_fail, 12
  cmpl $1, optlen(%rip)
  je .Lok_bad_output_length
  FAIL mtu_bad_output_length_fail, 13
.Lok_bad_output_length:

  movl $1, short_length(%rip)
  GET_MTU short_value, short_length
  CHECK_ZERO mtu_short_get_fail, 14
  cmpl $1, short_length(%rip)
  je .Lok_short_length
  FAIL mtu_short_length_fail, 15
.Lok_short_length:
  movzbl short_value(%rip), %eax
  mov mtu_value(%rip), %edx
  and $0xff, %edx
  cmp %edx, %eax
  je .Lok_short_value
  FAIL mtu_short_value_fail, 16
.Lok_short_value:

  mov $SYS_close, %eax
  mov socket_fd(%rip), %edi
  syscall
  CHECK_ZERO mtu_close_fail, 17

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall

.Lfail_socket:
  FAIL mtu_socket_fail, 1
.size _start, .-_start

.section .rodata
mtu_socket_fail: .ascii "MTU_SOCKET_FAIL\n"
mtu_socket_fail_end:
mtu_unconnected_fail: .ascii "MTU_UNCONNECTED_FAIL\n"
mtu_unconnected_fail_end:
mtu_unconnected_length_fail: .ascii "MTU_UNCONNECTED_LENGTH_FAIL\n"
mtu_unconnected_length_fail_end:
mtu_negative_length_fail: .ascii "MTU_NEGATIVE_LENGTH_FAIL\n"
mtu_negative_length_fail_end:
mtu_negative_length_output_fail: .ascii "MTU_NEGATIVE_LENGTH_OUTPUT_FAIL\n"
mtu_negative_length_output_fail_end:
mtu_connect_fail: .ascii "MTU_CONNECT_FAIL\n"
mtu_connect_fail_end:
mtu_full_get_fail: .ascii "MTU_FULL_GET_FAIL\n"
mtu_full_get_fail_end:
mtu_full_length_fail: .ascii "MTU_FULL_LENGTH_FAIL\n"
mtu_full_length_fail_end:
mtu_full_value_fail: .ascii "MTU_FULL_VALUE_FAIL\n"
mtu_full_value_fail_end:
mtu_zero_length_fail: .ascii "MTU_ZERO_LENGTH_FAIL\n"
mtu_zero_length_fail_end:
mtu_zero_length_output_fail: .ascii "MTU_ZERO_LENGTH_OUTPUT_FAIL\n"
mtu_zero_length_output_fail_end:
mtu_bad_output_fail: .ascii "MTU_BAD_OUTPUT_FAIL\n"
mtu_bad_output_fail_end:
mtu_bad_output_length_fail: .ascii "MTU_BAD_OUTPUT_LENGTH_FAIL\n"
mtu_bad_output_length_fail_end:
mtu_short_get_fail: .ascii "MTU_SHORT_GET_FAIL\n"
mtu_short_get_fail_end:
mtu_short_length_fail: .ascii "MTU_SHORT_LENGTH_FAIL\n"
mtu_short_length_fail_end:
mtu_short_value_fail: .ascii "MTU_SHORT_VALUE_FAIL\n"
mtu_short_value_fail_end:
mtu_close_fail: .ascii "MTU_CLOSE_FAIL\n"
mtu_close_fail_end:
success: .ascii "IPV4_MTU_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long 0
optlen: .long 0
mtu_value: .long 0
short_length: .long 0
short_value: .long 0
invalid_output: .quad 0
loopback_address:
  .short AF_INET
  .byte 0, 9
  .byte 127, 0, 0, 1
  .quad 0
