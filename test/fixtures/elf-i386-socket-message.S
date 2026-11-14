// SPDX-License-Identifier: MIT
.intel_syntax noprefix
.section .text
.global _start
.type _start,@function
_start:
  // socketpair(AF_UNIX, SOCK_DGRAM, 0, pair)
  mov DWORD PTR [socketpair_args + 12], OFFSET socket_fds
  mov eax, 102
  mov ebx, 8
  mov ecx, OFFSET socketpair_args
  int 0x80
  test eax, eax
  js fail_socketpair

  // pipe(pipe_fds)
  mov eax, 42
  mov ebx, OFFSET pipe_fds
  int 0x80
  test eax, eax
  js fail_pipe

  // setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &one, 4)
  mov eax, 102
  mov ebx, 14
  mov ecx, OFFSET setsockopt_args
  mov edx, DWORD PTR [socket_fds]
  mov DWORD PTR [setsockopt_args], edx
  mov DWORD PTR [setsockopt_args + 4], 1
  mov DWORD PTR [setsockopt_args + 8], 16
  mov DWORD PTR [setsockopt_args + 12], OFFSET option_one
  mov DWORD PTR [setsockopt_args + 16], 4
  int 0x80
  test eax, eax
  js fail_passcred

  // setsockopt(pair[1], SOL_SOCKET, SO_TIMESTAMP_OLD, &one, 4)
  mov DWORD PTR [setsockopt_args + 8], 29
  mov eax, 102
  mov ebx, 14
  mov ecx, OFFSET setsockopt_args
  int 0x80
  test eax, eax
  js fail_timestamp

  // Send one byte and pass the pipe writer in a 32-bit cmsghdr.
  mov DWORD PTR [send_iov], OFFSET send_byte
  mov DWORD PTR [send_iov + 4], 1
  mov DWORD PTR [send_control], 16
  mov DWORD PTR [send_control + 4], 1
  mov DWORD PTR [send_control + 8], 1
  mov edx, DWORD PTR [pipe_fds + 4]
  mov DWORD PTR [send_control + 12], edx
  mov DWORD PTR [send_hdr + 8], OFFSET send_iov
  mov DWORD PTR [send_hdr + 12], 1
  mov DWORD PTR [send_hdr + 16], OFFSET send_control
  mov DWORD PTR [send_hdr + 20], 16
  mov eax, 370
  mov ebx, DWORD PTR [socket_fds + 4]
  mov ecx, OFFSET send_hdr
  xor edx, edx
  int 0x80
  cmp eax, 1
  jne fail_sendmsg

  // socketcall(SYS_RECVMSG, [fd, &recv_hdr, MSG_CMSG_CLOEXEC])
  mov DWORD PTR [recv_args], 0
  mov edx, DWORD PTR [socket_fds]
  mov DWORD PTR [recv_args], edx
  mov DWORD PTR [recv_args + 4], OFFSET recv_hdr
  mov DWORD PTR [recv_args + 8], 0x40000000
  mov eax, 102
  mov ebx, 17
  mov ecx, OFFSET recv_args
  int 0x80
  cmp eax, 1
  jne fail_recvmsg
  cmp BYTE PTR [recv_byte], 'Q'
  jne fail_payload

  // Parse the returned compat control chain. It must contain rights, creds,
  // and an OLD timestamp whose payload consists of two signed 32-bit words.
  mov esi, OFFSET recv_control
  mov ecx, DWORD PTR [recv_hdr + 20]
  xor edi, edi
parse_control:
  cmp ecx, 12
  jb finish_control
  mov eax, DWORD PTR [esi]
  cmp eax, 12
  jb fail_control
  cmp eax, ecx
  ja fail_control
  mov edx, DWORD PTR [esi + 4]
  cmp edx, 1
  jne next_control
  mov edx, DWORD PTR [esi + 8]
  cmp edx, 1
  je got_rights
  cmp edx, 2
  je got_creds
  cmp edx, 29
  je got_timestamp
  jmp next_control
got_rights:
  cmp eax, 16
  jb fail_control
  mov ebp, DWORD PTR [esi + 12]
  or edi, 1
  jmp next_control
got_creds:
  cmp eax, 24
  jb fail_control
  mov edx, DWORD PTR [esi + 12]
  test edx, edx
  jle fail_control
  or edi, 2
  jmp next_control
got_timestamp:
  cmp eax, 20
  jb fail_control
  or edi, 4
next_control:
  add eax, 3
  and eax, -4
  cmp eax, ecx
  ja fail_control
  add esi, eax
  sub ecx, eax
  jmp parse_control
finish_control:
  cmp edi, 7
  jne fail_control
  test ebp, ebp
  jle fail_control

  // MSG_CMSG_CLOEXEC was honored by the real compat receive path.
  mov eax, 55
  mov ebx, ebp
  mov ecx, 1
  int 0x80
  test eax, 1
  jz fail_cloexec

  // Exercise the received descriptor against the original pipe.
  mov eax, 4
  mov ebx, ebp
  mov ecx, OFFSET pipe_write_byte
  mov edx, 1
  int 0x80
  cmp eax, 1
  jne fail_received_fd
  mov eax, 3
  mov ebx, DWORD PTR [pipe_fds]
  mov ecx, OFFSET pipe_read_byte
  mov edx, 1
  int 0x80
  cmp eax, 1
  jne fail_received_fd
  cmp BYTE PTR [pipe_read_byte], 'R'
  jne fail_received_fd

  // Exercise the inverse call routes as well: socketcall sendmsg followed by
  // the direct i386 recvmsg syscall.
  mov BYTE PTR [send_byte], 'S'
  mov DWORD PTR [send_hdr + 20], 0
  mov edx, DWORD PTR [socket_fds + 4]
  mov DWORD PTR [recv_args], edx
  mov DWORD PTR [recv_args + 4], OFFSET send_hdr
  mov DWORD PTR [recv_args + 8], 0
  mov eax, 102
  mov ebx, 16
  mov ecx, OFFSET recv_args
  int 0x80
  test eax, eax
  js fail_socketcall_sendmsg
  mov eax, 372
  mov ebx, DWORD PTR [socket_fds]
  mov ecx, OFFSET recv_hdr
  xor edx, edx
  int 0x80
  cmp eax, 1
  jne fail_direct_recvmsg
  cmp BYTE PTR [recv_byte], 'S'
  jne fail_direct_recvmsg

  mov eax, 4
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, OFFSET success_len
  int 0x80
  mov eax, 1
  mov ebx, 7
  int 0x80

fail_socketpair: mov ebx, 31; jmp fail
fail_pipe: mov ebx, 32; jmp fail
fail_passcred: mov ebx, 33; jmp fail
fail_timestamp: mov ebx, 34; jmp fail
fail_sendmsg: mov ebx, 35; jmp fail
fail_recvmsg: mov ebx, 36; jmp fail
fail_payload: mov ebx, 37; jmp fail
fail_control: mov ebx, 38; jmp fail
fail_cloexec: mov ebx, 39; jmp fail
fail_received_fd: mov ebx, 40; jmp fail
fail_socketcall_sendmsg: mov ebx, 41; jmp fail
fail_direct_recvmsg: mov ebx, 42; jmp fail
fail:
  mov eax, 1
  int 0x80

.section .data
.align 4
socketpair_args: .long 1, 2, 0, 0
socket_fds: .long 0, 0
pipe_fds: .long 0, 0
option_one: .long 1
setsockopt_args: .long 0, 0, 0, 0, 0
send_byte: .byte 'Q'
send_iov: .long 0, 0
send_control: .space 16
send_hdr: .space 28
recv_byte: .byte 0
recv_iov: .long recv_byte, 1
recv_control: .space 128
recv_hdr:
  .long 0, 0
  .long recv_iov, 1
  .long recv_control, 128
  .long 0
recv_args: .long 0, 0, 0
pipe_write_byte: .byte 'R'
pipe_read_byte: .byte 0
success: .ascii "X32_SENDMSG_RECVMSG_OK\n"
.set success_len, . - success
