// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-tcp-info.S -o /tmp/elf-tcp-info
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
.equ TCP_INFO, 11
.equ TCP_CLOSE, 7

.macro FAIL_IF_NE result, code
  cmp $\result, %rax
  je .Lok_\@
  mov $\code, %r12d
  jmp .Lcleanup
.Lok_\@:
.endm

.macro GET_INFO ptr, cap, code
  movl $\cap, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_INFO, %edx
  lea \ptr(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jz .Lok_get_\@
  mov $\code, %r12d
  jmp .Lcleanup
.Lok_get_\@:
.endm

.section .text
_start:
  movl $-1, socket_fd(%rip)
  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_STREAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_TCP, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  # A fresh stream socket is in TCP_CLOSE. The pinned ABI returns up to its
  # full 280-byte tcp_info structure, while older host kernels may return a
  # shorter prefix.
  GET_INFO tcp_info_out, 512, 1
  cmpl $1, optlen(%rip)
  jb .Lfail_full_len
  cmpl $280, optlen(%rip)
  ja .Lfail_full_len
  cmpb $TCP_CLOSE, tcp_info_out(%rip)
  jne .Lfail_state

  # Prefix lengths are honored, and a zero-capacity call may use an invalid
  # optval pointer because the kernel copies no payload bytes.
  GET_INFO tcp_info_out, 1, 2
  cmpl $1, optlen(%rip)
  jne .Lfail_short_len
  cmpb $TCP_CLOSE, tcp_info_out(%rip)
  jne .Lfail_short_state
  movl $0, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_INFO, %edx
  mov $-1, %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jz .Lok_zero_capacity
  mov $3, %r12d
  jmp .Lcleanup
.Lok_zero_capacity:
  cmpl $0, optlen(%rip)
  jne .Lfail_zero_len

  # The kernel commits optlen before copying TCP_INFO bytes.
  movl $1, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_INFO, %edx
  mov $-1, %r10
  lea optlen(%rip), %r8
  syscall
  FAIL_IF_NE -14, 4
  cmpl $1, optlen(%rip)
  jne .Lfail_fault_len

  # setsockopt remains a kernel rejection path: TCP checks the minimum int
  # size, then reads one int, before rejecting TCP_INFO as get-only.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_INFO, %edx
  mov $-1, %r10
  mov $3, %r8d
  syscall
  FAIL_IF_NE -22, 5

  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_INFO, %edx
  mov $-1, %r10
  mov $4, %r8d
  syscall
  FAIL_IF_NE -14, 6

  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_INFO, %edx
  lea int_value(%rip), %r10
  mov $4, %r8d
  syscall
  FAIL_IF_NE -92, 7

  mov $SYS_close, %eax
  mov socket_fd(%rip), %edi
  syscall
  test %rax, %rax
  jnz .Lfail_close
  movl $-1, socket_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_socket: mov $8, %r12d; jmp .Lexit_status
.Lfail_full_len: mov $9, %r12d; jmp .Lcleanup
.Lfail_state: mov $10, %r12d; jmp .Lcleanup
.Lfail_short_len: mov $11, %r12d; jmp .Lcleanup
.Lfail_short_state: mov $12, %r12d; jmp .Lcleanup
.Lfail_zero_len: mov $13, %r12d; jmp .Lcleanup
.Lfail_fault_len: mov $14, %r12d; jmp .Lcleanup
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
success:
  .ascii "TCP_INFO_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1
optlen: .long 0
int_value: .long 0
tcp_info_out: .zero 512

.section .note.GNU-stack,"",@progbits
