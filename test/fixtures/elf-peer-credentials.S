// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-peer-credentials.S -o /tmp/elf-peer-credentials && /tmp/elf-peer-credentials
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_getpid, 39
.equ SYS_socketpair, 53
.equ SYS_getsockopt, 55
.equ SYS_getuid, 102
.equ SYS_getgid, 104
.equ SYS_exit, 60

.equ AF_UNIX, 1
.equ SOCK_STREAM, 1
.equ SOCK_CLOEXEC, 0x80000
.equ SOL_SOCKET, 1
.equ SO_PEERCRED, 17

.section .text
_start:
  movl $-1, socket_fds(%rip)
  movl $-1, socket_fds+4(%rip)

  mov $SYS_socketpair, %eax
  mov $AF_UNIX, %edi
  mov $(SOCK_STREAM|SOCK_CLOEXEC), %esi
  xor %edx, %edx
  lea socket_fds(%rip), %r10
  syscall
  test %rax, %rax
  jne .Lfail_socketpair

  movl $12, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERCRED, %edx
  lea credentials(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_full_get
  cmpl $12, optlen(%rip)
  jne .Lfail_full_len

  mov $SYS_getpid, %eax
  syscall
  cmpl %eax, credentials(%rip)
  jne .Lfail_pid

  mov $SYS_getuid, %eax
  syscall
  cmpl %eax, credentials+4(%rip)
  jne .Lfail_uid

  mov $SYS_getgid, %eax
  syscall
  cmpl %eax, credentials+8(%rip)
  jne .Lfail_gid

  # SO_PEERCRED copies min(input length, 12), then returns that length.
  movabs $0xaaaaaaaaaaaaaaaa, %rax
  mov %rax, credentials(%rip)
  movl $0xaaaaaaaa, credentials+8(%rip)
  movl $4, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERCRED, %edx
  lea credentials(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_short_get
  cmpl $4, optlen(%rip)
  jne .Lfail_short_len
  cmpl $0xaaaaaaaa, credentials+4(%rip)
  jne .Lfail_short_overwrite
  cmpl $0xaaaaaaaa, credentials+8(%rip)
  jne .Lfail_short_overwrite

  # A zero capacity performs no optval copy but still writes back optlen=0.
  movl $0, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERCRED, %edx
  mov $1, %r10d
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_zero_get
  cmpl $0, optlen(%rip)
  jne .Lfail_zero_len

  # With a nonzero capacity, a NULL value pointer faults before optlen changes.
  movl $12, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fds(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_PEERCRED, %edx
  xor %r10d, %r10d
  lea optlen(%rip), %r8
  syscall
  cmp $-14, %rax
  jne .Lfail_null_get
  cmpl $12, optlen(%rip)
  jne .Lfail_null_len

  mov $SYS_close, %eax
  mov socket_fds(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_first
  movl $-1, socket_fds(%rip)

  mov $SYS_close, %eax
  mov socket_fds+4(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_second
  movl $-1, socket_fds+4(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_socketpair:      mov $1, %r12d; jmp .Lcleanup
.Lfail_full_get:        mov $2, %r12d; jmp .Lcleanup
.Lfail_full_len:        mov $3, %r12d; jmp .Lcleanup
.Lfail_pid:             mov $4, %r12d; jmp .Lcleanup
.Lfail_uid:             mov $5, %r12d; jmp .Lcleanup
.Lfail_gid:             mov $6, %r12d; jmp .Lcleanup
.Lfail_short_get:       mov $7, %r12d; jmp .Lcleanup
.Lfail_short_len:       mov $8, %r12d; jmp .Lcleanup
.Lfail_short_overwrite: mov $9, %r12d; jmp .Lcleanup
.Lfail_zero_get:        mov $10, %r12d; jmp .Lcleanup
.Lfail_zero_len:        mov $11, %r12d; jmp .Lcleanup
.Lfail_null_get:        mov $12, %r12d; jmp .Lcleanup
.Lfail_null_len:        mov $13, %r12d; jmp .Lcleanup
.Lfail_close_first:     mov $14, %r12d; jmp .Lcleanup
.Lfail_close_second:    mov $15, %r12d
.Lcleanup:
  mov socket_fds(%rip), %edi
  test %edi, %edi
  js .Lcleanup_second
  mov $SYS_close, %eax
  syscall
.Lcleanup_second:
  mov socket_fds+4(%rip), %edi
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
  .ascii "SO_PEERCRED: pid/uid/gid and truncation pass\n"
success_end:

.section .data
.balign 8
socket_fds:
  .long -1
  .long -1
optlen:
  .long 0
credentials:
  .zero 12

.section .note.GNU-stack,"",@progbits
