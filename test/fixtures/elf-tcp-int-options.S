// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-tcp-int-options.S -o /tmp/elf-tcp-int-options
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
.equ SOCK_STREAM, 1
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_TCP, 6
.equ TCP_USER_TIMEOUT, 18
.equ TCP_NOTSENT_LOWAT, 25
.equ TCP_FASTOPEN_CONNECT, 30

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

.macro SETOPT option, value, length, label, code
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $\length, %r8d
  syscall
  CHECK_ZERO \label, \code
.endm

.macro GETOPT option, value, length, label, code
  movl $4, \length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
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
  movl $-1, socket_fd(%rip)
  mov $SYS_socket, %eax
  mov $(AF_INET), %edi
  mov $(SOCK_STREAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_TCP, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  SETOPT TCP_USER_TIMEOUT, user_timeout_set, 4, tcp_user_timeout_set_fail, 2
  GETOPT TCP_USER_TIMEOUT, user_timeout_get, user_timeout_len, tcp_user_timeout_get_fail, 3
  CHECK_VALUE user_timeout_get, 1234, tcp_user_timeout_value_fail, 4
  cmpl $4, user_timeout_len(%rip)
  jne .Lfail_user_timeout_length

  SETOPT TCP_NOTSENT_LOWAT, notsent_lowat_set, 4, tcp_notsent_lowat_set_fail, 6
  GETOPT TCP_NOTSENT_LOWAT, notsent_lowat_get, notsent_lowat_len, tcp_notsent_lowat_get_fail, 7
  CHECK_VALUE notsent_lowat_get, 65536, tcp_notsent_lowat_value_fail, 8
  cmpl $4, notsent_lowat_len(%rip)
  jne .Lfail_notsent_lowat_length

  # This fixture expects the test kernel's TCP_FASTOPEN client bit to be
  # enabled. Invalid values are rejected before that feature-state check.
  SETOPT TCP_FASTOPEN_CONNECT, fastopen_connect_set, 4, tcp_fastopen_connect_set_fail, 10
  GETOPT TCP_FASTOPEN_CONNECT, fastopen_connect_get, fastopen_connect_len, tcp_fastopen_connect_get_fail, 11
  CHECK_VALUE fastopen_connect_get, 1, tcp_fastopen_connect_value_fail, 12
  cmpl $4, fastopen_connect_len(%rip)
  jne .Lfail_fastopen_connect_length

  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_FASTOPEN_CONNECT, %edx
  lea invalid_fastopen_connect(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_EQ -22, tcp_fastopen_invalid_value_fail, 14

  # TCP integer setters reject a short optlen before reading optval.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_USER_TIMEOUT, %edx
  movabs $-1, %r10
  mov $3, %r8d
  syscall
  CHECK_EQ -22, tcp_user_timeout_short_length_fail, 16

  # Integer getters return the caller's short prefix and its exact length.
  movl $2, short_get_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_USER_TIMEOUT, %edx
  lea short_get_value(%rip), %r10
  lea short_get_length(%rip), %r8
  syscall
  CHECK_ZERO tcp_user_timeout_short_get_fail, 17
  cmpl $2, short_get_length(%rip)
  jne .Lfail_short_get_length
  cmpw $1234, short_get_value(%rip)
  jne .Lfail_short_get_value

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

.Lfail_socket:
  FAIL socket_fail, 1
.Lfail_user_timeout_length:
  FAIL tcp_user_timeout_length_fail, 5
.Lfail_notsent_lowat_length:
  FAIL tcp_notsent_lowat_length_fail, 9
.Lfail_fastopen_connect_length:
  FAIL tcp_fastopen_connect_length_fail, 13
.Lfail_short_get_length:
  FAIL tcp_user_timeout_short_get_length_fail, 18
.Lfail_short_get_value:
  FAIL tcp_user_timeout_short_get_value_fail, 19
.Lfail_close:
  FAIL close_fail, 15
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
socket_fail: .ascii "SOCKET_FAIL\n"
socket_fail_end:
tcp_user_timeout_set_fail: .ascii "TCP_USER_TIMEOUT_SET_FAIL\n"
tcp_user_timeout_set_fail_end:
tcp_user_timeout_get_fail: .ascii "TCP_USER_TIMEOUT_GET_FAIL\n"
tcp_user_timeout_get_fail_end:
tcp_user_timeout_value_fail: .ascii "TCP_USER_TIMEOUT_VALUE_FAIL\n"
tcp_user_timeout_value_fail_end:
tcp_user_timeout_length_fail: .ascii "TCP_USER_TIMEOUT_LENGTH_FAIL\n"
tcp_user_timeout_length_fail_end:
tcp_notsent_lowat_set_fail: .ascii "TCP_NOTSENT_LOWAT_SET_FAIL\n"
tcp_notsent_lowat_set_fail_end:
tcp_notsent_lowat_get_fail: .ascii "TCP_NOTSENT_LOWAT_GET_FAIL\n"
tcp_notsent_lowat_get_fail_end:
tcp_notsent_lowat_value_fail: .ascii "TCP_NOTSENT_LOWAT_VALUE_FAIL\n"
tcp_notsent_lowat_value_fail_end:
tcp_notsent_lowat_length_fail: .ascii "TCP_NOTSENT_LOWAT_LENGTH_FAIL\n"
tcp_notsent_lowat_length_fail_end:
tcp_fastopen_connect_set_fail: .ascii "TCP_FASTOPEN_CONNECT_SET_FAIL\n"
tcp_fastopen_connect_set_fail_end:
tcp_fastopen_connect_get_fail: .ascii "TCP_FASTOPEN_CONNECT_GET_FAIL\n"
tcp_fastopen_connect_get_fail_end:
tcp_fastopen_connect_value_fail: .ascii "TCP_FASTOPEN_CONNECT_VALUE_FAIL\n"
tcp_fastopen_connect_value_fail_end:
tcp_fastopen_connect_length_fail: .ascii "TCP_FASTOPEN_CONNECT_LENGTH_FAIL\n"
tcp_fastopen_connect_length_fail_end:
tcp_fastopen_invalid_value_fail: .ascii "TCP_FASTOPEN_INVALID_VALUE_FAIL\n"
tcp_fastopen_invalid_value_fail_end:
tcp_user_timeout_short_length_fail: .ascii "TCP_USER_TIMEOUT_SHORT_LENGTH_FAIL\n"
tcp_user_timeout_short_length_fail_end:
tcp_user_timeout_short_get_fail: .ascii "TCP_USER_TIMEOUT_SHORT_GET_FAIL\n"
tcp_user_timeout_short_get_fail_end:
tcp_user_timeout_short_get_length_fail: .ascii "TCP_USER_TIMEOUT_SHORT_GET_LENGTH_FAIL\n"
tcp_user_timeout_short_get_length_fail_end:
tcp_user_timeout_short_get_value_fail: .ascii "TCP_USER_TIMEOUT_SHORT_GET_VALUE_FAIL\n"
tcp_user_timeout_short_get_value_fail_end:
close_fail: .ascii "CLOSE_FAIL\n"
close_fail_end:
success: .ascii "SOCKET_TCP_INT_OPTIONS_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1
user_timeout_set: .long 1234
user_timeout_get: .long 0
user_timeout_len: .long 0
notsent_lowat_set: .long 65536
notsent_lowat_get: .long 0
notsent_lowat_len: .long 0
fastopen_connect_set: .long 1
fastopen_connect_get: .long 0
fastopen_connect_len: .long 0
invalid_fastopen_connect: .long 2
short_get_value: .long 0
short_get_length: .long 0

.section .note.GNU-stack,"",@progbits
