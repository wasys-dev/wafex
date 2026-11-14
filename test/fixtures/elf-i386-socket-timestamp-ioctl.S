// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-socket-timestamp-ioctl.S \
//     -o /tmp/elf-i386-socket-timestamp-ioctl
// Exercise the i386 old time32 and new time64 socket timestamp ioctl layouts
// through a private UDP loopback pair. No external network traffic is used.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_ioctl, 54
.equ SYS_socketcall, 102

.equ OP_SOCKET, 1
.equ OP_BIND, 2
.equ OP_GETSOCKNAME, 6
.equ OP_SENDTO, 11
.equ OP_RECV, 10

.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ PAYLOAD_LEN, 6
.equ SUCCESS_LEN, 31

.equ SIOCGSTAMP_OLD, 0x8906
.equ SIOCGSTAMPNS_OLD, 0x8907
.equ SIOCGSTAMP_NEW, 0x80108906
.equ SIOCGSTAMPNS_NEW, 0x80108907

.section .text
.global _start
.type _start,@function
_start:
  // Create and bind the receiver to IPv4 loopback on an ephemeral port.
  mov eax, SYS_socketcall
  mov ebx, OP_SOCKET
  mov ecx, OFFSET socket_args
  int 0x80
  test eax, eax
  js .Lfail_socket
  mov DWORD PTR [receiver_fd], eax

  mov eax, DWORD PTR [receiver_fd]
  mov DWORD PTR [bind_args], eax
  mov eax, SYS_socketcall
  mov ebx, OP_BIND
  mov ecx, OFFSET bind_args
  int 0x80
  test eax, eax
  js .Lfail_bind

  mov eax, DWORD PTR [receiver_fd]
  mov DWORD PTR [getsockname_args], eax
  mov eax, SYS_socketcall
  mov ebx, OP_GETSOCKNAME
  mov ecx, OFFSET getsockname_args
  int 0x80
  test eax, eax
  js .Lfail_getsockname
  cmp DWORD PTR [sockaddr_length], 16
  jne .Lfail_getsockname

  // Before any packet is received, the kernel's ENOENT takes precedence over
  // an invalid guest output pointer. An invalid fd likewise remains EBADF.
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [receiver_fd]
  mov ecx, SIOCGSTAMP_OLD
  mov edx, 0xffffffff
  int 0x80
  cmp eax, -2
  jne .Lfail_no_timestamp_order

  mov eax, SYS_ioctl
  mov ebx, -1
  mov ecx, SIOCGSTAMP_NEW
  mov edx, 0xffffffff
  int 0x80
  cmp eax, -9
  jne .Lfail_bad_fd_order

  // Send one datagram from a second socket to create the receive timestamp.
  mov eax, SYS_socketcall
  mov ebx, OP_SOCKET
  mov ecx, OFFSET socket_args
  int 0x80
  test eax, eax
  js .Lfail_socket
  mov DWORD PTR [sender_fd], eax

  mov eax, DWORD PTR [sender_fd]
  mov DWORD PTR [sendto_args], eax
  mov eax, SYS_socketcall
  mov ebx, OP_SENDTO
  mov ecx, OFFSET sendto_args
  int 0x80
  cmp eax, PAYLOAD_LEN
  jne .Lfail_send

  // The receiver consumes the datagram before querying its timestamp.
  mov eax, DWORD PTR [receiver_fd]
  mov DWORD PTR [recv_args], eax
  mov eax, SYS_socketcall
  mov ebx, OP_RECV
  mov ecx, OFFSET recv_args
  int 0x80
  cmp eax, PAYLOAD_LEN
  jne .Lfail_recv
  mov eax, DWORD PTR [recv_buffer]
  cmp eax, DWORD PTR [payload]
  jne .Lfail_recv

  // Old timeval32 (8B) and time64 timeval (16B).
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [receiver_fd]
  mov ecx, SIOCGSTAMP_OLD
  mov edx, OFFSET old_timeval
  int 0x80
  test eax, eax
  js .Lfail_old_timeval
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [receiver_fd]
  mov ecx, SIOCGSTAMP_NEW
  mov edx, OFFSET new_timeval
  int 0x80
  test eax, eax
  js .Lfail_new_timeval
  cmp DWORD PTR [old_timeval], 0
  jle .Lfail_timeval_value
  cmp DWORD PTR [old_timeval], 0x7fffffff
  ja .Lfail_timeval_value
  mov eax, DWORD PTR [old_timeval]
  cmp eax, DWORD PTR [new_timeval]
  jne .Lfail_timeval_value
  cmp DWORD PTR [new_timeval + 4], 0
  jne .Lfail_timeval_value
  mov eax, DWORD PTR [old_timeval + 4]
  cmp eax, DWORD PTR [new_timeval + 8]
  jne .Lfail_timeval_value
  cmp DWORD PTR [old_timeval + 4], 1000000
  jae .Lfail_timeval_value
  cmp DWORD PTR [old_timeval_canary], 0x51a7c0de
  jne .Lfail_timeval_width
  cmp DWORD PTR [new_timeval_canary], 0x91b3d5f7
  jne .Lfail_timeval_width

  // Old timespec32 (8B) and time64 timespec (16B).
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [receiver_fd]
  mov ecx, SIOCGSTAMPNS_OLD
  mov edx, OFFSET old_timespec
  int 0x80
  test eax, eax
  js .Lfail_old_timespec
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [receiver_fd]
  mov ecx, SIOCGSTAMPNS_NEW
  mov edx, OFFSET new_timespec
  int 0x80
  test eax, eax
  js .Lfail_new_timespec
  mov eax, DWORD PTR [old_timespec]
  cmp eax, DWORD PTR [old_timeval]
  jne .Lfail_timespec_value
  mov eax, DWORD PTR [old_timespec + 4]
  cmp eax, DWORD PTR [new_timespec + 8]
  jne .Lfail_timespec_value
  mov eax, DWORD PTR [new_timespec]
  cmp eax, DWORD PTR [old_timespec]
  jne .Lfail_timespec_value
  cmp DWORD PTR [new_timespec + 4], 0
  jne .Lfail_timespec_value
  cmp DWORD PTR [old_timespec + 4], 1000000000
  jae .Lfail_timespec_value
  cmp DWORD PTR [old_timespec_canary], 0x2ac46e80
  jne .Lfail_timespec_width
  cmp DWORD PTR [new_timespec_canary], 0xc82f6a14
  jne .Lfail_timespec_width

  // With a timestamp available, a bad output address is now an EFAULT.
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [receiver_fd]
  mov ecx, SIOCGSTAMPNS_NEW
  mov edx, 0xffffffff
  int 0x80
  cmp eax, -14
  jne .Lfail_copyout_fault

  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, SUCCESS_LEN
  int 0x80
  cmp eax, SUCCESS_LEN
  jne .Lfail_output

  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_socket:              mov ebx, 21; jmp .Lfail
.Lfail_bind:                mov ebx, 22; jmp .Lfail
.Lfail_getsockname:         mov ebx, 23; jmp .Lfail
.Lfail_no_timestamp_order:  mov ebx, 24; jmp .Lfail
.Lfail_bad_fd_order:        mov ebx, 25; jmp .Lfail
.Lfail_send:                mov ebx, 26; jmp .Lfail
.Lfail_recv:                mov ebx, 27; jmp .Lfail
.Lfail_old_timeval:         mov ebx, 28; jmp .Lfail
.Lfail_new_timeval:         mov ebx, 29; jmp .Lfail
.Lfail_timeval_value:       mov ebx, 30; jmp .Lfail
.Lfail_timeval_width:       mov ebx, 31; jmp .Lfail
.Lfail_old_timespec:        mov ebx, 32; jmp .Lfail
.Lfail_new_timespec:        mov ebx, 33; jmp .Lfail
.Lfail_timespec_value:      mov ebx, 34; jmp .Lfail
.Lfail_timespec_width:      mov ebx, 35; jmp .Lfail
.Lfail_copyout_fault:       mov ebx, 36; jmp .Lfail
.Lfail_output:              mov ebx, 37
.Lfail:
  mov eax, SYS_exit
  int 0x80
  ud2
.size _start, .-_start

.section .rodata
.balign 4
payload: .ascii "stamp!"
success: .ascii "I386_SOCKET_TIMESTAMP_IOCTL_OK\n"

.section .data
.balign 4
socket_args: .long AF_INET, SOCK_DGRAM, 0
bind_args: .long 0, sockaddr, 16
getsockname_args: .long 0, sockaddr, sockaddr_length
sendto_args: .long 0, payload, PAYLOAD_LEN, 0, sockaddr, 16
recv_args: .long 0, recv_buffer, PAYLOAD_LEN, 0
sockaddr_length: .long 16
sockaddr:
  .word AF_INET
  .word 0
  .long 0x0100007f
  .zero 8
recv_buffer: .space 8
receiver_fd: .long -1
sender_fd: .long -1
old_timeval: .long 0, 0
old_timeval_canary: .long 0x51a7c0de
new_timeval: .long 0, 0, 0, 0
new_timeval_canary: .long 0x91b3d5f7
old_timespec: .long 0, 0
old_timespec_canary: .long 0x2ac46e80
new_timespec: .long 0, 0, 0, 0
new_timespec_canary: .long 0xc82f6a14
