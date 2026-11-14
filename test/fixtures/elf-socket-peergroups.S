// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-peergroups.S -o /tmp/elf-socket-peergroups
// Run only in the isolated FEX VM. The socketpair peer credentials are a
// snapshot of this process, so compare SO_PEERGROUPS with getgroups(2).
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socketpair, 53
.equ SYS_getsockopt, 55
.equ SYS_getgroups, 115
.equ SYS_exit, 60

.equ AF_UNIX, 1
.equ SOCK_STREAM, 1
.equ SOCK_CLOEXEC, 0x80000
.equ SOL_SOCKET, 1
.equ SO_PEERGROUPS, 59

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
  // Capture the expected peer supplementary groups in host-owned storage.
  xor %edi, %edi
  xor %esi, %esi
  mov $SYS_getgroups, %eax
  syscall
  test %rax, %rax
  jns .Lgot_count
  FAIL peergroups_getgroups_fail, 1
.Lgot_count:
  cmp $65536, %rax
  jbe .Lcount_in_range
  FAIL peergroups_getgroups_fail, 2
.Lcount_in_range:
  mov %rax, %r12
  mov %r12d, %r13d
  shl $2, %r13d

  mov %r12d, %edi
  lea expected_groups(%rip), %rsi
  mov $SYS_getgroups, %eax
  syscall
  cmp %r12, %rax
  je .Lcaptured_groups
  FAIL peergroups_getgroups_fail, 3
.Lcaptured_groups:

  mov $SYS_socketpair, %eax
  mov $AF_UNIX, %edi
  mov $(SOCK_STREAM | SOCK_CLOEXEC), %esi
  xor %edx, %edx
  lea socket_fds(%rip), %r10
  syscall
  CHECK_ZERO peergroups_socketpair_fail, 4

  // A zero-capacity query returns ERANGE and the required byte count when
  // groups exist; for an empty list it succeeds with length zero.
  movl $0, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERGROUPS, %edx
  movabs $-1, %r10
  lea option_length(%rip), %r8
  syscall
  test %r12, %r12
  jz .Lempty_groups
  CHECK_EQ -34, peergroups_short_buffer_fail, 5
  cmp %r13d, option_length(%rip)
  je .Lqueried_required_length
  FAIL peergroups_short_buffer_fail, 6
.Lqueried_required_length:
  jmp .Lshort_prefix
.Lempty_groups:
  CHECK_ZERO peergroups_query_fail, 7
  cmpl $0, option_length(%rip)
  je .Lshort_prefix
  FAIL peergroups_query_fail, 8

.Lshort_prefix:
  // A nonzero but short capacity must also return ERANGE, report the full
  // size, and leave the group buffer untouched instead of copying a prefix.
  test %r12, %r12
  jz .Lget_full_list
  mov %r13d, %eax
  sub $4, %eax
  mov %eax, option_length(%rip)
  movl $0xdecafbad, peer_groups(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERGROUPS, %edx
  lea peer_groups(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_EQ -34, peergroups_short_buffer_fail, 9
  cmp %r13d, option_length(%rip)
  je .Lshort_length_ok
  FAIL peergroups_short_buffer_fail, 10
.Lshort_length_ok:
  cmpl $0xdecafbad, peer_groups(%rip)
  je .Lget_full_list
  FAIL peergroups_short_buffer_fail, 11

.Lget_full_list:
  mov %r13d, option_length(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERGROUPS, %edx
  lea peer_groups(%rip), %r10
  lea option_length(%rip), %r8
  syscall
  CHECK_ZERO peergroups_get_fail, 12
  cmp %r13d, option_length(%rip)
  je .Lreturned_length_ok
  FAIL peergroups_get_fail, 13
.Lreturned_length_ok:

  lea expected_groups(%rip), %r14
  lea peer_groups(%rip), %r15
  xor %ecx, %ecx
.Lcompare_groups:
  cmp %r12, %rcx
  je .Lgroups_match
  mov (%r14,%rcx,4), %eax
  cmp %eax, (%r15,%rcx,4)
  je .Lnext_group
  FAIL peergroups_data_fail, 14
.Lnext_group:
  inc %rcx
  jmp .Lcompare_groups
.Lgroups_match:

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

.section .bss
.balign 8
socket_fds: .long 0, 0
option_length: .long 0
.balign 4
expected_groups: .space 262144
peer_groups: .space 262144

.section .rodata
success_token:
  .ascii "SOCKET_PEERGROUPS_OK\n"
success_token_end:
peergroups_getgroups_fail:
  .ascii "PEERGROUPS_GETGROUPS_FAIL\n"
peergroups_getgroups_fail_end:
peergroups_socketpair_fail:
  .ascii "PEERGROUPS_SOCKETPAIR_FAIL\n"
peergroups_socketpair_fail_end:
peergroups_query_fail:
  .ascii "PEERGROUPS_QUERY_FAIL\n"
peergroups_query_fail_end:
peergroups_short_buffer_fail:
  .ascii "PEERGROUPS_SHORT_BUFFER_FAIL\n"
peergroups_short_buffer_fail_end:
peergroups_get_fail:
  .ascii "PEERGROUPS_GET_FAIL\n"
peergroups_get_fail_end:
peergroups_data_fail:
  .ascii "PEERGROUPS_DATA_FAIL\n"
peergroups_data_fail_end:
.section .note.GNU-stack,"",@progbits
