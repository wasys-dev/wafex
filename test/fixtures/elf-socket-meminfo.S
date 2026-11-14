// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-meminfo.S -o /tmp/elf-socket-meminfo
// Run only in the isolated FEX VM. The fixture checks dynamic socket memory
// snapshots without assuming host buffer sizes or queue accounting constants.
.global _start
.type _start,@function

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_socketpair, 53
.equ SYS_getsockopt, 55
.equ SYS_exit, 60

.equ AF_UNIX, 1
.equ SOCK_STREAM, 1
.equ SOCK_CLOEXEC, 0x80000
.equ SOL_SOCKET, 1
.equ SO_MEMINFO, 55
.equ SO_MEMINFO_RCVBUF, 1
.equ SO_MEMINFO_SNDBUF, 3
.equ SO_MEMINFO_VARS, 9
.equ SO_MEMINFO_BYTES, SO_MEMINFO_VARS * 4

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
  // File/socket validation precedes reading optlen, so this must be EBADF.
  mov $SYS_getsockopt, %eax
  mov $-1, %edi
  mov $SOL_SOCKET, %esi
  mov $SO_MEMINFO, %edx
  movabs $-1, %r10
  movabs $-1, %r8
  syscall
  CHECK_EQ -9, meminfo_bad_fd_fail, 1

  mov $SYS_socketpair, %eax
  mov $AF_UNIX, %edi
  mov $(SOCK_STREAM | SOCK_CLOEXEC), %esi
  xor %edx, %edx
  lea socket_fds(%rip), %r10
  syscall
  CHECK_ZERO meminfo_socketpair_fail, 2

  // A zero-length request succeeds without touching optval or reading a
  // machine-specific resource value.
  movl $0, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_MEMINFO, %edx
  movabs $-1, %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO meminfo_zero_capacity_fail, 3
  cmpl $0, option_length(%rip)
  je .Lzero_capacity_ok
  FAIL meminfo_zero_capacity_fail, 4
.Lzero_capacity_ok:

  // The generic kernel entry rejects negative int lengths before the option
  // handler and leaves both outputs untouched.
  movl $-1, option_length(%rip)
  movl $0x13579bdf, marker(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_MEMINFO, %edx
  lea marker(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_EQ -22, meminfo_negative_length_fail, 5
  cmpl $-1, option_length(%rip)
  je .Lnegative_length_ok
  FAIL meminfo_negative_length_fail, 6
.Lnegative_length_ok:
  cmpl $0x13579bdf, marker(%rip)
  je .Lnegative_outputs_ok
  FAIL meminfo_negative_length_fail, 7
.Lnegative_outputs_ok:

  // Capture both endpoints before traffic. The nine u32 fields and their
  // length come from the Linux SK_MEMINFO_VARS ABI.
  movl $SO_MEMINFO_BYTES, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_MEMINFO, %edx
  lea before_sender(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO meminfo_full_fail, 8
  cmpl $SO_MEMINFO_BYTES, option_length(%rip)
  je .Lsender_snapshot_ok
  FAIL meminfo_full_fail, 9
.Lsender_snapshot_ok:

  movl $SO_MEMINFO_BYTES, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds+4(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_MEMINFO, %edx
  lea before_receiver(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO meminfo_full_fail, 10
  cmpl $SO_MEMINFO_BYTES, option_length(%rip)
  je .Lreceiver_snapshot_ok
  FAIL meminfo_full_fail, 11
.Lreceiver_snapshot_ok:

  // Five bytes verifies the kernel's truncated-prefix behavior, including a
  // partial final u32, without assuming the values themselves.
  movl $5, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_MEMINFO, %edx
  lea short_prefix(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO meminfo_short_prefix_fail, 12
  cmpl $5, option_length(%rip)
  je .Lshort_length_ok
  FAIL meminfo_short_prefix_fail, 13
.Lshort_length_ok:
  mov before_sender(%rip), %eax
  cmp %eax, short_prefix(%rip)
  je .Lshort_word_ok
  FAIL meminfo_short_prefix_fail, 14
.Lshort_word_ok:
  movzbl before_sender+4(%rip), %eax
  cmpb %al, short_prefix+4(%rip)
  je .Lshort_prefix_ok
  FAIL meminfo_short_prefix_fail, 15
.Lshort_prefix_ok:

  // Send a byte, observe the receiving socket before and after consuming it,
  // and check only that kernel-reported buffer limits remain self-consistent.
  mov $SYS_write, %eax
  mov socket_fds(%rip), %edi
  lea payload(%rip), %rsi
  mov $1, %edx
  syscall
  CHECK_EQ 1, meminfo_send_fail, 16

  movl $SO_MEMINFO_BYTES, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds+4(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_MEMINFO, %edx
  lea pending_receiver(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO meminfo_after_send_fail, 17
  cmpl $SO_MEMINFO_BYTES, option_length(%rip)
  je .Lpending_snapshot_ok
  FAIL meminfo_after_send_fail, 18
.Lpending_snapshot_ok:
  mov before_receiver+SO_MEMINFO_RCVBUF*4(%rip), %eax
  cmp %eax, pending_receiver+SO_MEMINFO_RCVBUF*4(%rip)
  je .Lpending_rcvbuf_ok
  FAIL meminfo_values_fail, 19
.Lpending_rcvbuf_ok:
  mov before_receiver+SO_MEMINFO_SNDBUF*4(%rip), %eax
  cmp %eax, pending_receiver+SO_MEMINFO_SNDBUF*4(%rip)
  je .Lpending_sndbuf_ok
  FAIL meminfo_values_fail, 20
.Lpending_sndbuf_ok:

  mov $SYS_read, %eax
  mov socket_fds+4(%rip), %edi
  lea received_byte(%rip), %rsi
  mov $1, %edx
  syscall
  CHECK_EQ 1, meminfo_recv_fail, 21
  movzbl payload(%rip), %eax
  cmpb %al, received_byte(%rip)
  je .Lreceived_byte_ok
  FAIL meminfo_recv_fail, 22
.Lreceived_byte_ok:

  movl $SO_MEMINFO_BYTES, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds+4(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_MEMINFO, %edx
  lea after_receiver(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO meminfo_after_recv_fail, 23
  cmpl $SO_MEMINFO_BYTES, option_length(%rip)
  je .Lafter_snapshot_ok
  FAIL meminfo_after_recv_fail, 24
.Lafter_snapshot_ok:
  mov before_receiver+SO_MEMINFO_RCVBUF*4(%rip), %eax
  cmp %eax, after_receiver+SO_MEMINFO_RCVBUF*4(%rip)
  je .Lafter_rcvbuf_ok
  FAIL meminfo_values_fail, 25
.Lafter_rcvbuf_ok:
  mov before_receiver+SO_MEMINFO_SNDBUF*4(%rip), %eax
  cmp %eax, after_receiver+SO_MEMINFO_SNDBUF*4(%rip)
  je .Lafter_sndbuf_ok
  FAIL meminfo_values_fail, 26
.Lafter_sndbuf_ok:

  mov $SYS_close, %eax
  mov socket_fds(%rip), %edi
  syscall
  mov $SYS_close, %eax
  mov socket_fds+4(%rip), %edi
  syscall
  mov $SYS_write, %eax
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_end-success_token, %edx
  syscall
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall

.section .data
.balign 4
payload: .byte 'M'
.section .bss
.balign 8
socket_fds: .long 0, 0
option_length: .long 0
marker: .long 0
received_byte: .byte 0
short_prefix: .space 8
.balign 4
before_sender: .space SO_MEMINFO_BYTES
before_receiver: .space SO_MEMINFO_BYTES
pending_receiver: .space SO_MEMINFO_BYTES
after_receiver: .space SO_MEMINFO_BYTES
.section .rodata
success_token:
  .ascii "SOCKET_MEMINFO_OK\n"
success_token_end:
meminfo_bad_fd_fail:
  .ascii "MEMINFO_BAD_FD_FAIL\n"
meminfo_bad_fd_fail_end:
meminfo_socketpair_fail:
  .ascii "MEMINFO_SOCKETPAIR_FAIL\n"
meminfo_socketpair_fail_end:
meminfo_zero_capacity_fail:
  .ascii "MEMINFO_ZERO_CAPACITY_FAIL\n"
meminfo_zero_capacity_fail_end:
meminfo_negative_length_fail:
  .ascii "MEMINFO_NEGATIVE_LENGTH_FAIL\n"
meminfo_negative_length_fail_end:
meminfo_full_fail:
  .ascii "MEMINFO_FULL_FAIL\n"
meminfo_full_fail_end:
meminfo_short_prefix_fail:
  .ascii "MEMINFO_SHORT_PREFIX_FAIL\n"
meminfo_short_prefix_fail_end:
meminfo_send_fail:
  .ascii "MEMINFO_SEND_FAIL\n"
meminfo_send_fail_end:
meminfo_after_send_fail:
  .ascii "MEMINFO_AFTER_SEND_FAIL\n"
meminfo_after_send_fail_end:
meminfo_values_fail:
  .ascii "MEMINFO_VALUES_FAIL\n"
meminfo_values_fail_end:
meminfo_recv_fail:
  .ascii "MEMINFO_RECV_FAIL\n"
meminfo_recv_fail_end:
meminfo_after_recv_fail:
  .ascii "MEMINFO_AFTER_RECV_FAIL\n"
meminfo_after_recv_fail_end:
.section .note.GNU-stack,"",@progbits
