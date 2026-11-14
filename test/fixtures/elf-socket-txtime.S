// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-txtime.S -o /tmp/elf-socket-txtime
// Exercises the owned SO_TXTIME option payload through a UDP socket. It does
// not send timed packets or claim qdisc scheduling support.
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
.equ IPPROTO_UDP, 17
.equ SOL_SOCKET, 1
.equ SO_TXTIME, 61
.equ CLOCK_MONOTONIC, 1
.equ SOF_TXTIME_DEADLINE_MODE, 1
.equ SOF_TXTIME_REPORT_ERRORS, 2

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

_start:
  movl $-1, socket_fd(%rip)

  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_UDP, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  # SO_TXTIME requires exactly the eight-byte x86 sock_txtime payload.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_TXTIME, %edx
  lea txtime(%rip), %r10
  mov $8, %r8d
  syscall
  CHECK_ZERO txtime_set_fail, 2

  # The kernel owns validation of clock IDs and flags. CLOCK_MONOTONIC plus
  # the two defined flags is valid without CAP_NET_ADMIN.
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_TXTIME, %edx
  lea txtime_result(%rip), %r10
  movl $8, txtime_length(%rip)
  lea txtime_length(%rip), %r8
  syscall
  CHECK_ZERO txtime_get_fail, 3
  cmpl $8, txtime_length(%rip)
  jne .Lfail_get_length
  cmpl $CLOCK_MONOTONIC, txtime_result(%rip)
  jne .Lfail_get_value
  cmpl $(SOF_TXTIME_DEADLINE_MODE|SOF_TXTIME_REPORT_ERRORS), txtime_result+4(%rip)
  jne .Lfail_get_value

  # A getter with a four-byte capacity copies only clockid and returns that
  # exact length, leaving the unrequested flags word untouched.
  movl $0xdeadbeef, txtime_short_result+4(%rip)
  movl $4, txtime_short_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_TXTIME, %edx
  lea txtime_short_result(%rip), %r10
  lea txtime_short_length(%rip), %r8
  syscall
  CHECK_ZERO txtime_short_get_fail, 4
  cmpl $4, txtime_short_length(%rip)
  jne .Lfail_get_length
  cmpl $CLOCK_MONOTONIC, txtime_short_result(%rip)
  jne .Lfail_get_value
  cmpl $0xdeadbeef, txtime_short_result+4(%rip)
  jne .Lfail_short_tail

  # Setter length is exact, rather than a minimum-size prefix.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_TXTIME, %edx
  lea txtime(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_EQ -22, txtime_short_set_fail, 5

  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_TXTIME, %edx
  lea txtime(%rip), %r10
  mov $12, %r8d
  syscall
  CHECK_EQ -22, txtime_long_set_fail, 6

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

.Lfail_socket:             mov $1, %r12d; jmp .Lexit_status
.Lfail_get_length:         mov $7, %r12d; jmp .Lcleanup
.Lfail_get_value:          mov $8, %r12d; jmp .Lcleanup
.Lfail_short_tail:         mov $9, %r12d; jmp .Lcleanup
.Lfail_close:              mov $10, %r12d; jmp .Lexit_status
.Lfail_token:              mov $11, %r12d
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
txtime_set_fail:       .ascii "TXTIME_SET_FAIL\n"
txtime_set_fail_end:
txtime_get_fail:       .ascii "TXTIME_GET_FAIL\n"
txtime_get_fail_end:
txtime_short_get_fail: .ascii "TXTIME_SHORT_GET_FAIL\n"
txtime_short_get_fail_end:
txtime_short_set_fail: .ascii "TXTIME_SHORT_SET_FAIL\n"
txtime_short_set_fail_end:
txtime_long_set_fail:  .ascii "TXTIME_LONG_SET_FAIL\n"
txtime_long_set_fail_end:
success:               .ascii "SOCKET_TXTIME_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1
txtime:
  .long CLOCK_MONOTONIC
  .long (SOF_TXTIME_DEADLINE_MODE|SOF_TXTIME_REPORT_ERRORS)
txtime_result: .long 0, 0
txtime_length: .long 0
txtime_short_result: .long 0, 0
txtime_short_length: .long 0

.section .note.GNU-stack,"",@progbits
