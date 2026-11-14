// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-tcp-congestion.S -o /tmp/elf-tcp-congestion && /tmp/elf-tcp-congestion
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
.equ TCP_CONGESTION, 13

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

  # The full getter reports the caller capacity clamped to TCP_CA_NAME_MAX.
  movabs $0xaaaaaaaaaaaaaaaa, %rax
  mov %rax, short_name(%rip)
  mov %rax, short_name+8(%rip)
  movl $32, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_CONGESTION, %edx
  lea congestion_name(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_full_get
  cmpl $16, optlen(%rip)
  jne .Lfail_full_len
  movabs $0xaaaaaaaaaaaaaaaa, %rax
  cmp %rax, short_name(%rip)
  jne .Lfail_full_overwrite
  cmp %rax, short_name+8(%rip)
  jne .Lfail_full_overwrite

  # Read a short prefix. The returned length follows the clamped capacity,
  # and bytes beyond it must remain untouched.
  movabs $0xaaaaaaaaaaaaaaaa, %rax
  mov %rax, short_name(%rip)
  mov %rax, short_name+8(%rip)
  movl $3, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_CONGESTION, %edx
  lea short_name(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_short_get
  cmpl $3, optlen(%rip)
  jne .Lfail_short_len
  movzbl congestion_name(%rip), %eax
  cmpb %al, short_name(%rip)
  jne .Lfail_short_value
  movzbl congestion_name+1(%rip), %eax
  cmpb %al, short_name+1(%rip)
  jne .Lfail_short_value
  movzbl congestion_name+2(%rip), %eax
  cmpb %al, short_name+2(%rip)
  jne .Lfail_short_value
  cmpb $0xaa, short_name+3(%rip)
  jne .Lfail_short_overwrite

  # Zero capacity updates optlen to zero without touching the value pointer.
  movl $0, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_CONGESTION, %edx
  mov $1, %r10d
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_zero_get
  cmpl $0, optlen(%rip)
  jne .Lfail_zero_len

  # tcp.c stores the clamped length before copying the name. A bad output
  # pointer therefore faults while leaving optlen updated to the short size.
  movl $3, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_CONGESTION, %edx
  xor %r10d, %r10d
  lea optlen(%rip), %r8
  syscall
  cmp $-14, %rax
  jne .Lfail_null_get
  cmpl $3, optlen(%rip)
  jne .Lfail_null_len

  # Set the algorithm back to the one this socket reported. Passing a 16-byte
  # result is safely narrowed to the kernel's 15-byte string read limit.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_CONGESTION, %edx
  lea congestion_name(%rip), %r10
  mov $16, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_set

  # A zero-length setter is rejected before it attempts to read optval.
  mov $SYS_setsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_CONGESTION, %edx
  mov $1, %r10d
  xor %r8d, %r8d
  syscall
  cmp $-22, %rax
  jne .Lfail_zero_set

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

.Lfail_socket:          mov $1, %r12d; jmp .Lcleanup
.Lfail_full_get:        mov $2, %r12d; jmp .Lcleanup
.Lfail_full_len:        mov $3, %r12d; jmp .Lcleanup
.Lfail_full_overwrite:  mov $16, %r12d; jmp .Lcleanup
.Lfail_short_get:       mov $4, %r12d; jmp .Lcleanup
.Lfail_short_len:       mov $5, %r12d; jmp .Lcleanup
.Lfail_short_value:     mov $6, %r12d; jmp .Lcleanup
.Lfail_short_overwrite: mov $15, %r12d; jmp .Lcleanup
.Lfail_zero_get:        mov $8, %r12d; jmp .Lcleanup
.Lfail_zero_len:        mov $9, %r12d; jmp .Lcleanup
.Lfail_null_get:        mov $10, %r12d; jmp .Lcleanup
.Lfail_null_len:        mov $11, %r12d; jmp .Lcleanup
.Lfail_set:             mov $12, %r12d; jmp .Lcleanup
.Lfail_zero_set:        mov $13, %r12d; jmp .Lcleanup
.Lfail_close:           mov $14, %r12d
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
  .ascii "TCP_CONGESTION: bounded query and restore pass\n"
success_end:

.section .data
.balign 8
socket_fd:
  .long -1
optlen:
  .long 0
congestion_name:
  .zero 16
short_name:
  .zero 16

.section .note.GNU-stack,"",@progbits
