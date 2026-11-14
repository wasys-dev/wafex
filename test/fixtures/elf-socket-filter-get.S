// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-filter-get.S -o /tmp/elf-socket-filter-get
// Exercises SO_GET_FILTER's instruction-count optlen and detach behavior on
// an owned AF_UNIX datagram socket; safe to run on a native Linux host.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socketpair, 53
.equ SYS_sendto, 44
.equ SYS_recvfrom, 45
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_exit, 60

.equ AF_UNIX, 1
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ MSG_DONTWAIT, 0x40
.equ SOL_SOCKET, 1
.equ SO_ATTACH_FILTER, 26
.equ SO_GET_FILTER, 26
.equ SO_DETACH_FILTER, 27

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

_start:
  xor %r12d, %r12d
  mov $SYS_socketpair, %eax
  mov $AF_UNIX, %edi
  mov $(SOCK_DGRAM | SOCK_CLOEXEC), %esi
  xor %edx, %edx
  lea socket_fds(%rip), %r10
  syscall
  CHECK_ZERO 1
  lea filter_code(%rip), %rax
  mov %rax, filter_program+8(%rip)

  // Two instructions: load the first packet byte and return it as the
  // snapshot length. A zero byte is dropped; any nonzero byte is accepted.
  mov $SYS_setsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_ATTACH_FILTER, %edx
  lea filter_program(%rip), %r10
  mov $16, %r8d
  syscall
  CHECK_ZERO 2

  // A zero-count query reports the number of instructions and does not touch
  // optval, even when optval is null.
  movl $0, filter_count(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_GET_FILTER, %edx
  xor %r10d, %r10d
  lea filter_count(%rip), %r8
  syscall
  CHECK_ZERO 3
  cmpl $2, filter_count(%rip)
  jne .Lfail_3

  // A capacity of one instruction is short. The kernel returns EINVAL and
  // leaves both the caller's count and output bytes untouched.
  movabs $0xaaaaaaaaaaaaaaaa, %rax
  mov %rax, filter_output(%rip)
  mov %rax, filter_output+8(%rip)
  movl $1, filter_count(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_GET_FILTER, %edx
  lea filter_output(%rip), %r10
  lea filter_count(%rip), %r8
  syscall
  CHECK_EQ -22, 4
  cmpl $1, filter_count(%rip)
  jne .Lfail_5
  movabs $0xaaaaaaaaaaaaaaaa, %rax
  cmp %rax, filter_output(%rip)
  jne .Lfail_5
  cmp %rax, filter_output+8(%rip)
  jne .Lfail_5

  // With capacity measured in instructions, a value of two copies sixteen
  // bytes and returns two, not sixteen, in optlen.
  movl $2, filter_count(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_GET_FILTER, %edx
  lea filter_output(%rip), %r10
  lea filter_count(%rip), %r8
  syscall
  CHECK_ZERO 6
  cmpl $2, filter_count(%rip)
  jne .Lfail_6
  cmpq $0x30, filter_output(%rip)
  jne .Lfail_6
  cmpq $0x16, filter_output+8(%rip)
  jne .Lfail_6

  // Verify the attached program drops a zero-byte datagram.
  mov $SYS_sendto, %eax
  mov socket_fds+4(%rip), %edi
  lea payload(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  CHECK_EQ 1, 7

  mov $SYS_recvfrom, %eax
  mov socket_fds(%rip), %edi
  lea receive_byte(%rip), %rsi
  mov $1, %edx
  mov $MSG_DONTWAIT, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  CHECK_EQ -11, 8

  // Linux's generic setsockopt path still requires and reads a 4-byte int
  // before SO_DETACH_FILTER, although the option itself ignores the value.
  mov $SYS_setsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_DETACH_FILTER, %edx
  lea detach_value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_ZERO 9

  // After detach, the same datagram is received normally.
  mov $SYS_sendto, %eax
  mov socket_fds+4(%rip), %edi
  lea payload(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  CHECK_EQ 1, 10

  mov $SYS_recvfrom, %eax
  mov socket_fds(%rip), %edi
  lea receive_byte(%rip), %rsi
  mov $1, %edx
  mov $MSG_DONTWAIT, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  CHECK_EQ 1, 11
  cmpb $0, receive_byte(%rip)
  jne .Lfail_11

  // A second detach is a real ENOENT result.
  mov $SYS_setsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_DETACH_FILTER, %edx
  lea detach_value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_EQ -2, 12
  jmp .Lcleanup

.Lfail_3:  mov $3, %r12d; jmp .Lcleanup
.Lfail_5:  mov $5, %r12d; jmp .Lcleanup
.Lfail_6:  mov $6, %r12d; jmp .Lcleanup
.Lfail_11: mov $11, %r12d; jmp .Lcleanup

.Lcleanup:
  mov %r12d, %ebx
  cmpl $0, socket_fds(%rip)
  jl .Lclose_second
  mov $SYS_close, %eax
  mov socket_fds(%rip), %edi
  syscall
.Lclose_second:
  cmpl $0, socket_fds+4(%rip)
  jl .Lreport
  mov $SYS_close, %eax
  mov socket_fds+4(%rip), %edi
  syscall
.Lreport:
  test %ebx, %ebx
  jnz .Lfailure
  mov $SYS_write, %eax
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_end-success_token, %edx
  syscall
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
.Lfailure:
  mov $SYS_write, %eax
  mov $1, %edi
  lea failure_token(%rip), %rsi
  mov $failure_token_end-failure_token, %edx
  syscall
  mov $SYS_exit, %eax
  mov %ebx, %edi
  syscall

.section .data
.p2align 3
socket_fds:
  .long -1, -1
.p2align 3
filter_program:
  .short 2
  .zero 6
  .quad 0
.section .rodata
.p2align 3
filter_code:
  .short 0x30 // BPF_LD | BPF_B | BPF_ABS
  .byte 0, 0
  .long 0
  .short 0x16 // BPF_RET | BPF_A
  .byte 0, 0
  .long 0
detach_value:
  .long 0
payload:
  .byte 0
.section .bss
.p2align 3
filter_count:
  .long 0
filter_output:
  .zero 16
receive_byte:
  .byte 0
.section .rodata
success_token:
  .ascii "SOCKET_FILTER_OK\n"
success_token_end:
failure_token:
  .ascii "SOCKET_FILTER_FAIL\n"
failure_token_end:
