// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-options-multicast.S -o /tmp/elf-socket-options-multicast
// Membership cases are intended for the isolated FEX test VM, not a host run.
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
.equ SOCK_STREAM, 1
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_IP, 0
.equ IPPROTO_TCP, 6
.equ IPPROTO_UDP, 17
.equ IPPROTO_IPV6, 41
.equ SOL_SOCKET, 1
.equ SO_BINDTODEVICE, 25
.equ TCP_INFO, 11
.equ IP_MULTICAST_IF, 32
.equ IP_MULTICAST_TTL, 33
.equ IP_MULTICAST_LOOP, 34
.equ IP_ADD_MEMBERSHIP, 35
.equ IP_DROP_MEMBERSHIP, 36
.equ IPV6_MULTICAST_IF, 17
.equ IPV6_MULTICAST_HOPS, 18
.equ IPV6_MULTICAST_LOOP, 19
.equ IPV6_JOIN_GROUP, 20
.equ IPV6_LEAVE_GROUP, 21

.macro CHECK_ZERO code
  test %rax, %rax
  jz .Lok_\@
  mov $\code, %r12d
  jmp .Lcleanup
.Lok_\@:
.endm

.macro CHECK_ERR err, code
  cmp $-\err, %rax
  je .Lok_\@
  mov $\code, %r12d
  jmp .Lcleanup
.Lok_\@:
.endm

.macro SETOPT fd, level, option, value, size, code
  mov $SYS_setsockopt, %eax
  mov \fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $\size, %r8d
  syscall
  CHECK_ZERO \code
.endm

.macro SETOPT_NULL fd, level, option, size, code
  mov $SYS_setsockopt, %eax
  mov \fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  xor %r10d, %r10d
  mov $\size, %r8d
  syscall
  CHECK_ZERO \code
.endm

.macro SETOPT_ERR fd, level, option, value, size, err, code
  mov $SYS_setsockopt, %eax
  mov \fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $\size, %r8d
  syscall
  CHECK_ERR \err, \code
.endm

.macro GETOPT fd, level, option, value, capacity, code
  movl $\capacity, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov \fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  CHECK_ZERO \code
.endm

.macro GETOPT_NULL fd, level, option, capacity, code
  movl $\capacity, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov \fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  xor %r10d, %r10d
  lea optlen(%rip), %r8
  syscall
  CHECK_ZERO \code
.endm

.macro GETOPT_NULL_ERR fd, level, option, capacity, err, code
  movl $\capacity, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov \fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  xor %r10d, %r10d
  lea optlen(%rip), %r8
  syscall
  CHECK_ERR \err, \code
.endm

.section .text
_start:
  movl $-1, ipv4_fd(%rip)
  movl $-1, ipv6_fd(%rip)
  movl $-1, tcp_fd(%rip)

  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_UDP, %edx
  syscall
  test %rax, %rax
  js .Lfail_ipv4_socket
  mov %eax, ipv4_fd(%rip)

  mov $SYS_socket, %eax
  mov $AF_INET6, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_ipv6_socket
  mov %eax, ipv6_fd(%rip)

  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_STREAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_TCP, %edx
  syscall
  test %rax, %rax
  js .Lfail_tcp_socket
  mov %eax, tcp_fd(%rip)

  # Bind only this socket to the already existing loopback device.
  SETOPT ipv4_fd, SOL_SOCKET, SO_BINDTODEVICE, loopback_name, 3, 4
  GETOPT ipv4_fd, SOL_SOCKET, SO_BINDTODEVICE, device_out, 16, 5
  cmpl $3, optlen(%rip)
  jne .Lfail_device_length
  cmpb $'l', device_out(%rip)
  jne .Lfail_device_name
  cmpb $'o', device_out+1(%rip)
  jne .Lfail_device_name
  cmpb $0, device_out+2(%rip)
  jne .Lfail_device_name

  # A bound device requires IFNAMSIZ capacity, and this error leaves optlen
  # untouched. The socket is then unbound with a zero-length value.
  movl $8, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_BINDTODEVICE, %edx
  lea device_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  CHECK_ERR 22, 6
  cmpl $8, optlen(%rip)
  jne .Lfail_device_short_len
  SETOPT_NULL ipv4_fd, SOL_SOCKET, SO_BINDTODEVICE, 0, 7
  GETOPT_NULL ipv4_fd, SOL_SOCKET, SO_BINDTODEVICE, 0, 8
  cmpl $0, optlen(%rip)
  jne .Lfail_device_unbound_len

  # TCP_INFO returns the kernel's actual prefix length; a bad output pointer
  # still sees optlen committed first.
  GETOPT tcp_fd, IPPROTO_TCP, TCP_INFO, tcp_info_out, 512, 9
  cmpl $0, optlen(%rip)
  je .Lfail_tcp_info_empty
  cmpl $512, optlen(%rip)
  ja .Lfail_tcp_info_length
  GETOPT_NULL_ERR tcp_fd, IPPROTO_TCP, TCP_INFO, 8, 14, 10
  cmpl $8, optlen(%rip)
  jne .Lfail_tcp_info_fault_len

  # IPv4 multicast scalar values retain byte and integer getter semantics.
  SETOPT ipv4_fd, IPPROTO_IP, IP_MULTICAST_TTL, ttl_value, 1, 11
  GETOPT ipv4_fd, IPPROTO_IP, IP_MULTICAST_TTL, ttl_out, 4, 12
  cmpl $4, optlen(%rip)
  jne .Lfail_ttl_len
  cmpl $23, ttl_out(%rip)
  jne .Lfail_ttl_value
  SETOPT ipv4_fd, IPPROTO_IP, IP_MULTICAST_LOOP, loop_value, 1, 13
  GETOPT ipv4_fd, IPPROTO_IP, IP_MULTICAST_LOOP, loop_out, 1, 14
  cmpl $1, optlen(%rip)
  jne .Lfail_loop_len
  cmpb $1, loop_out(%rip)
  jne .Lfail_loop_value

  # IP_MULTICAST_IF supports in_addr, ip_mreq and ip_mreqn input widths.
  SETOPT ipv4_fd, IPPROTO_IP, IP_MULTICAST_IF, any_address, 4, 15
  GETOPT ipv4_fd, IPPROTO_IP, IP_MULTICAST_IF, multicast_address_out, 4, 16
  cmpl $4, optlen(%rip)
  jne .Lfail_multicast_if_len
  cmpl $0, multicast_address_out(%rip)
  jne .Lfail_multicast_if_value
  SETOPT ipv4_fd, IPPROTO_IP, IP_MULTICAST_IF, multicast_mreq, 8, 17
  SETOPT ipv4_fd, IPPROTO_IP, IP_MULTICAST_IF, multicast_mreqn, 12, 18

  # Membership short sizes fail before attempting to read the bad pointer.
  SETOPT_ERR ipv4_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, multicast_mreq, 7, 22, 19
  SETOPT ipv4_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, multicast_mreq, 8, 20
  SETOPT ipv4_fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, multicast_mreq, 8, 21
  SETOPT ipv4_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, multicast_mreqn, 12, 22
  SETOPT ipv4_fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, multicast_mreqn, 12, 23

  # IPv6 multicast integer options and 20-byte membership values.
  SETOPT ipv6_fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, ifindex_one, 4, 24
  GETOPT ipv6_fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, ipv6_if_out, 4, 25
  cmpl $4, optlen(%rip)
  jne .Lfail_ipv6_if_len
  cmpl $1, ipv6_if_out(%rip)
  jne .Lfail_ipv6_if_value
  SETOPT ipv6_fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, hops_value, 4, 26
  GETOPT ipv6_fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, hops_out, 4, 27
  cmpl $4, optlen(%rip)
  jne .Lfail_ipv6_hops_len
  cmpl $17, hops_out(%rip)
  jne .Lfail_ipv6_hops_value
  SETOPT ipv6_fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, loop_value, 4, 28
  GETOPT ipv6_fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, loop_out, 4, 29
  cmpl $4, optlen(%rip)
  jne .Lfail_ipv6_loop_len
  cmpl $1, loop_out(%rip)
  jne .Lfail_ipv6_loop_value
  SETOPT_ERR ipv6_fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, ipv6_mreq, 19, 22, 30
  SETOPT ipv6_fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, ipv6_mreq, 20, 31
  SETOPT ipv6_fd, IPPROTO_IPV6, IPV6_LEAVE_GROUP, ipv6_mreq, 20, 32

  mov $SYS_close, %eax
  mov ipv4_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  movl $-1, ipv4_fd(%rip)
  mov $SYS_close, %eax
  mov ipv6_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  movl $-1, ipv6_fd(%rip)
  mov $SYS_close, %eax
  mov tcp_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  movl $-1, tcp_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_ipv4_socket: mov $1, %r12d; jmp .Lcleanup
.Lfail_ipv6_socket: mov $2, %r12d; jmp .Lcleanup
.Lfail_tcp_socket:  mov $3, %r12d
.Lcleanup:
  mov ipv4_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_ipv6
  mov $SYS_close, %eax
  syscall
.Lcleanup_ipv6:
  mov ipv6_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_tcp
  mov $SYS_close, %eax
  syscall
.Lcleanup_tcp:
  mov tcp_fd(%rip), %edi
  test %edi, %edi
  js .Lexit_status
  mov $SYS_close, %eax
  syscall
.Lexit_status:
  mov %r12d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall

.Lfail_device_length: mov $33, %r12d; jmp .Lcleanup
.Lfail_device_name: mov $34, %r12d; jmp .Lcleanup
.Lfail_device_short_len: mov $35, %r12d; jmp .Lcleanup
.Lfail_device_unbound_len: mov $36, %r12d; jmp .Lcleanup
.Lfail_tcp_info_empty: mov $37, %r12d; jmp .Lcleanup
.Lfail_tcp_info_length: mov $38, %r12d; jmp .Lcleanup
.Lfail_tcp_info_fault_len: mov $39, %r12d; jmp .Lcleanup
.Lfail_ttl_len: mov $40, %r12d; jmp .Lcleanup
.Lfail_ttl_value: mov $41, %r12d; jmp .Lcleanup
.Lfail_loop_len: mov $42, %r12d; jmp .Lcleanup
.Lfail_loop_value: mov $43, %r12d; jmp .Lcleanup
.Lfail_multicast_if_len: mov $44, %r12d; jmp .Lcleanup
.Lfail_multicast_if_value: mov $45, %r12d; jmp .Lcleanup
.Lfail_ipv6_if_len: mov $46, %r12d; jmp .Lcleanup
.Lfail_ipv6_if_value: mov $47, %r12d; jmp .Lcleanup
.Lfail_ipv6_hops_len: mov $48, %r12d; jmp .Lcleanup
.Lfail_ipv6_hops_value: mov $49, %r12d; jmp .Lcleanup
.Lfail_ipv6_loop_len: mov $50, %r12d; jmp .Lcleanup
.Lfail_ipv6_loop_value: mov $51, %r12d; jmp .Lcleanup
.Lfail_close: mov $52, %r12d; jmp .Lcleanup
.size _start, .-_start

.section .rodata
success:
  .ascii "SOCKET_OPTIONS_MULTICAST_OK\n"
success_end:

.section .data
.balign 8
ipv4_fd: .long -1
ipv6_fd: .long -1
tcp_fd: .long -1
optlen: .long 0
loopback_name: .ascii "lo\0"
device_out: .zero 16
tcp_info_out: .zero 512
ttl_value: .byte 23
ttl_out: .long 0
loop_value: .byte 1
.balign 4
loop_out: .long 0
any_address: .long 0
multicast_address_out: .long 0
multicast_mreq:
  .long 0x0100ffef
  .long 0x0100007f
multicast_mreqn:
  .long 0x0100ffef
  .long 0
  .long 1
ifindex_one: .long 1
hops_value: .long 17
hops_out: .long 0
ipv6_if_out: .long 0
ipv6_mreq:
  .byte 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
  .long 1

.section .note.GNU-stack,"",@progbits
