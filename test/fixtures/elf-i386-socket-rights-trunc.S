// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//   -Wl,-e,_start test/fixtures/elf-i386-socket-rights-trunc.S -o /tmp/elf-i386-socket-rights-trunc
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_pipe, 42
.equ SYS_fcntl, 55
.equ SYS_socketcall, 102
.equ SYS_sendmsg, 370
.equ SYS_recvmsg, 372

.equ OP_SOCKETPAIR, 8
.equ OP_RECVMSG, 17
.equ AF_UNIX, 1
.equ SOCK_DGRAM, 2
.equ MSG_CMSG_CLOEXEC, 0x40000000
.equ MSG_CTRUNC, 0x8
.equ F_GETFD, 1
.equ FD_CLOEXEC, 1

.section .text
.global _start
.type _start,@function
_start:
  // socketpair(AF_UNIX, SOCK_DGRAM, 0, sockets)
  mov eax, SYS_socketcall
  mov ebx, OP_SOCKETPAIR
  mov ecx, OFFSET socketpair_args
  int 0x80
  test eax, eax
  js .Lfail_socketpair

  // Two pipes make descriptor publication/cleanup independently observable.
  mov eax, SYS_pipe
  mov ebx, OFFSET pipe_a
  int 0x80
  test eax, eax
  js .Lfail_pipe_a
  mov eax, SYS_pipe
  mov ebx, OFFSET pipe_b
  int 0x80
  test eax, eax
  js .Lfail_pipe_b

  // Send both writers in one SCM_RIGHTS record.
  mov eax, DWORD PTR [pipe_a + 4]
  mov DWORD PTR [send_control + 12], eax
  mov eax, DWORD PTR [pipe_b + 4]
  mov DWORD PTR [send_control + 16], eax
  mov eax, SYS_sendmsg
  mov ebx, DWORD PTR [socket_fds]
  mov ecx, OFFSET send_header
  xor edx, edx
  int 0x80
  cmp eax, 1
  jne .Lfail_send

  // Capacity 16 fits the i386 cmsg header and one descriptor. The second
  // received descriptor must be closed; the first must remain guest-owned.
  mov eax, DWORD PTR [socket_fds + 4]
  mov DWORD PTR [recv_args], eax
  mov eax, SYS_socketcall
  mov ebx, OP_RECVMSG
  mov ecx, OFFSET recv_args
  int 0x80
  cmp eax, 1
  jne .Lfail_recv
  cmp BYTE PTR [recv_byte], 'R'
  jne .Lfail_payload
  cmp DWORD PTR [recv_header + 20], 16
  jne .Lfail_control_length
  test DWORD PTR [recv_header + 24], MSG_CTRUNC
  jz .Lfail_control_flags
  cmp DWORD PTR [recv_control], 16
  jne .Lfail_cmsg_length
  cmp DWORD PTR [recv_control + 4], 1
  jne .Lfail_cmsg_type
  cmp DWORD PTR [recv_control + 8], 1
  jne .Lfail_cmsg_type

  mov esi, DWORD PTR [recv_control + 12]
  test esi, esi
  js .Lfail_received_fd
  mov eax, SYS_fcntl
  mov ebx, esi
  mov ecx, F_GETFD
  xor edx, edx
  int 0x80
  test eax, FD_CLOEXEC
  jz .Lfail_cloexec

  // The published descriptor still writes to pipe A.
  mov eax, SYS_write
  mov ebx, esi
  mov ecx, OFFSET marker
  mov edx, 1
  int 0x80
  cmp eax, 1
  jne .Lfail_received_fd
  mov eax, 3
  mov ebx, DWORD PTR [pipe_a]
  mov ecx, OFFSET pipe_readback
  mov edx, 1
  int 0x80
  cmp eax, 1
  jne .Lfail_pipe_read
  cmp BYTE PTR [pipe_readback], 'A'
  jne .Lfail_pipe_read

  // Descriptor allocation for two SCM_RIGHTS values is consecutive. The
  // unexposed second descriptor (first+1) must have been closed by cleanup.
  mov eax, SYS_fcntl
  lea ebx, [esi + 1]
  mov ecx, F_GETFD
  xor edx, edx
  int 0x80
  cmp eax, -9
  jne .Lfail_unpublished_fd

  mov eax, SYS_close
  mov ebx, esi
  int 0x80
  mov eax, SYS_close
  mov ebx, DWORD PTR [socket_fds]
  int 0x80
  mov eax, SYS_close
  mov ebx, DWORD PTR [socket_fds + 4]
  int 0x80
  mov eax, SYS_close
  mov ebx, DWORD PTR [pipe_a]
  int 0x80
  mov eax, SYS_close
  mov ebx, DWORD PTR [pipe_a + 4]
  int 0x80
  mov eax, SYS_close
  mov ebx, DWORD PTR [pipe_b]
  int 0x80
  mov eax, SYS_close
  mov ebx, DWORD PTR [pipe_b + 4]
  int 0x80
  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, 20
  int 0x80
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_socketpair:          mov ebx, 31; jmp .Lfail
.Lfail_pipe_a:              mov ebx, 32; jmp .Lfail
.Lfail_pipe_b:              mov ebx, 33; jmp .Lfail
.Lfail_send:                mov ebx, 34; jmp .Lfail
.Lfail_recv:                mov ebx, 35; jmp .Lfail
.Lfail_payload:             mov ebx, 36; jmp .Lfail
.Lfail_control_length:      mov ebx, 37; jmp .Lfail
.Lfail_control_flags:       mov ebx, 38; jmp .Lfail
.Lfail_cmsg_length:         mov ebx, 39; jmp .Lfail
.Lfail_cmsg_type:           mov ebx, 40; jmp .Lfail
.Lfail_received_fd:         mov ebx, 41; jmp .Lfail
.Lfail_cloexec:             mov ebx, 42; jmp .Lfail
.Lfail_pipe_read:           mov ebx, 43; jmp .Lfail
.Lfail_unpublished_fd:      mov ebx, 44
.Lfail:
  mov eax, SYS_exit
  int 0x80
.size _start, .-_start

.section .rodata
send_byte:
  .ascii "R"
marker:
  .ascii "A"
success:
  .ascii "X32_RIGHTS_TRUNC_OK\n"

.section .data
.balign 4
socketpair_args:
  .long AF_UNIX, SOCK_DGRAM, 0, socket_fds
socket_fds:
  .long -1, -1
pipe_a:
  .long -1, -1
pipe_b:
  .long -1, -1
recv_byte:
  .byte 0
send_iov:
  .long send_byte, 1
send_control:
  .long 20, 1, 1, 0, 0
send_header:
  .long 0, 0, send_iov, 1, send_control, 20, 0
recv_iov:
  .long recv_byte, 1
recv_control:
  .long 0, 0, 0, 0
recv_header:
  .long 0, 0, recv_iov, 1, recv_control, 16, 0
recv_args:
  .long 0, recv_header, MSG_CMSG_CLOEXEC
pipe_readback:
  .byte 0

.section .note.GNU-stack,"",@progbits
