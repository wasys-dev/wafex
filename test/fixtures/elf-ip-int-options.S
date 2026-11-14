// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-ip-int-options.S -o /tmp/elf-ip-int-options
// Run only inside the isolated FEX VM.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socket, 41
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_exit, 60
.equ AF_INET, 2
.equ AF_INET6, 10
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_IP, 0
.equ IPPROTO_IPV6, 41
.equ IP_RECVERR, 11
.equ IP_MTU_DISCOVER, 10
.equ IP_RECVTOS, 13
.equ IPV6_RECVERR, 25
.equ IPV6_MTU_DISCOVER, 23
.equ IPV6_RECVTCLASS, 66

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

.macro SETOPT fd, level, option, value, length, label, code
  mov $SYS_setsockopt, %eax
  mov \fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $\length, %r8d
  syscall
  CHECK_ZERO \label, \code
.endm

.macro GETOPT fd, level, option, value, length, capacity, label, code
  movl $\capacity, \length(%rip)
  mov $SYS_getsockopt, %eax
  mov \fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  lea \length(%rip), %r8
  syscall
  CHECK_ZERO \label, \code
.endm

.macro CHECK_VALUE value, expected, label, code
  mov \value(%rip), %eax
  cmp $\expected, %eax
  je .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

_start:
  movl $-1, ipv4_fd(%rip)
  movl $-1, ipv6_fd(%rip)

  mov $SYS_socket, %eax
  mov $(AF_INET), %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_ipv4_socket
  mov %eax, ipv4_fd(%rip)

  SETOPT ipv4_fd, IPPROTO_IP, IP_RECVERR, value_one, 4, ipv4_recverr_set_fail, 2
  GETOPT ipv4_fd, IPPROTO_IP, IP_RECVERR, ipv4_recverr_get, ipv4_recverr_len, 4, ipv4_recverr_get_fail, 3
  CHECK_VALUE ipv4_recverr_get, 1, ipv4_recverr_value_fail, 4
  cmpl $4, ipv4_recverr_len(%rip)
  jne .Lfail_ipv4_recverr_length

  SETOPT ipv4_fd, IPPROTO_IP, IP_MTU_DISCOVER, value_two, 4, ipv4_mtu_set_fail, 6
  GETOPT ipv4_fd, IPPROTO_IP, IP_MTU_DISCOVER, ipv4_mtu_get, ipv4_mtu_len, 4, ipv4_mtu_get_fail, 7
  CHECK_VALUE ipv4_mtu_get, 2, ipv4_mtu_value_fail, 8
  cmpl $4, ipv4_mtu_len(%rip)
  jne .Lfail_ipv4_mtu_length

  # IPv4 accepts its legacy one-byte value even when optlen is 1..3.
  SETOPT ipv4_fd, IPPROTO_IP, IP_RECVTOS, value_one_byte, 3, ipv4_recvtos_set_fail, 10
  GETOPT ipv4_fd, IPPROTO_IP, IP_RECVTOS, ipv4_recvtos_get, ipv4_recvtos_len, 3, ipv4_recvtos_get_fail, 11
  CHECK_VALUE ipv4_recvtos_get, 1, ipv4_recvtos_value_fail, 12
  cmpl $1, ipv4_recvtos_len(%rip)
  jne .Lfail_ipv4_recvtos_short_length

  # A zero-length IPv4 scalar setter does not dereference optval and clears
  # the receive-TOS bit.
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_RECVTOS, %edx
  movabs $-1, %r10
  xor %r8d, %r8d
  syscall
  CHECK_ZERO ipv4_recvtos_zero_set_fail, 14
  GETOPT ipv4_fd, IPPROTO_IP, IP_RECVTOS, ipv4_recvtos_get, ipv4_recvtos_len, 4, ipv4_recvtos_zero_get_fail, 15
  CHECK_VALUE ipv4_recvtos_get, 0, ipv4_recvtos_zero_value_fail, 16

  mov $SYS_close, %eax
  mov ipv4_fd(%rip), %edi
  syscall
  CHECK_ZERO ipv4_close_fail, 18
  movl $-1, ipv4_fd(%rip)

  mov $SYS_socket, %eax
  mov $(AF_INET6), %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_ipv6_socket
  mov %eax, ipv6_fd(%rip)

  SETOPT ipv6_fd, IPPROTO_IPV6, IPV6_RECVERR, value_one, 4, ipv6_recverr_set_fail, 20
  GETOPT ipv6_fd, IPPROTO_IPV6, IPV6_RECVERR, ipv6_recverr_get, ipv6_recverr_len, 4, ipv6_recverr_get_fail, 21
  CHECK_VALUE ipv6_recverr_get, 1, ipv6_recverr_value_fail, 22
  cmpl $4, ipv6_recverr_len(%rip)
  jne .Lfail_ipv6_recverr_length

  SETOPT ipv6_fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, value_two, 4, ipv6_mtu_set_fail, 24
  GETOPT ipv6_fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, ipv6_mtu_get, ipv6_mtu_len, 4, ipv6_mtu_get_fail, 25
  CHECK_VALUE ipv6_mtu_get, 2, ipv6_mtu_value_fail, 26
  cmpl $4, ipv6_mtu_len(%rip)
  jne .Lfail_ipv6_mtu_length

  SETOPT ipv6_fd, IPPROTO_IPV6, IPV6_RECVTCLASS, value_one, 4, ipv6_recvtclass_set_fail, 28
  GETOPT ipv6_fd, IPPROTO_IPV6, IPV6_RECVTCLASS, ipv6_recvtclass_get, ipv6_recvtclass_len, 4, ipv6_recvtclass_get_fail, 29
  CHECK_VALUE ipv6_recvtclass_get, 1, ipv6_recvtclass_value_fail, 30
  cmpl $4, ipv6_recvtclass_len(%rip)
  jne .Lfail_ipv6_recvtclass_length

  # IPv6 integer setters reject short optlen before touching the value pointer.
  mov $SYS_setsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_RECVERR, %edx
  movabs $-1, %r10
  mov $3, %r8d
  syscall
  CHECK_EQ -22, ipv6_short_length_fail, 32

  # A one-byte IPv6 getter returns a one-byte prefix and length.
  GETOPT ipv6_fd, IPPROTO_IPV6, IPV6_RECVERR, ipv6_short_get, ipv6_short_len, 1, ipv6_short_get_fail, 33
  cmpl $1, ipv6_short_len(%rip)
  jne .Lfail_ipv6_short_length
  cmpb $1, ipv6_short_get(%rip)
  jne .Lfail_ipv6_short_value

  mov $SYS_close, %eax
  mov ipv6_fd(%rip), %edi
  syscall
  CHECK_ZERO ipv6_close_fail, 36
  movl $-1, ipv6_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_ipv4_socket:
  FAIL ipv4_socket_fail, 1
.Lfail_ipv4_recverr_length:
  FAIL ipv4_recverr_length_fail, 5
.Lfail_ipv4_mtu_length:
  FAIL ipv4_mtu_length_fail, 9
.Lfail_ipv4_recvtos_short_length:
  FAIL ipv4_recvtos_short_length_fail, 13
.Lfail_ipv6_socket:
  FAIL ipv6_socket_fail, 19
.Lfail_ipv6_recverr_length:
  FAIL ipv6_recverr_length_fail, 23
.Lfail_ipv6_mtu_length:
  FAIL ipv6_mtu_length_fail, 27
.Lfail_ipv6_recvtclass_length:
  FAIL ipv6_recvtclass_length_fail, 31
.Lfail_ipv6_short_length:
  FAIL ipv6_short_length_written_fail, 34
.Lfail_ipv6_short_value:
  FAIL ipv6_short_value_fail, 35
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
ipv4_socket_fail: .ascii "IPV4_SOCKET_FAIL\n"
ipv4_socket_fail_end:
ipv4_recverr_set_fail: .ascii "IPV4_RECVERR_SET_FAIL\n"
ipv4_recverr_set_fail_end:
ipv4_recverr_get_fail: .ascii "IPV4_RECVERR_GET_FAIL\n"
ipv4_recverr_get_fail_end:
ipv4_recverr_value_fail: .ascii "IPV4_RECVERR_VALUE_FAIL\n"
ipv4_recverr_value_fail_end:
ipv4_recverr_length_fail: .ascii "IPV4_RECVERR_LENGTH_FAIL\n"
ipv4_recverr_length_fail_end:
ipv4_mtu_set_fail: .ascii "IPV4_MTU_SET_FAIL\n"
ipv4_mtu_set_fail_end:
ipv4_mtu_get_fail: .ascii "IPV4_MTU_GET_FAIL\n"
ipv4_mtu_get_fail_end:
ipv4_mtu_value_fail: .ascii "IPV4_MTU_VALUE_FAIL\n"
ipv4_mtu_value_fail_end:
ipv4_mtu_length_fail: .ascii "IPV4_MTU_LENGTH_FAIL\n"
ipv4_mtu_length_fail_end:
ipv4_recvtos_set_fail: .ascii "IPV4_RECVTOS_SET_FAIL\n"
ipv4_recvtos_set_fail_end:
ipv4_recvtos_get_fail: .ascii "IPV4_RECVTOS_GET_FAIL\n"
ipv4_recvtos_get_fail_end:
ipv4_recvtos_value_fail: .ascii "IPV4_RECVTOS_VALUE_FAIL\n"
ipv4_recvtos_value_fail_end:
ipv4_recvtos_short_length_fail: .ascii "IPV4_RECVTOS_SHORT_LENGTH_FAIL\n"
ipv4_recvtos_short_length_fail_end:
ipv4_recvtos_zero_set_fail: .ascii "IPV4_RECVTOS_ZERO_SET_FAIL\n"
ipv4_recvtos_zero_set_fail_end:
ipv4_recvtos_zero_get_fail: .ascii "IPV4_RECVTOS_ZERO_GET_FAIL\n"
ipv4_recvtos_zero_get_fail_end:
ipv4_recvtos_zero_value_fail: .ascii "IPV4_RECVTOS_ZERO_VALUE_FAIL\n"
ipv4_recvtos_zero_value_fail_end:
ipv4_close_fail: .ascii "IPV4_CLOSE_FAIL\n"
ipv4_close_fail_end:
ipv6_socket_fail: .ascii "IPV6_SOCKET_FAIL\n"
ipv6_socket_fail_end:
ipv6_recverr_set_fail: .ascii "IPV6_RECVERR_SET_FAIL\n"
ipv6_recverr_set_fail_end:
ipv6_recverr_get_fail: .ascii "IPV6_RECVERR_GET_FAIL\n"
ipv6_recverr_get_fail_end:
ipv6_recverr_value_fail: .ascii "IPV6_RECVERR_VALUE_FAIL\n"
ipv6_recverr_value_fail_end:
ipv6_recverr_length_fail: .ascii "IPV6_RECVERR_LENGTH_FAIL\n"
ipv6_recverr_length_fail_end:
ipv6_mtu_set_fail: .ascii "IPV6_MTU_SET_FAIL\n"
ipv6_mtu_set_fail_end:
ipv6_mtu_get_fail: .ascii "IPV6_MTU_GET_FAIL\n"
ipv6_mtu_get_fail_end:
ipv6_mtu_value_fail: .ascii "IPV6_MTU_VALUE_FAIL\n"
ipv6_mtu_value_fail_end:
ipv6_mtu_length_fail: .ascii "IPV6_MTU_LENGTH_FAIL\n"
ipv6_mtu_length_fail_end:
ipv6_recvtclass_set_fail: .ascii "IPV6_RECVTCLASS_SET_FAIL\n"
ipv6_recvtclass_set_fail_end:
ipv6_recvtclass_get_fail: .ascii "IPV6_RECVTCLASS_GET_FAIL\n"
ipv6_recvtclass_get_fail_end:
ipv6_recvtclass_value_fail: .ascii "IPV6_RECVTCLASS_VALUE_FAIL\n"
ipv6_recvtclass_value_fail_end:
ipv6_recvtclass_length_fail: .ascii "IPV6_RECVTCLASS_LENGTH_FAIL\n"
ipv6_recvtclass_length_fail_end:
ipv6_short_length_fail: .ascii "IPV6_SHORT_LENGTH_FAIL\n"
ipv6_short_length_fail_end:
ipv6_short_length_written_fail: .ascii "IPV6_SHORT_LENGTH_WRITTEN_FAIL\n"
ipv6_short_length_written_fail_end:
ipv6_short_get_fail: .ascii "IPV6_SHORT_GET_FAIL\n"
ipv6_short_get_fail_end:
ipv6_short_value_fail: .ascii "IPV6_SHORT_VALUE_FAIL\n"
ipv6_short_value_fail_end:
ipv6_close_fail: .ascii "IPV6_CLOSE_FAIL\n"
ipv6_close_fail_end:
success: .ascii "SOCKET_IP_INT_OPTIONS_OK\n"
success_end:

.section .data
.balign 8
ipv4_fd: .long -1
ipv6_fd: .long -1
value_one: .long 1
value_two: .long 2
value_one_byte: .byte 1
.balign 4
ipv4_recverr_get: .long 0
ipv4_recverr_len: .long 0
ipv4_mtu_get: .long 0
ipv4_mtu_len: .long 0
ipv4_recvtos_get: .long 0
ipv4_recvtos_len: .long 0
ipv6_recverr_get: .long 0
ipv6_recverr_len: .long 0
ipv6_mtu_get: .long 0
ipv6_mtu_len: .long 0
ipv6_recvtclass_get: .long 0
ipv6_recvtclass_len: .long 0
ipv6_short_get: .long 0
ipv6_short_len: .long 0
