// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-ipv6-pmtu.S -o /tmp/elf-socket-ipv6-pmtu
// Queries the connected IPv6 loopback route and exercises the supported
// scalar/path MTU socket options. No packets are sent.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socket, 41
.equ SYS_connect, 42
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_exit, 60
.equ AF_INET6, 10
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_UDP, 17
.equ IPPROTO_IPV6, 41
.equ IPV6_MTU_DISCOVER, 23
.equ IPV6_MTU, 24
.equ IPV6_RECVPATHMTU, 60
.equ IPV6_PATHMTU, 61
.equ IPV6_PMTUDISC_DO, 2
.equ IPV6_MIN_MTU, 1280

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
  mov $IPPROTO_IPV6, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_ZERO \label, \code
.endm

.macro GETOPT option, value, length, label, code
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  lea \length(%rip), %r8
  syscall
  CHECK_ZERO \label, \code
.endm

_start:
  movl $-1, socket_fd(%rip)

  mov $SYS_socket, %eax
  mov $AF_INET6, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_UDP, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  mov $SYS_connect, %eax
  mov socket_fd(%rip), %edi
  lea loopback_address(%rip), %rsi
  mov $28, %edx
  syscall
  CHECK_ZERO ipv6_connect_fail, 2

  # Connect first, then query the actual route MTU.
  movl $4, mtu_length(%rip)
  GETOPT IPV6_MTU, mtu_value, mtu_length, ipv6_mtu_get_fail, 3
  cmpl $4, mtu_length(%rip)
  jne .Lfail_mtu_length
  cmpl $0, mtu_value(%rip)
  je .Lfail_mtu_value

  # PATHMTU uses the fixed x86 ip6_mtuinfo payload and requires its full
  # 32-byte capacity. The kernel copies optlen before optval.
  movl $32, path_mtu_length(%rip)
  GETOPT IPV6_PATHMTU, path_mtu_info, path_mtu_length, ipv6_path_mtu_get_fail, 4
  cmpl $32, path_mtu_length(%rip)
  jne .Lfail_path_length
  cmpl $0, path_mtu_info+28(%rip)
  je .Lfail_path_value
  mov path_mtu_info+28(%rip), %eax
  cmpl mtu_value(%rip), %eax
  jne .Lfail_path_value

  # A short PATHMTU request is rejected before output or optlen modification.
  movl $0xdeadbeef, path_mtu_short(%rip)
  movl $4, path_mtu_short_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_PATHMTU, %edx
  lea path_mtu_short(%rip), %r10
  lea path_mtu_short_length(%rip), %r8
  syscall
  CHECK_EQ -22, ipv6_path_mtu_short_fail, 5
  cmpl $4, path_mtu_short_length(%rip)
  jne .Lfail_short_length
  cmpl $0xdeadbeef, path_mtu_short(%rip)
  jne .Lfail_short_value

  # IPV6_MTU accepts a value at least IPV6_MIN_MTU. Its getter reports the
  # actual route MTU, so validate set success and the kernel's lower-bound
  # rejection separately.
  movl $IPV6_MIN_MTU, mtu_set_value(%rip)
  SETOPT IPV6_MTU, mtu_set_value, ipv6_mtu_set_fail, 6
  movl $IPV6_MIN_MTU-1, mtu_set_value(%rip)
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_MTU, %edx
  lea mtu_set_value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_EQ -22, ipv6_mtu_range_fail, 7

  movl $1, recv_path_mtu_value(%rip)
  SETOPT IPV6_RECVPATHMTU, recv_path_mtu_value, ipv6_recvpath_set_fail, 8
  movl $4, recv_path_mtu_length(%rip)
  GETOPT IPV6_RECVPATHMTU, recv_path_mtu_result, recv_path_mtu_length, ipv6_recvpath_get_fail, 9
  cmpl $4, recv_path_mtu_length(%rip)
  jne .Lfail_scalar_length
  cmpl $1, recv_path_mtu_result(%rip)
  jne .Lfail_scalar_value

  # IPv6 scalar setters require at least one int before reading the option.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_RECVPATHMTU, %edx
  lea recv_path_mtu_value(%rip), %r10
  mov $3, %r8d
  syscall
  CHECK_EQ -22, ipv6_recvpath_short_set_fail, 12

  # Scalar getters copy min(input length, sizeof(int)) bytes and update
  # optlen before touching optval.
  movl $0xdeadbeef, recv_path_mtu_short(%rip)
  movl $2, recv_path_mtu_short_length(%rip)
  GETOPT IPV6_RECVPATHMTU, recv_path_mtu_short, recv_path_mtu_short_length, ipv6_recvpath_get_fail, 13
  cmpl $2, recv_path_mtu_short_length(%rip)
  jne .Lfail_scalar_length
  cmpl $0xdead0001, recv_path_mtu_short(%rip)
  jne .Lfail_scalar_value

  movl $0, recv_path_mtu_value(%rip)
  SETOPT IPV6_RECVPATHMTU, recv_path_mtu_value, ipv6_recvpath_set_fail, 10
  movl $4, recv_path_mtu_length(%rip)
  GETOPT IPV6_RECVPATHMTU, recv_path_mtu_result, recv_path_mtu_length, ipv6_recvpath_get_fail, 11
  cmpl $0, recv_path_mtu_result(%rip)
  jne .Lfail_scalar_value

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

.Lfail_socket:              mov $1, %r12d; jmp .Lexit_status
.Lfail_mtu_length:          mov $12, %r12d; jmp .Lcleanup
.Lfail_mtu_value:           mov $13, %r12d; jmp .Lcleanup
.Lfail_path_length:         mov $14, %r12d; jmp .Lcleanup
.Lfail_path_value:          mov $15, %r12d; jmp .Lcleanup
.Lfail_short_length:        mov $16, %r12d; jmp .Lcleanup
.Lfail_short_value:         mov $17, %r12d; jmp .Lcleanup
.Lfail_scalar_length:       mov $18, %r12d; jmp .Lcleanup
.Lfail_scalar_value:        mov $19, %r12d; jmp .Lcleanup
.Lfail_close:               mov $20, %r12d; jmp .Lexit_status
.Lfail_token:               mov $21, %r12d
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
ipv6_connect_fail:          .ascii "IPV6_CONNECT_FAIL\n"
ipv6_connect_fail_end:
ipv6_mtu_get_fail:          .ascii "IPV6_MTU_GET_FAIL\n"
ipv6_mtu_get_fail_end:
ipv6_path_mtu_get_fail:     .ascii "IPV6_PATH_MTU_GET_FAIL\n"
ipv6_path_mtu_get_fail_end:
ipv6_path_mtu_short_fail:   .ascii "IPV6_PATH_MTU_SHORT_FAIL\n"
ipv6_path_mtu_short_fail_end:
ipv6_mtu_set_fail:          .ascii "IPV6_MTU_SET_FAIL\n"
ipv6_mtu_set_fail_end:
ipv6_mtu_range_fail:        .ascii "IPV6_MTU_RANGE_FAIL\n"
ipv6_mtu_range_fail_end:
ipv6_recvpath_set_fail:     .ascii "IPV6_RECVPATHMTU_SET_FAIL\n"
ipv6_recvpath_set_fail_end:
ipv6_recvpath_get_fail:     .ascii "IPV6_RECVPATHMTU_GET_FAIL\n"
ipv6_recvpath_get_fail_end:
ipv6_recvpath_short_set_fail: .ascii "IPV6_RECVPATHMTU_SHORT_SET_FAIL\n"
ipv6_recvpath_short_set_fail_end:
success:                    .ascii "SOCKET_IPV6_PMTU_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1
mtu_value: .long 0
mtu_length: .long 0
mtu_set_value: .long 0
recv_path_mtu_value: .long 0
recv_path_mtu_result: .long 0
recv_path_mtu_length: .long 0
recv_path_mtu_short: .long 0
recv_path_mtu_short_length: .long 0
path_mtu_info: .zero 32
path_mtu_length: .long 0
path_mtu_short: .long 0
path_mtu_short_length: .long 0
loopback_address:
  .word AF_INET6
  .word 0x0900
  .long 0
  .zero 15
  .byte 1
  .long 0

.section .note.GNU-stack,"",@progbits
