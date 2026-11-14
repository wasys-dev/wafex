// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static -no-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-mmsg.S \
//   -o /tmp/elf-i386-mmsg
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_socketcall, 102
.equ SYS_mprotect, 125
.equ SYS_recvfrom, 371
.equ SYS_sendmmsg, 345
.equ SYS_recvmmsg, 337
.equ SYS_recvmmsg_time64, 417
.equ SYS_socketpair, 360

.equ AF_UNIX, 1
.equ SOCK_DGRAM, 2
.equ PROT_READ, 1
.equ PAGE_SIZE, 4096
.equ SOCKCALL_RECVMMSG, 19
.equ SOCKCALL_SENDMMSG, 20

.section .text
.global _start
.type _start,@function
_start:
  // socketpair(AF_UNIX, SOCK_DGRAM, 0, socket_fds)
  mov eax, SYS_socketpair
  mov ebx, AF_UNIX
  mov ecx, SOCK_DGRAM
  xor edx, edx
  mov esi, OFFSET socket_fds
  int 0x80
  test eax, eax
  js .Lfail_socketpair

  // Send two datagrams in one direct i386 sendmmsg call.
  mov eax, SYS_sendmmsg
  mov ebx, DWORD PTR [socket_fds]
  mov ecx, OFFSET send_messages
  mov edx, 2
  xor esi, esi
  int 0x80
  cmp eax, 2
  jne .Lfail_sendmmsg_direct
  cmp DWORD PTR [send_messages + 28], 4
  jne .Lfail_sendmmsg_lengths
  cmp DWORD PTR [send_messages + 60], 4
  jne .Lfail_sendmmsg_lengths

  // Receive both with direct recvmmsg and a 32-bit timespec.
  mov eax, SYS_recvmmsg
  mov ebx, DWORD PTR [socket_fds + 4]
  mov ecx, OFFSET receive_messages
  mov edx, 2
  xor esi, esi
  mov edi, OFFSET timeout32
  int 0x80
  cmp eax, 2
  jne .Lfail_recvmmsg_time32
  cmp DWORD PTR [receive_messages + 28], 4
  jne .Lfail_recv_lengths
  cmp DWORD PTR [receive_messages + 60], 4
  jne .Lfail_recv_lengths
  cmp DWORD PTR [receive_first], 0x31474d4d // "MMG1"
  jne .Lfail_recv_payload
  cmp DWORD PTR [receive_second], 0x32474d4d // "MMG2"
  jne .Lfail_recv_payload

  // Exercise socketcall sendmmsg/recvmmsg with the 32-bit argument vector.
  mov eax, DWORD PTR [socket_fds]
  mov DWORD PTR [socketcall_send_args], eax
  mov eax, DWORD PTR [socket_fds + 4]
  mov DWORD PTR [socketcall_receive_args], eax
  mov eax, SYS_socketcall
  mov ebx, SOCKCALL_SENDMMSG
  mov ecx, OFFSET socketcall_send_args
  int 0x80
  cmp eax, 1
  jne .Lfail_sendmmsg_socketcall
  cmp DWORD PTR [socketcall_send_message + 28], 4
  jne .Lfail_sendmmsg_socketcall

  mov eax, SYS_socketcall
  mov ebx, SOCKCALL_RECVMMSG
  mov ecx, OFFSET socketcall_receive_args
  int 0x80
  cmp eax, 1
  jne .Lfail_recvmmsg_socketcall
  cmp DWORD PTR [socketcall_receive_message + 28], 4
  jne .Lfail_recvmmsg_socketcall
  cmp DWORD PTR [socketcall_receive_buffer], 0x33474d4d // "MMG3"
  jne .Lfail_recvmmsg_socketcall

  // Exercise the distinct 64-bit timeout syscall on the 32-bit ABI.
  mov eax, SYS_sendmmsg
  mov ebx, DWORD PTR [socket_fds]
  mov ecx, OFFSET time64_send_message
  mov edx, 1
  xor esi, esi
  int 0x80
  cmp eax, 1
  jne .Lfail_sendmmsg_time64
  mov eax, SYS_recvmmsg_time64
  mov ebx, DWORD PTR [socket_fds + 4]
  mov ecx, OFFSET time64_receive_message
  mov edx, 1
  xor esi, esi
  mov edi, OFFSET timeout64
  int 0x80
  cmp eax, 1
  jne .Lfail_recvmmsg_time64
  cmp DWORD PTR [time64_receive_message + 28], 4
  jne .Lfail_recvmmsg_time64
  cmp DWORD PTR [time64_receive_buffer], 0x34474d4d // "MMG4"
  jne .Lfail_recvmmsg_time64

  // Queue a bad-length-target receive followed by a second datagram. The
  // first mmsghdr is readable but its msg_len field is on a read-only page.
  // The adapter must consume only that first message; the next stays queued.
  mov eax, SYS_sendmmsg
  mov ebx, DWORD PTR [socket_fds]
  mov ecx, OFFSET fault_send_messages
  mov edx, 2
  xor esi, esi
  int 0x80
  cmp eax, 2
  jne .Lfail_fault_queue

  mov eax, SYS_mprotect
  mov ebx, OFFSET fault_receive_messages
  mov ecx, PAGE_SIZE
  mov edx, PROT_READ
  int 0x80
  test eax, eax
  js .Lfail_mprotect

  mov eax, SYS_recvmmsg
  mov ebx, DWORD PTR [socket_fds + 4]
  mov ecx, OFFSET fault_receive_messages
  mov edx, 2
  xor esi, esi
  xor edi, edi
  int 0x80
  cmp eax, -14 // -EFAULT after receiving the first datagram
  jne .Lfail_bad_msglen_result

  mov eax, SYS_recvfrom
  mov ebx, DWORD PTR [socket_fds + 4]
  mov ecx, OFFSET remaining_buffer
  mov edx, 8
  xor esi, esi
  xor edi, edi
  xor ebp, ebp
  int 0x80
  cmp eax, 4
  jne .Lfail_suffix_consumed
  cmp DWORD PTR [remaining_buffer], 0x5458454e // "NEXT"
  jne .Lfail_suffix_payload

  mov eax, SYS_close
  mov ebx, DWORD PTR [socket_fds]
  int 0x80
  mov eax, SYS_close
  mov ebx, DWORD PTR [socket_fds + 4]
  int 0x80
  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, 12
  int 0x80
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_socketpair:            mov ebx, 31; jmp .Lfail
.Lfail_sendmmsg_direct:       mov ebx, 32; jmp .Lfail
.Lfail_sendmmsg_lengths:      mov ebx, 33; jmp .Lfail
.Lfail_recvmmsg_time32:       mov ebx, 34; jmp .Lfail
.Lfail_recv_lengths:          mov ebx, 35; jmp .Lfail
.Lfail_recv_payload:          mov ebx, 36; jmp .Lfail
.Lfail_sendmmsg_socketcall:   mov ebx, 37; jmp .Lfail
.Lfail_recvmmsg_socketcall:   mov ebx, 38; jmp .Lfail
.Lfail_sendmmsg_time64:       mov ebx, 39; jmp .Lfail
.Lfail_recvmmsg_time64:       mov ebx, 40; jmp .Lfail
.Lfail_fault_queue:           mov ebx, 41; jmp .Lfail
.Lfail_mprotect:              mov ebx, 42; jmp .Lfail
.Lfail_bad_msglen_result:     mov ebx, 43; jmp .Lfail
.Lfail_suffix_consumed:       mov ebx, 44; jmp .Lfail
.Lfail_suffix_payload:        mov ebx, 45
.Lfail:
  mov eax, SYS_exit
  int 0x80
.size _start, .-_start

.section .rodata
success:
  .ascii "X32_MMSG_OK\n"
success_end:

.section .data
.balign 4
socket_fds:
  .long -1, -1

send_messages:
  .long 0, 0, send_iov1, 1, 0, 0, 0, 0
  .long 0, 0, send_iov2, 1, 0, 0, 0, 0
send_iov1:
  .long send_payload1, 4
send_iov2:
  .long send_payload2, 4
send_payload1:
  .ascii "MMG1"
send_payload2:
  .ascii "MMG2"

receive_messages:
  .long 0, 0, receive_iov1, 1, 0, 0, 0, 0
  .long 0, 0, receive_iov2, 1, 0, 0, 0, 0
receive_iov1:
  .long receive_first, 8
receive_iov2:
  .long receive_second, 8
receive_first:
  .zero 8
receive_second:
  .zero 8
timeout32:
  .long 2, 0

socketcall_send_message:
  .long 0, 0, socketcall_send_iov, 1, 0, 0, 0, 0
socketcall_send_iov:
  .long socketcall_send_buffer, 4
socketcall_send_buffer:
  .ascii "MMG3"
socketcall_send_args:
  .long 0, socketcall_send_message, 1, 0

socketcall_receive_message:
  .long 0, 0, socketcall_receive_iov, 1, 0, 0, 0, 0
socketcall_receive_iov:
  .long socketcall_receive_buffer, 8
socketcall_receive_buffer:
  .zero 8
socketcall_receive_timeout:
  .long 2, 0
socketcall_receive_args:
  .long 0, socketcall_receive_message, 1, 0, socketcall_receive_timeout

time64_send_message:
  .long 0, 0, time64_send_iov, 1, 0, 0, 0, 0
time64_send_iov:
  .long time64_send_buffer, 4
time64_send_buffer:
  .ascii "MMG4"
time64_receive_message:
  .long 0, 0, time64_receive_iov, 1, 0, 0, 0, 0
time64_receive_iov:
  .long time64_receive_buffer, 8
time64_receive_buffer:
  .zero 8
timeout64:
  .quad 2, 0

fault_send_messages:
  .long 0, 0, fault_send_iov1, 1, 0, 0, 0, 0
  .long 0, 0, fault_send_iov2, 1, 0, 0, 0, 0
fault_send_iov1:
  .long fault_send_payload1, 4
fault_send_iov2:
  .long fault_send_payload2, 4
fault_send_payload1:
  .ascii "DROP"
fault_send_payload2:
  .ascii "NEXT"

.balign PAGE_SIZE
fault_receive_messages:
  .long 0, 0, fault_receive_iov1, 1, 0, 0, 0, 0
  .long 0, 0, fault_receive_iov2, 1, 0, 0, 0, 0
fault_receive_iov1:
  .long fault_receive_buffer1, 8
fault_receive_iov2:
  .long fault_receive_buffer2, 8
  .zero PAGE_SIZE - 80

.balign 4
fault_receive_buffer1:
  .zero 8
fault_receive_buffer2:
  .zero 8

remaining_buffer:
  .zero 8

// The syscall socketcall argument vectors above are patched with descriptors
// after socketpair succeeds.
.section .note.GNU-stack,"",@progbits
