# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Create a datagram socket pair. The filter is attached to the receiving
  # socket below.
  mov $53, %eax                   # __NR_socketpair
  mov $1, %edi                    # AF_UNIX
  mov $2, %esi                    # SOCK_DGRAM
  xor %edx, %edx
  lea socket_fds(%rip), %r10
  syscall
  test %rax, %rax
  js .Lsocketpair_failed

  # BPF_PROG_TYPE_SOCKET_FILTER: return 1, so the kernel retains only the
  # first byte of each datagram.
  movl $1, prog_load_attr(%rip)
  movl $2, prog_load_attr+4(%rip)
  lea filter_insns(%rip), %rcx
  mov %rcx, prog_load_attr+8(%rip)
  lea license(%rip), %rcx
  mov %rcx, prog_load_attr+16(%rip)
  movl $1, prog_load_attr+24(%rip) # verifier log level
  movl $4096, prog_load_attr+28(%rip)
  lea verifier_log(%rip), %rcx
  mov %rcx, prog_load_attr+32(%rip)
  movl $0xffffffff, prog_load_attr+140(%rip)

  mov $321, %eax                  # __NR_bpf
  mov $5, %edi                    # BPF_PROG_LOAD
  lea prog_load_attr(%rip), %rsi
  mov $144, %edx                  # through log_true_size
  syscall
  test %rax, %rax
  js .Lbpf_load_failed
  mov %eax, prog_fd(%rip)
  cmpl $0xffffffff, prog_load_attr+140(%rip)
  je .Llog_size_failed
  cmpl $0, prog_load_attr+140(%rip)
  je .Llog_size_failed
  cmpb $0, verifier_log(%rip)
  je .Llog_contents_failed

  # SO_ATTACH_BPF takes an int program fd.
  mov $54, %eax                   # __NR_setsockopt
  mov socket_fds+4(%rip), %edi
  mov $1, %esi                    # SOL_SOCKET
  mov $50, %edx                   # SO_ATTACH_BPF
  lea prog_fd(%rip), %r10
  mov $4, %r8d
  syscall
  test %rax, %rax
  js .Lattach_failed

  # Send three bytes; the receiving socket should expose only byte zero.
  mov $44, %eax                   # __NR_sendto
  mov socket_fds(%rip), %edi
  lea packet(%rip), %rsi
  mov $3, %edx
  xor %r10d, %r10d                # flags
  xor %r8d, %r8d                  # dest = NULL
  xor %r9d, %r9d                  # addrlen = 0
  syscall
  cmp $3, %rax
  jne .Lsend_failed

  mov $45, %eax                   # __NR_recvfrom
  mov socket_fds+4(%rip), %edi
  lea receive_buffer(%rip), %rsi
  mov $8, %edx
  xor %r10d, %r10d                # flags
  xor %r8d, %r8d                  # src_addr = NULL
  xor %r9d, %r9d                  # addrlen = NULL
  syscall
  cmp $1, %rax
  jne .Lreceive_failed
  cmpb $'A', receive_buffer(%rip)
  jne .Lpayload_failed

  mov $3, %eax                    # __NR_close
  mov socket_fds(%rip), %edi
  syscall
  mov $3, %eax
  mov socket_fds+4(%rip), %edi
  syscall
  mov $3, %eax
  mov prog_fd(%rip), %edi
  syscall
  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $21, %edx
  syscall
  mov $60, %eax                   # __NR_exit
  mov $7, %edi
  syscall

.Lsocketpair_failed:
  mov $11, %edi
  jmp .Lexit
.Lbpf_load_failed:
  mov $12, %edi
  jmp .Lclose_sockets
.Llog_size_failed:
  mov $13, %edi
  jmp .Lclose_prog
.Llog_contents_failed:
  mov $14, %edi
  jmp .Lclose_prog
.Lattach_failed:
  mov $15, %edi
  jmp .Lclose_prog
.Lsend_failed:
  mov $16, %edi
  jmp .Lclose_prog
.Lreceive_failed:
  mov $17, %edi
  jmp .Lclose_prog
.Lpayload_failed:
  mov $18, %edi
.Lclose_prog:
  mov %edi, exit_code(%rip)
  mov prog_fd(%rip), %edi
  test %edi, %edi
  js .Lclose_saved_exit
  mov $3, %eax
  syscall
.Lclose_saved_exit:
  mov exit_code(%rip), %edi
.Lclose_sockets:
  mov %edi, exit_code(%rip)
  mov socket_fds(%rip), %edi
  test %edi, %edi
  js .Lclose_socket2
  mov $3, %eax
  syscall
.Lclose_socket2:
  mov socket_fds+4(%rip), %edi
  test %edi, %edi
  js .Lexit_saved
  mov $3, %eax
  syscall
.Lexit_saved:
  mov exit_code(%rip), %edi
.Lexit:
  mov $60, %eax
  syscall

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
  .ascii "BPF_SOCKET_FILTER_OK\n"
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
.align 8
prog_load_attr:
  .zero 144
verifier_log:
  .zero 4096
receive_buffer:
  .zero 8

.section .note.GNU-stack,"",@progbits
