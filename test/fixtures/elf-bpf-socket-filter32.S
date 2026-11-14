# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Legacy socketcall socketpair(AF_UNIX, SOCK_DGRAM, 0, fds).
  mov $102, %eax                  # i386 __NR_socketcall
  mov $8, %ebx                    # SYS_SOCKETPAIR
  mov $socketpair_args, %ecx
  int $0x80
  test %eax, %eax
  js .Lsocketpair_failed

  # BPF_PROG_TYPE_SOCKET_FILTER: return 1, so the kernel retains only the
  # first byte of each datagram. Pointer members are fixed 64-bit UAPI fields;
  # the outer bpf_attr address remains a 32-bit i386 pointer.
  movl $1, prog_load_attr
  movl $2, prog_load_attr+4
  movl $filter_insns, prog_load_attr+8
  movl $0, prog_load_attr+12
  movl $license, prog_load_attr+16
  movl $0, prog_load_attr+20
  movl $1, prog_load_attr+24       # verifier log level
  movl $4096, prog_load_attr+28
  movl $verifier_log, prog_load_attr+32
  movl $0, prog_load_attr+36
  movl $0xffffffff, prog_load_attr+140

  mov $357, %eax                   # i386 __NR_bpf
  mov $5, %ebx                     # BPF_PROG_LOAD
  mov $prog_load_attr, %ecx
  mov $144, %edx                   # through log_true_size
  int $0x80
  test %eax, %eax
  js .Lbpf_load_failed
  mov %eax, prog_fd
  cmpl $0xffffffff, prog_load_attr+140
  je .Llog_size_failed
  cmpl $0, prog_load_attr+140
  je .Llog_size_failed
  cmpb $0, verifier_log
  je .Llog_contents_failed

  # setsockopt(receiving_fd, SOL_SOCKET, SO_ATTACH_BPF, &prog_fd, 4).
  mov socket_fds+4, %eax
  mov %eax, setsockopt_args
  movl $prog_fd, setsockopt_args+12
  mov $102, %eax
  mov $14, %ebx                    # SYS_SETSOCKOPT
  mov $setsockopt_args, %ecx
  int $0x80
  test %eax, %eax
  js .Lattach_failed

  # Send three bytes and receive the filter-trimmed one-byte datagram.
  mov socket_fds, %eax
  mov %eax, sendto_args
  mov $102, %eax
  mov $11, %ebx                    # SYS_SENDTO
  mov $sendto_args, %ecx
  int $0x80
  cmp $3, %eax
  jne .Lsend_failed

  mov socket_fds+4, %eax
  mov %eax, recvfrom_args
  mov $102, %eax
  mov $12, %ebx                    # SYS_RECVFROM
  mov $recvfrom_args, %ecx
  int $0x80
  cmp $1, %eax
  jne .Lreceive_failed
  cmpb $'A', receive_buffer
  jne .Lpayload_failed

  mov socket_fds, %ebx
  mov $6, %eax                     # __NR_close
  int $0x80
  mov socket_fds+4, %ebx
  mov $6, %eax
  int $0x80
  mov prog_fd, %ebx
  mov $6, %eax
  int $0x80
  mov $4, %eax                     # __NR_write
  mov $1, %ebx
  mov $success_token, %ecx
  mov $23, %edx
  int $0x80
  mov $1, %eax                     # __NR_exit
  mov $7, %ebx
  int $0x80

.Lsocketpair_failed:
  mov $21, %ebx
  jmp .Lexit
.Lbpf_load_failed:
  mov $22, %ebx
  jmp .Lclose_sockets
.Llog_size_failed:
  mov $23, %ebx
  jmp .Lclose_prog
.Llog_contents_failed:
  mov $24, %ebx
  jmp .Lclose_prog
.Lattach_failed:
  mov $25, %ebx
  jmp .Lclose_prog
.Lsend_failed:
  mov $26, %ebx
  jmp .Lclose_prog
.Lreceive_failed:
  mov $27, %ebx
  jmp .Lclose_prog
.Lpayload_failed:
  mov $28, %ebx
.Lclose_prog:
  mov %ebx, exit_code
  mov prog_fd, %ebx
  test %ebx, %ebx
  js .Lclose_saved_exit
  mov $6, %eax
  int $0x80
.Lclose_saved_exit:
  mov exit_code, %ebx
.Lclose_sockets:
  mov %ebx, exit_code
  mov socket_fds, %ebx
  test %ebx, %ebx
  js .Lclose_socket2
  mov $6, %eax
  int $0x80
.Lclose_socket2:
  mov socket_fds+4, %ebx
  test %ebx, %ebx
  js .Lexit_saved
  mov $6, %eax
  int $0x80
.Lexit_saved:
  mov exit_code, %ebx
.Lexit:
  mov $1, %eax
  int $0x80

.size _start, .-_start

.section .rodata
.align 8
filter_insns:
  .byte 0xb7, 0x00, 0x00, 0x00    # BPF_ALU64 | BPF_MOV | BPF_K, r0 = 1
  .long 1
  .byte 0x95, 0x00, 0x00, 0x00    # BPF_JMP | BPF_EXIT
  .long 0
license:
  .asciz "MIT"
success_token:
  .ascii "BPF_SOCKET_FILTER32_OK\n"
packet:
  .ascii "ABC"

.section .data
.align 8
socket_fds:
  .long -1
  .long -1
prog_fd:
  .long -1
exit_code:
  .long 0
socketpair_args:
  .long 1                           # AF_UNIX
  .long 2                           # SOCK_DGRAM
  .long 0
  .long socket_fds
setsockopt_args:
  .long -1                          # receiving fd
  .long 1                           # SOL_SOCKET
  .long 50                          # SO_ATTACH_BPF
  .long prog_fd
  .long 4
sendto_args:
  .long -1                          # sending fd
  .long packet
  .long 3
  .long 0                           # flags
  .long 0                           # dest
  .long 0                           # addrlen
recvfrom_args:
  .long -1                          # receiving fd
  .long receive_buffer
  .long 8
  .long 0                           # flags
  .long 0                           # src_addr
  .long 0                           # addrlen
.align 8
prog_load_attr:
  .zero 144
verifier_log:
  .zero 4096
receive_buffer:
  .zero 8

.section .note.GNU-stack,"",@progbits
