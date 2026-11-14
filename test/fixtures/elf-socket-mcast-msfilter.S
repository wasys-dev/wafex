// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-mcast-msfilter.S -o /tmp/elf-socket-mcast-msfilter
// Run only inside the isolated FEX VM. The fixture joins loopback groups and
// changes only per-socket source filters; it does not send multicast packets.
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
.equ IP_ADD_MEMBERSHIP, 35
.equ IPV6_JOIN_GROUP, 20
.equ MCAST_MSFILTER, 48
.equ MCAST_INCLUDE, 1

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

.macro SETOPT level, option, value, size, label, code
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $\level, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $\size, %r8d
  syscall
  CHECK_ZERO \label, \code
.endm

.macro GETOPT level, value, length, label, code
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $\level, %esi
  mov $MCAST_MSFILTER, %edx
  lea \value(%rip), %r10
  lea \length(%rip), %r8
  syscall
  CHECK_ZERO \label, \code
.endm

_start:
  movl $-1, socket_fd(%rip)
  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $17, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket_v4
  mov %eax, socket_fd(%rip)

  SETOPT IPPROTO_IP, IP_ADD_MEMBERSHIP, v4_membership, 8, mcast_v4_join_fail, 2
  SETOPT IPPROTO_IP, MCAST_MSFILTER, v4_filter_set, 400, mcast_v4_set_fail, 3

  # A one-source result prefix carries the full total in gf_numsrc.
  movl $272, v4_prefix_length(%rip)
  GETOPT IPPROTO_IP, v4_filter_prefix, v4_prefix_length, mcast_v4_get_prefix_fail, 4
  cmpl $272, v4_prefix_length(%rip)
  je .Lv4_prefix_length_ok
  FAIL mcast_v4_get_prefix_fail, 5
.Lv4_prefix_length_ok:
  cmpl $2, v4_filter_prefix+140(%rip)
  je .Lv4_prefix_count_ok
  FAIL mcast_v4_get_prefix_fail, 6
.Lv4_prefix_count_ok:
  cmpl $0x010200c0, v4_filter_prefix+148(%rip)
  je .Lv4_prefix_source_ok
  FAIL mcast_v4_get_prefix_fail, 7
.Lv4_prefix_source_ok:

  movl $400, v4_full_length(%rip)
  GETOPT IPPROTO_IP, v4_filter_full, v4_full_length, mcast_v4_get_full_fail, 8
  cmpl $400, v4_full_length(%rip)
  je .Lv4_full_length_ok
  FAIL mcast_v4_get_full_fail, 9
.Lv4_full_length_ok:
  cmpl $2, v4_filter_full+140(%rip)
  je .Lv4_full_count_ok
  FAIL mcast_v4_get_full_fail, 10
.Lv4_full_count_ok:
  cmpl $0x026433c6, v4_filter_full+276(%rip)
  je .Lv4_full_source_ok
  FAIL mcast_v4_get_full_fail, 11
.Lv4_full_source_ok:

  mov $SYS_close, %eax
  mov socket_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_v4

  mov $SYS_socket, %eax
  mov $AF_INET6, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $17, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket_v6
  mov %eax, socket_fd(%rip)

  SETOPT IPPROTO_IPV6, IPV6_JOIN_GROUP, v6_membership, 20, mcast_v6_join_fail, 12
  SETOPT IPPROTO_IPV6, MCAST_MSFILTER, v6_filter_set, 272, mcast_v6_set_fail, 13

  movl $272, v6_filter_length(%rip)
  GETOPT IPPROTO_IPV6, v6_filter_get, v6_filter_length, mcast_v6_get_fail, 14
  cmpl $272, v6_filter_length(%rip)
  je .Lv6_length_ok
  FAIL mcast_v6_get_fail, 15
.Lv6_length_ok:
  cmpl $1, v6_filter_get+140(%rip)
  je .Lv6_count_ok
  FAIL mcast_v6_get_fail, 16
.Lv6_count_ok:
  cmpl $10, v6_filter_get+144(%rip)
  je .Lv6_source_family_ok
  FAIL mcast_v6_get_fail, 17
.Lv6_source_family_ok:
  cmpb $0x20, v6_filter_get+152(%rip)
  je .Lv6_source_ok
  FAIL mcast_v6_get_fail, 18
.Lv6_source_ok:

  mov $SYS_close, %eax
  mov socket_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_v6
  movl $-1, socket_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lfail_socket_v4: mov $1, %r12d; jmp .Lexit_status
.Lfail_close_v4: mov $19, %r12d; jmp .Lcleanup
.Lfail_socket_v6: mov $20, %r12d; jmp .Lcleanup
.Lfail_close_v6: mov $21, %r12d; jmp .Lcleanup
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
mcast_v4_join_fail:
  .ascii "MCAST_V4_JOIN_FAIL\n"
mcast_v4_join_fail_end:
mcast_v4_set_fail:
  .ascii "MCAST_V4_SET_FAIL\n"
mcast_v4_set_fail_end:
mcast_v4_get_prefix_fail:
  .ascii "MCAST_V4_GET_PREFIX_FAIL\n"
mcast_v4_get_prefix_fail_end:
mcast_v4_get_full_fail:
  .ascii "MCAST_V4_GET_FULL_FAIL\n"
mcast_v4_get_full_fail_end:
mcast_v6_join_fail:
  .ascii "MCAST_V6_JOIN_FAIL\n"
mcast_v6_join_fail_end:
mcast_v6_set_fail:
  .ascii "MCAST_V6_SET_FAIL\n"
mcast_v6_set_fail_end:
mcast_v6_get_fail:
  .ascii "MCAST_V6_GET_FAIL\n"
mcast_v6_get_fail_end:
success:
  .ascii "SOCKET_MCAST_MSFILTER_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1

v4_membership:
  .long 0x2b2affef
  .long 0x0100007f

# Native group_filter: interface@0, sockaddr_storage@8, mode@136,
# numsrc@140, sources@144. The source records are sockaddr_storage-sized.
v4_filter_set:
  .long 1
  .long 0
  .short AF_INET
  .short 0
  .long 0x2b2affef
  .zero 120
  .long MCAST_INCLUDE
  .long 2
  .short AF_INET
  .short 0
  .long 0x010200c0
  .zero 120
  .short AF_INET
  .short 0
  .long 0x026433c6
  .zero 120

v4_filter_prefix:
  .long 1
  .long 0
  .short AF_INET
  .short 0
  .long 0x2b2affef
  .zero 120
  .long 0
  .long 1
  .zero 128
v4_prefix_length: .long 0

v4_filter_full:
  .long 1
  .long 0
  .short AF_INET
  .short 0
  .long 0x2b2affef
  .zero 120
  .long 0
  .long 2
  .zero 256
v4_full_length: .long 0

v6_membership:
  .byte 0xff, 0x02
  .zero 12
  .byte 0x12, 0x34
  .long 1

v6_filter_set:
  .long 1
  .long 0
  .short AF_INET6
  .short 0
  .long 0
  .byte 0xff, 0x02
  .zero 12
  .byte 0x12, 0x34
  .long 1
  .zero 100
  .long MCAST_INCLUDE
  .long 1
  .short AF_INET6
  .short 0
  .long 0
  .byte 0x20, 0x01, 0x0d, 0xb8
  .zero 11
  .byte 1
  .long 0
  .zero 100

v6_filter_get:
  .long 1
  .long 0
  .short AF_INET6
  .short 0
  .long 0
  .byte 0xff, 0x02
  .zero 12
  .byte 0x12, 0x34
  .long 1
  .zero 100
  .long 0
  .long 1
  .zero 128
v6_filter_length: .long 0

.section .note.GNU-stack,"",@progbits
