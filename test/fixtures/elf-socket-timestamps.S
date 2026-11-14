// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-timestamps.S -o /tmp/elf-socket-timestamps
// Uses only loopback UDP. Run under the isolated FEX VM, not on the host.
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
.equ SYS_recvmsg, 47
.equ SYS_exit, 60

.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_UDP, 17
.equ SOL_SOCKET, 1
.equ SO_RCVTIMEO_OLD, 20
.equ SO_TIMESTAMP_OLD, 29
.equ SO_TIMESTAMPNS_OLD, 35
.equ SO_TIMESTAMPING_OLD, 37
.equ SO_TIMESTAMP_NEW, 63
.equ SO_TIMESTAMPNS_NEW, 64
.equ SO_TIMESTAMPING_NEW, 65
.equ SOF_TIMESTAMPING_RX_SOFTWARE, 8
.equ SOF_TIMESTAMPING_SOFTWARE, 16

.macro FAIL code
  mov $\code, %r12d
  jmp .Lcleanup
.endm

.macro CHECK_ZERO code
  test %rax, %rax
  jz .Lok_\@
  FAIL \code
.Lok_\@:
.endm

.macro CHECK_EQ expected, code
  cmp $\expected, %rax
  je .Lok_\@
  FAIL \code
.Lok_\@:
.endm

.macro SET_TIMESTAMP option, value, code
  mov $SYS_setsockopt, %eax
  mov recv_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_ZERO \code
.endm

.macro SET_TIMESTAMPING option, optlen, code
  mov $SYS_setsockopt, %eax
  mov recv_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $\option, %edx
  lea timestamping_flags(%rip), %r10
  mov $\optlen, %r8d
  syscall
  CHECK_ZERO \code
.endm

.macro RUN_TIMESTAMP option, value, expected_type, expected_len, subsecond_max, base
  SET_TIMESTAMP \option, \value, \base

  mov $SYS_sendto, %eax
  mov send_fd(%rip), %edi
  lea payload(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  lea destination(%rip), %r8
  mov $16, %r9d
  syscall
  CHECK_EQ 1, (\base + 1)

  movq $128, receive_message+40(%rip)
  movl $0, receive_message+48(%rip)
  mov $SYS_recvmsg, %eax
  mov recv_fd(%rip), %edi
  lea receive_message(%rip), %rsi
  xor %edx, %edx
  syscall
  CHECK_EQ 1, (\base + 2)

  cmpq $\expected_len, receive_message+40(%rip)
  je .Lcontrol_len_ok_\@
  FAIL (\base + 3)
.Lcontrol_len_ok_\@:
  cmpq $\expected_len, control(%rip)
  je .Lheader_len_ok_\@
  FAIL (\base + 4)
.Lheader_len_ok_\@:
  cmpl $SOL_SOCKET, control+8(%rip)
  je .Llevel_ok_\@
  FAIL (\base + 5)
.Llevel_ok_\@:
  cmpl $\expected_type, control+12(%rip)
  je .Ltype_ok_\@
  FAIL (\base + 6)
.Ltype_ok_\@:
  cmpq $0, control+16(%rip)
  jg .Lseconds_ok_\@
  FAIL (\base + 7)
.Lseconds_ok_\@:
  cmpq $\subsecond_max, control+24(%rip)
  jb .Lsubsecond_ok_\@
  FAIL (\base + 8)
.Lsubsecond_ok_\@:
.endm

.macro RUN_TIMESTAMPING option, expected_type, base, setlen
  SET_TIMESTAMPING \option, \setlen, \base

  // Both OLD and NEW getters expose an 8-byte prefix on this x86-64 guest.
  movl $8, timestamping_length(%rip)
  mov $SYS_getsockopt, %eax
  mov recv_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $\option, %edx
  lea timestamping_result(%rip), %r10
  lea timestamping_length(%rip), %r8
  syscall
  CHECK_ZERO (\base + 9)
  cmpl $8, timestamping_length(%rip)
  je .Ltimestamping_getlen_ok_\@
  FAIL (\base + 10)
.Ltimestamping_getlen_ok_\@:
  cmpl $24, timestamping_result(%rip)
  je .Ltimestamping_getflags_ok_\@
  FAIL (\base + 11)
.Ltimestamping_getflags_ok_\@:
  cmpl $0, timestamping_result+4(%rip)
  je .Ltimestamping_getphc_ok_\@
  FAIL (\base + 12)
.Ltimestamping_getphc_ok_\@:

  mov $SYS_sendto, %eax
  mov send_fd(%rip), %edi
  lea payload(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  lea destination(%rip), %r8
  mov $16, %r9d
  syscall
  CHECK_EQ 1, (\base + 1)

  movq $128, receive_message+40(%rip)
  movl $0, receive_message+48(%rip)
  mov $SYS_recvmsg, %eax
  mov recv_fd(%rip), %edi
  lea receive_message(%rip), %rsi
  xor %edx, %edx
  syscall
  CHECK_EQ 1, (\base + 2)

  cmpq $64, receive_message+40(%rip)
  je .Ltimestamping_control_len_ok_\@
  FAIL (\base + 3)
.Ltimestamping_control_len_ok_\@:
  cmpq $64, control(%rip)
  je .Ltimestamping_header_len_ok_\@
  FAIL (\base + 4)
.Ltimestamping_header_len_ok_\@:
  cmpl $SOL_SOCKET, control+8(%rip)
  je .Ltimestamping_level_ok_\@
  FAIL (\base + 5)
.Ltimestamping_level_ok_\@:
  cmpl $\expected_type, control+12(%rip)
  je .Ltimestamping_type_ok_\@
  FAIL (\base + 6)
.Ltimestamping_type_ok_\@:
  cmpq $0, control+16(%rip)
  jg .Ltimestamping_seconds_ok_\@
  FAIL (\base + 7)
.Ltimestamping_seconds_ok_\@:
  cmpq $1000000000, control+24(%rip)
  jb .Ltimestamping_subsecond_ok_\@
  FAIL (\base + 8)
.Ltimestamping_subsecond_ok_\@:
.endm

.section .text
_start:
  movl $-1, recv_fd(%rip)
  movl $-1, send_fd(%rip)
  // This no-CRT static PIE has no startup relocator. Materialize the nested
  // guest pointers in msghdr/iovec with RIP-relative addresses at runtime.
  lea received_payload(%rip), %rax
  mov %rax, receive_iovec(%rip)
  lea receive_iovec(%rip), %rax
  mov %rax, receive_message+16(%rip)
  lea control(%rip), %rax
  mov %rax, receive_message+32(%rip)

  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_UDP, %edx
  syscall
  test %rax, %rax
  js .Lfail_recv_socket
  mov %eax, recv_fd(%rip)

  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_UDP, %edx
  syscall
  test %rax, %rax
  js .Lfail_send_socket
  mov %eax, send_fd(%rip)

  mov $SYS_bind, %eax
  mov recv_fd(%rip), %edi
  lea bind_address(%rip), %rsi
  mov $16, %edx
  syscall
  CHECK_ZERO 3

  movl $16, address_length(%rip)
  mov $SYS_getsockname, %eax
  mov recv_fd(%rip), %edi
  lea destination(%rip), %rsi
  lea address_length(%rip), %rdx
  syscall
  CHECK_ZERO 4

  // Bound recvmsg so a missing loopback packet cannot hang the test.
  mov $SYS_setsockopt, %eax
  mov recv_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_RCVTIMEO_OLD, %edx
  lea receive_timeout(%rip), %r10
  mov $16, %r8d
  syscall
  CHECK_ZERO 5

  // OLD and NEW timeval control payloads are both 16 bytes on x86-64/Wasm64.
  RUN_TIMESTAMP SO_TIMESTAMP_OLD, timestamp_on, SO_TIMESTAMP_OLD, 32, 1000000, 10
  RUN_TIMESTAMP SO_TIMESTAMP_NEW, timestamp_on, SO_TIMESTAMP_NEW, 32, 1000000, 20

  // Nanosecond options preserve the 16-byte time64 layout and use distinct
  // OLD/NEW cmsg types.
  RUN_TIMESTAMP SO_TIMESTAMPNS_OLD, timestamp_on, SO_TIMESTAMPNS_OLD, 32, 1000000000, 30
  RUN_TIMESTAMP SO_TIMESTAMPNS_NEW, timestamp_on, SO_TIMESTAMPNS_NEW, 32, 1000000000, 40

  // Software RX flags make loopback generate the timestamping control message.
  // Disable ordinary timestamps so every receive has exactly one cmsg.
  movl $0, timestamp_off(%rip)
  SET_TIMESTAMP SO_TIMESTAMP_OLD, timestamp_off, 50
  SET_TIMESTAMP SO_TIMESTAMPNS_OLD, timestamp_off, 51
  RUN_TIMESTAMPING SO_TIMESTAMPING_OLD, SO_TIMESTAMPING_OLD, 60, 8
  RUN_TIMESTAMPING SO_TIMESTAMPING_NEW, SO_TIMESTAMPING_NEW, 80, 4

  mov $SYS_close, %eax
  mov recv_fd(%rip), %edi
  syscall
  CHECK_ZERO 80
  movl $-1, recv_fd(%rip)
  mov $SYS_close, %eax
  mov send_fd(%rip), %edi
  syscall
  CHECK_ZERO 81
  movl $-1, send_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_recv_socket: mov $1, %r12d; jmp .Lcleanup
.Lfail_send_socket: mov $2, %r12d
.Lcleanup:
  mov recv_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_send
  mov $SYS_close, %eax
  syscall
.Lcleanup_send:
  mov send_fd(%rip), %edi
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
success:
  .ascii "SOCKET_TIMESTAMPS_OK\n"
success_end:
payload:
  .ascii "t"

.section .data
.balign 8
recv_fd: .long -1
send_fd: .long -1
timestamp_on: .long 1
timestamp_off: .long 0
timestamping_flags: .long (SOF_TIMESTAMPING_SOFTWARE|SOF_TIMESTAMPING_RX_SOFTWARE)
  .long 0
timestamping_length: .long 8
timestamping_result: .zero 8
address_length: .long 16
receive_timeout: .quad 1
  .quad 0
bind_address:
  .short AF_INET
  .short 0
  .long 0x0100007f
  .zero 8
destination:
  .zero 16
receive_iovec:
  .quad received_payload
  .quad 1
receive_message:
  .quad 0
  .long 0
  .long 0
  .quad receive_iovec
  .quad 1
  .quad control
  .quad 128
  .long 0
  .long 0
control:
  .zero 128
received_payload:
  .byte 0

.section .note.GNU-stack,"",@progbits
