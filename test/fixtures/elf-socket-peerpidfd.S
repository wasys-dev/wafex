// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-peerpidfd.S -o /tmp/elf-socket-peerpidfd
// Run only in the isolated FEX VM. Uses an AF_UNIX socketpair and the
// kernel-provided pidfd of its peer.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socketpair, 53
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_fcntl, 72
.equ SYS_pidfd_send_signal, 424
.equ SYS_exit, 60

.equ AF_UNIX, 1
.equ SOCK_STREAM, 1
.equ SOCK_CLOEXEC, 0x80000
.equ SOL_SOCKET, 1
.equ SO_PASSPIDFD, 76
.equ SO_PEERPIDFD, 77
.equ F_GETFD, 1
.equ FD_CLOEXEC, 1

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

.macro CHECK_NONNEG label, code
  test %rax, %rax
  jns .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

_start:
  mov $SYS_socketpair, %eax
  mov $AF_UNIX, %edi
  mov $(SOCK_STREAM | SOCK_CLOEXEC), %esi
  xor %edx, %edx
  lea socket_fds(%rip), %r10
  syscall
  CHECK_ZERO peerpidfd_socketpair_fail, 1

  mov $SYS_setsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PASSPIDFD, %edx
  lea one(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_ZERO peerpidfd_pass_set_fail, 2

  movl $4, option_length(%rip)
  movl $0, option_value(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PASSPIDFD, %edx
  lea option_value(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO peerpidfd_pass_get_fail, 3
  cmpl $4, option_length(%rip)
  je .Lpass_len_ok
  FAIL peerpidfd_pass_get_fail, 4
.Lpass_len_ok:
  cmpl $1, option_value(%rip)
  je .Lpass_value_ok
  FAIL peerpidfd_pass_get_fail, 5
.Lpass_value_ok:

  // Fetch and validate a complete pidfd, then close it to learn the lowest
  // reusable descriptor number for the copy-fault rollback check.
  movl $4, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERPIDFD, %edx
  lea option_value(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO peerpidfd_get_fail, 6
  cmpl $4, option_length(%rip)
  je .Lpeer_len_ok
  FAIL peerpidfd_get_fail, 7
.Lpeer_len_ok:
  mov option_value(%rip), %r13d
  test %r13d, %r13d
  jns .Lpeer_fd_ok
  FAIL peerpidfd_get_fail, 8
.Lpeer_fd_ok:

  mov $SYS_fcntl, %eax
  mov %r13d, %edi
  mov $F_GETFD, %esi
  syscall
  test $FD_CLOEXEC, %eax
  jnz .Lpidfd_cloexec_ok
  FAIL peerpidfd_flags_fail, 9
.Lpidfd_cloexec_ok:

  mov $SYS_pidfd_send_signal, %eax
  mov %r13d, %edi
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  CHECK_ZERO peerpidfd_signal_fail, 10

  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
  CHECK_ZERO peerpidfd_close_fail, 11

  // sk_getsockopt treats the copied optlen as signed int before reaching the
  // SO_PEERPIDFD handler. A high-bit length must fail without installing an
  // fd or modifying either user output.
  movl $-1, option_length(%rip)
  movl $0x12345678, option_value(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERPIDFD, %edx
  lea option_value(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_EQ -22, peerpidfd_negative_length_fail, 20
  cmpl $-1, option_length(%rip)
  je .Lnegative_length_unchanged
  FAIL peerpidfd_negative_length_fail, 21
.Lnegative_length_unchanged:
  cmpl $0x12345678, option_value(%rip)
  je .Lnegative_value_unchanged
  FAIL peerpidfd_negative_length_fail, 22
.Lnegative_value_unchanged:

  // The host kernel installs the fd before our guest copyout. An invalid
  // guest optval must make the adapter close that fd and leave optlen intact.
  movl $1, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERPIDFD, %edx
  movabs $-1, %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_EQ -14, peerpidfd_bad_pointer_fail, 12
  cmpl $1, option_length(%rip)
  je .Lbad_pointer_len_ok
  FAIL peerpidfd_bad_pointer_fail, 13
.Lbad_pointer_len_ok:

  // If the failure path leaked the pidfd, the next successful query would
  // return a different fd. This also exercises ordinary guest copyout.
  movl $4, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERPIDFD, %edx
  lea option_value(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO peerpidfd_rollback_fail, 14
  cmpl $4, option_length(%rip)
  jne .Lrollback_fail
  cmp %r13d, option_value(%rip)
  je .Lrollback_reused
.Lrollback_fail:
  FAIL peerpidfd_rollback_fail, 15
.Lrollback_reused:
  mov option_value(%rip), %r13d
  mov $SYS_pidfd_send_signal, %eax
  mov %r13d, %edi
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  CHECK_ZERO peerpidfd_signal_fail, 16
  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
  CHECK_ZERO peerpidfd_close_fail, 17

  // Linux creates and installs a pidfd even for optlen=0. No value bytes are
  // copied, so an invalid optval is deliberately harmless; process exit below
  // closes the otherwise unobservable descriptor.
  movl $0, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERPIDFD, %edx
  movabs $-1, %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO peerpidfd_zero_capacity_fail, 18
  cmpl $0, option_length(%rip)
  je .Lzero_len_ok
  FAIL peerpidfd_zero_capacity_fail, 19
.Lzero_len_ok:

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
socket_fds: .long -1, -1
one: .long 1
option_length: .long 0
option_value: .long 0
.section .rodata
success_token:
  .ascii "SOCKET_PEERPIDFD_OK\n"
success_token_end:
peerpidfd_socketpair_fail:
  .ascii "PEERPIDFD_SOCKETPAIR_FAIL\n"
peerpidfd_socketpair_fail_end:
peerpidfd_pass_set_fail:
  .ascii "PEERPIDFD_PASS_SET_FAIL\n"
peerpidfd_pass_set_fail_end:
peerpidfd_pass_get_fail:
  .ascii "PEERPIDFD_PASS_GET_FAIL\n"
peerpidfd_pass_get_fail_end:
peerpidfd_get_fail:
  .ascii "PEERPIDFD_GET_FAIL\n"
peerpidfd_get_fail_end:
peerpidfd_flags_fail:
  .ascii "PEERPIDFD_FLAGS_FAIL\n"
peerpidfd_flags_fail_end:
peerpidfd_signal_fail:
  .ascii "PEERPIDFD_SIGNAL_FAIL\n"
peerpidfd_signal_fail_end:
peerpidfd_close_fail:
  .ascii "PEERPIDFD_CLOSE_FAIL\n"
peerpidfd_close_fail_end:
peerpidfd_negative_length_fail:
  .ascii "PEERPIDFD_NEGATIVE_LENGTH_FAIL\n"
peerpidfd_negative_length_fail_end:
peerpidfd_bad_pointer_fail:
  .ascii "PEERPIDFD_BAD_POINTER_FAIL\n"
peerpidfd_bad_pointer_fail_end:
peerpidfd_rollback_fail:
  .ascii "PEERPIDFD_ROLLBACK_FAIL\n"
peerpidfd_rollback_fail_end:
peerpidfd_zero_capacity_fail:
  .ascii "PEERPIDFD_ZERO_CAPACITY_FAIL\n"
peerpidfd_zero_capacity_fail_end:
.section .note.GNU-stack,"",@progbits
