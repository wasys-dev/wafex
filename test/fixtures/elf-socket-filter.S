// SPDX-License-Identifier: MIT
// Build and run natively with:
// clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-socket-filter.S \
//   -o /tmp/elf-socket-filter && /tmp/elf-socket-filter

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_socketpair, 53
.equ SYS_setsockopt, 54
.equ SYS_recvfrom, 45
.equ SYS_exit, 60

.equ AF_UNIX, 1
.equ SOCK_DGRAM, 2
.equ SOL_SOCKET, 1
.equ SO_ATTACH_FILTER, 26
.equ MSG_DONTWAIT, 0x40
.equ EAGAIN, 11

.section .rodata
.Ldrop_payload:
  .ascii "D"
.Laccept_payload:
  .ascii "A"
.Lsuccess:
  .ascii "SOCKET_FILTER_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  mov $SYS_socketpair, %eax
  mov $AF_UNIX, %edi
  mov $SOCK_DGRAM, %esi
  xor %edx, %edx
  lea sockets(%rip), %r10
  syscall
  test %rax, %rax
  jne .Lfail_socketpair

  // x86-64 sock_fprog is {u16 len; 6 bytes padding; u64 filter}.
  // sock_filter is 8 bytes: {u16 code; u8 jt; u8 jf; u32 k}.
  lea filter_insn(%rip), %rax
  mov %rax, fprog+8(%rip)
  movl $0, filter_insn+4(%rip) // BPF_RET | BPF_K, return zero: drop.

  mov $SYS_setsockopt, %eax
  mov sockets+4(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_ATTACH_FILTER, %edx
  lea fprog(%rip), %r10
  mov $16, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_attach_drop

  mov $SYS_write, %eax
  mov sockets(%rip), %edi
  lea .Ldrop_payload(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_send_drop

  // The datagram is filtered before it enters the receive queue.
  mov $SYS_recvfrom, %eax
  mov sockets+4(%rip), %edi
  lea recv_buffer(%rip), %rsi
  mov $8, %edx
  mov $MSG_DONTWAIT, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-EAGAIN, %rax
  jne .Lfail_drop_result

  // Replace the filter with BPF_RET | BPF_K, return UINT32_MAX: accept.
  movl $0xffffffff, filter_insn+4(%rip)
  mov $SYS_setsockopt, %eax
  mov sockets+4(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_ATTACH_FILTER, %edx
  lea fprog(%rip), %r10
  mov $16, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_attach_accept

  mov $SYS_write, %eax
  mov sockets(%rip), %edi
  lea .Laccept_payload(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_send_accept

  mov $SYS_recvfrom, %eax
  mov sockets+4(%rip), %edi
  lea recv_buffer(%rip), %rsi
  mov $8, %edx
  mov $MSG_DONTWAIT, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $1, %rax
  jne .Lfail_accept_result
  cmpb $'A', recv_buffer(%rip)
  jne .Lfail_accept_payload

  mov $SYS_close, %eax
  mov sockets(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  mov $SYS_close, %eax
  mov sockets+4(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_output

  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_socketpair:     mov $1, %edi; jmp .Lexit_fail
.Lfail_attach_drop:    mov $2, %edi; jmp .Lexit_fail
.Lfail_send_drop:      mov $3, %edi; jmp .Lexit_fail
.Lfail_drop_result:    mov $4, %edi; jmp .Lexit_fail
.Lfail_attach_accept:  mov $5, %edi; jmp .Lexit_fail
.Lfail_send_accept:    mov $6, %edi; jmp .Lexit_fail
.Lfail_accept_result:  mov $7, %edi; jmp .Lexit_fail
.Lfail_accept_payload: mov $8, %edi; jmp .Lexit_fail
.Lfail_close:          mov $9, %edi; jmp .Lexit_fail
.Lfail_output:          mov $10, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .data
.balign 8
sockets:
  .zero 8
fprog:
  .short 1
  .zero 6
  .quad 0
filter_insn:
  .short 0x06 // BPF_RET | BPF_K
  .byte 0, 0
  .long 0

.section .bss
.balign 8
recv_buffer:
  .zero 8

.section .note.GNU-stack,"",@progbits
