# SPDX-License-Identifier: MIT
# Wasm-only SCM_RIGHTS receive-buffer regression: the owned control buffer
# must be zeroed before the host kernel writes records, so unwritten CMSG
# alignment bytes are not copied back from private heap memory. Native Linux
# does not promise to zero those padding bytes and is not a reference for this
# check.
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-message-rights-padding.S -o /tmp/elf-message-rights-padding
.global _start
.type _start,@function

.section .text
_start:
  mov $53, %eax                  # __NR_socketpair
  mov $1, %edi                   # AF_UNIX
  mov $2, %esi                   # SOCK_DGRAM
  xor %edx, %edx
  lea socket_fds(%rip), %r10
  syscall
  test %rax, %rax
  js fail_socketpair

  mov $293, %eax                 # __NR_pipe2
  lea pipe_fds(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_pipe

  lea send_message(%rip), %rax
  lea send_iov(%rip), %rcx
  mov %rcx, send_message+16(%rip)
  lea send_control(%rip), %rcx
  mov %rcx, send_message+32(%rip)
  lea send_byte(%rip), %rcx
  mov %rcx, send_iov(%rip)
  lea recv_message(%rip), %rcx
  lea recv_iov(%rip), %rdx
  mov %rdx, recv_message+16(%rip)
  lea recv_control(%rip), %rdx
  mov %rdx, recv_message+32(%rip)
  lea recv_byte(%rip), %rdx
  mov %rdx, recv_iov(%rip)

  mov pipe_fds+4(%rip), %eax
  mov %eax, send_control+16(%rip)
  mov $46, %eax                  # __NR_sendmsg
  mov socket_fds(%rip), %edi
  lea send_message(%rip), %rsi
  xor %edx, %edx
  syscall
  cmp $1, %rax
  jne fail_send

  # Poison the guest destination. The FEX helper receives into a separate
  # zeroed host buffer and should publish zero for the untouched padding.
  movl $0xa5a5a5a5, recv_control+20(%rip)
  mov $47, %eax                  # __NR_recvmsg
  mov socket_fds+4(%rip), %edi
  lea recv_message(%rip), %rsi
  mov $0x40000000, %edx         # MSG_CMSG_CLOEXEC
  syscall
  cmp $1, %rax
  jne fail_recv

  cmpb $'R', recv_byte(%rip)
  jne fail_payload
  cmpq $20, recv_control(%rip)  # cmsg_len excludes trailing alignment pad
  jne fail_cmsg_length
  cmpq $24, recv_message+40(%rip)
  jne fail_control_length
  cmpl $0, recv_control+20(%rip)
  jne fail_padding

  mov recv_control+16(%rip), %r12d
  test %r12d, %r12d
  js fail_received_fd
  mov $72, %eax                 # __NR_fcntl(F_GETFD)
  mov %r12d, %edi
  mov $1, %esi
  xor %edx, %edx
  syscall
  test $1, %eax
  jz fail_cloexec

  mov $1, %eax                  # __NR_write through received descriptor
  mov %r12d, %edi
  lea pipe_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne fail_pipe_write
  mov $0, %eax                  # __NR_read from original pipe
  mov pipe_fds(%rip), %edi
  lea pipe_readback(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne fail_pipe_read
  cmpb $'P', pipe_readback(%rip)
  jne fail_pipe_data

  mov $3, %eax                  # close received fd and fixture fds
  mov %r12d, %edi
  syscall
  mov $3, %eax
  mov socket_fds(%rip), %edi
  syscall
  mov $3, %eax
  mov socket_fds+4(%rip), %edi
  syscall
  mov $3, %eax
  mov pipe_fds(%rip), %edi
  syscall
  mov $3, %eax
  mov pipe_fds+4(%rip), %edi
  syscall

  mov $1, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

fail_socketpair: mov $31, %edi; jmp fail
fail_pipe:       mov $32, %edi; jmp fail
fail_send:       mov $33, %edi; jmp fail
fail_recv:       mov $34, %edi; jmp fail
fail_payload:    mov $35, %edi; jmp fail
fail_cmsg_length: mov $36, %edi; jmp fail
fail_control_length: mov $37, %edi; jmp fail
fail_padding:    mov $38, %edi; jmp fail
fail_received_fd: mov $39, %edi; jmp fail
fail_cloexec:    mov $40, %edi; jmp fail
fail_pipe_write: mov $41, %edi; jmp fail
fail_pipe_read:  mov $42, %edi; jmp fail
fail_pipe_data:  mov $43, %edi; jmp fail
fail:
  mov %edi, %r13d
  mov $1, %eax
  mov $1, %edi
  lea failure(%rip), %rsi
  mov $(failure_end-failure), %edx
  syscall
  mov $60, %eax
  mov %r13d, %edi
  syscall
  ud2

.section .rodata
send_byte:
  .ascii "R"
pipe_byte:
  .ascii "P"
success:
  .ascii "MESSAGE_RIGHTS_PADDING_OK\n"
success_end:
failure:
  .ascii "MESSAGE_RIGHTS_PADDING_FAIL\n"
failure_end:

.section .data
.balign 8
socket_fds:
  .long 0, 0
pipe_fds:
  .long 0, 0
send_message:
  .quad 0
  .long 0
  .long 0
  .quad 0
  .quad 1
  .quad 0
  .quad 24
  .long 0
  .long 0
send_iov:
  .quad 0
  .quad 1
send_control:
  .quad 20
  .long 1
  .long 1
  .long 0
  .long 0
recv_message:
  .quad 0
  .long 0
  .long 0
  .quad 0
  .quad 1
  .quad 0
  .quad 24
  .long 0
  .long 0
recv_iov:
  .quad 0
  .quad 1

.section .bss
.balign 8
recv_control:
  .zero 24
recv_byte:
  .zero 1
pipe_readback:
  .zero 1

.section .note.GNU-stack,"",@progbits
