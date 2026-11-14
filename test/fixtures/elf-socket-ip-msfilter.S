// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-ip-msfilter.S -o /tmp/elf-socket-ip-msfilter
// Run only inside the isolated FEX VM. The fixture uses loopback without
// sending multicast packets.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socket, 41
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_IP, 0
.equ IP_ADD_MEMBERSHIP, 35
.equ IP_MSFILTER, 41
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

.macro CHECK_EQ expected, label, code
  cmp $\expected, %rax
  je .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

.macro SETOPT option, value, size, label, code
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $\size, %r8d
  syscall
  CHECK_ZERO \label, \code
.endm

.macro GETOPT value, length, label, code
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_MSFILTER, %edx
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
  mov $17, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  # The fixed 16-byte header length is checked before optval is copied.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_MSFILTER, %edx
  movabs $-1, %r10
  mov $15, %r8d
  syscall
  CHECK_EQ -22, msfilter_short_length_fail, 2

  SETOPT IP_ADD_MEMBERSHIP, membership, 8, msfilter_membership_fail, 3
  SETOPT IP_MSFILTER, filter_set, 24, msfilter_set_fail, 4

  # A requested capacity of one source returns one source, the actual total
  # in imsf_numsrc, and the exact prefix length (16 + 4 bytes).
  movl $20, short_length(%rip)
  GETOPT filter_short, short_length, msfilter_get_prefix_fail, 5
  cmpl $20, short_length(%rip)
  je .Lprefix_length_ok
  FAIL msfilter_get_prefix_fail, 6
.Lprefix_length_ok:
  cmpl $2, filter_short+12(%rip)
  je .Lprefix_total_ok
  FAIL msfilter_get_prefix_fail, 7
.Lprefix_total_ok:
  cmpl $0x010200c0, filter_short+16(%rip)
  je .Lprefix_source_ok
  FAIL msfilter_get_prefix_fail, 8
.Lprefix_source_ok:

  # Requesting extra space still reports only the current source prefix and
  # keeps the total count separate from the returned optlen.
  movl $32, full_length(%rip)
  GETOPT filter_full, full_length, msfilter_get_full_fail, 9
  cmpl $24, full_length(%rip)
  je .Lfull_length_ok
  FAIL msfilter_get_full_fail, 10
.Lfull_length_ok:
  cmpl $2, filter_full+12(%rip)
  je .Lfull_total_ok
  FAIL msfilter_get_full_fail, 11
.Lfull_total_ok:
  cmpl $0x010200c0, filter_full+16(%rip)
  je .Lfull_first_ok
  FAIL msfilter_get_full_fail, 12
.Lfull_first_ok:
  cmpl $0x026433c6, filter_full+20(%rip)
  je .Lfull_second_ok
  FAIL msfilter_get_full_fail, 13
.Lfull_second_ok:

  # The length check for the source list follows the full header copy.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_MSFILTER, %edx
  lea filter_set(%rip), %r10
  mov $16, %r8d
  syscall
  CHECK_EQ -22, msfilter_short_array_fail, 14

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
  mov $7, %edi
  jmp .Lexit

.Lfail_socket: mov $1, %r12d; jmp .Lexit_status
.Lfail_close: mov $15, %r12d; jmp .Lcleanup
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
msfilter_short_length_fail:
  .ascii "MSFILTER_SHORT_LENGTH_FAIL\n"
msfilter_short_length_fail_end:
msfilter_membership_fail:
  .ascii "MSFILTER_MEMBERSHIP_FAIL\n"
msfilter_membership_fail_end:
msfilter_set_fail:
  .ascii "MSFILTER_SET_FAIL\n"
msfilter_set_fail_end:
msfilter_get_prefix_fail:
  .ascii "MSFILTER_GET_PREFIX_FAIL\n"
msfilter_get_prefix_fail_end:
msfilter_get_full_fail:
  .ascii "MSFILTER_GET_FULL_FAIL\n"
msfilter_get_full_fail_end:
msfilter_short_array_fail:
  .ascii "MSFILTER_SHORT_ARRAY_FAIL\n"
msfilter_short_array_fail_end:
success:
  .ascii "SOCKET_IP_MSFILTER_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1

# 239.255.42.42 on loopback, plus two documentation-only source addresses.
membership:
  .long 0x2a2affef
  .long 0x0100007f

# Native x86-64 ip_msfilter header (16 bytes), followed by two source words.
filter_set:
  .long 0x2a2affef
  .long 0x0100007f
  .long MCAST_INCLUDE
  .long 2
  .long 0x010200c0
  .long 0x026433c6

# The getsockopt input asks for a one-entry prefix.
filter_short:
  .long 0x2a2affef
  .long 0x0100007f
  .long MCAST_INCLUDE
  .long 1
  .long 0
short_length: .long 0

# Four-entry capacity, enough for the query but larger than the actual list.
filter_full:
  .long 0x2a2affef
  .long 0x0100007f
  .long MCAST_INCLUDE
  .long 4
  .long 0, 0, 0, 0
full_length: .long 0

.section .note.GNU-stack,"",@progbits
