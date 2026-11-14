// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-source-mcast.S -o /tmp/elf-socket-source-mcast
// Run only inside the isolated FEX VM. Joins use loopback and send no packets.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socket, 41
.equ SYS_setsockopt, 54
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_IP, 0
.equ IP_ADD_MEMBERSHIP, 35
.equ IP_DROP_MEMBERSHIP, 36
.equ IP_UNBLOCK_SOURCE, 37
.equ IP_BLOCK_SOURCE, 38
.equ IP_ADD_SOURCE_MEMBERSHIP, 39
.equ IP_DROP_SOURCE_MEMBERSHIP, 40
.equ MCAST_JOIN_GROUP, 42
.equ MCAST_BLOCK_SOURCE, 43
.equ MCAST_UNBLOCK_SOURCE, 44
.equ MCAST_LEAVE_GROUP, 45
.equ MCAST_JOIN_SOURCE_GROUP, 46
.equ MCAST_LEAVE_SOURCE_GROUP, 47

.macro CHECK_ZERO code
  test %rax, %rax
  jz .Lok_\@
  mov $\code, %r12d
  jmp .Lcleanup
.Lok_\@:
.endm

.macro CHECK_ERR err, code
  cmp $-\err, %rax
  je .Lok_\@
  mov $\code, %r12d
  jmp .Lcleanup
.Lok_\@:
.endm

.macro SETOPT option, value, size, code
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  mov $\size, %r8d
  syscall
  CHECK_ZERO \code
.endm

.section .text
_start:
  movl $-1, socket_fd(%rip)
  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $17, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  # Exact source-specific request size is checked before touching optval.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_ADD_SOURCE_MEMBERSHIP, %edx
  movabs $-1, %r10
  mov $11, %r8d
  syscall
  CHECK_ERR 22, 2

  # ASM membership provides the exclude-mode group needed by BLOCK/UNBLOCK.
  SETOPT IP_ADD_MEMBERSHIP, asm_membership, 8, 3
  SETOPT IP_BLOCK_SOURCE, source_membership, 12, 4
  SETOPT IP_UNBLOCK_SOURCE, source_membership, 12, 5
  SETOPT IP_DROP_MEMBERSHIP, asm_membership, 8, 6

  # Source-specific membership operations use the same 12-byte request.
  SETOPT IP_ADD_SOURCE_MEMBERSHIP, source_membership, 12, 7
  SETOPT IP_DROP_SOURCE_MEMBERSHIP, source_membership, 12, 8

  # x86-64 group_req is 136 bytes. The short request fails before this bad
  # optval is copied.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $MCAST_JOIN_GROUP, %edx
  movabs $-1, %r10
  mov $135, %r8d
  syscall
  CHECK_ERR 22, 9

  # group_source_req is 264 bytes for x86-64. Exact-length validation also
  # precedes the input copy for all four RFC3678 source-group operations.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $MCAST_JOIN_SOURCE_GROUP, %edx
  movabs $-1, %r10
  mov $263, %r8d
  syscall
  CHECK_ERR 22, 10

  # Block/unblock uses an existing exclude-mode ASM group. The same request
  # then exercises source-specific include-mode join/leave.
  SETOPT MCAST_JOIN_GROUP, group_request, 136, 11
  SETOPT MCAST_BLOCK_SOURCE, group_source_request, 264, 12
  SETOPT MCAST_UNBLOCK_SOURCE, group_source_request, 264, 13
  SETOPT MCAST_LEAVE_GROUP, group_request, 136, 14
  SETOPT MCAST_JOIN_SOURCE_GROUP, group_source_request, 264, 15
  SETOPT MCAST_LEAVE_SOURCE_GROUP, group_source_request, 264, 16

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
.Lfail_close: mov $17, %r12d; jmp .Lcleanup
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
  .ascii "SOCKET_SOURCE_MCAST_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1

# 239.255.42.42, loopback interface address 127.0.0.1.
asm_membership:
  .long 0x2a2affef
  .long 0x0100007f

# Same multicast group, loopback interface and source 192.0.2.1.
source_membership:
  .long 0x2a2affef
  .long 0x0100007f
  .long 0x010200c0

# Native x86-64 group_req: interface index 1, sockaddr_storage at offset 8.
.balign 8
group_request:
  .long 1
  .long 0
  .short AF_INET
  .short 0
  .long 0x2c2affef
  .zero 120

# Native x86-64 group_source_req: group sockaddr_storage at offset 8 and
# source sockaddr_storage at offset 136.
.balign 8
group_source_request:
  .long 1
  .long 0
  .short AF_INET
  .short 0
  .long 0x2c2affef
  .zero 120
  .short AF_INET
  .short 0
  .long 0x010200c0
  .zero 120

.section .note.GNU-stack,"",@progbits
