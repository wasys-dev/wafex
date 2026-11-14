// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//   -Wl,-e,_start test/fixtures/elf-i386-socketcall-legacy.S -o /tmp/elf-i386-socketcall-legacy
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_socketcall, 102
.equ OP_SOCKET, 1
.equ OP_BIND, 2
.equ OP_CONNECT, 3
.equ OP_GETSOCKNAME, 6
.equ OP_GETPEERNAME, 7
.equ OP_SOCKETPAIR, 8
.equ OP_SEND, 9
.equ OP_RECV, 10
.equ OP_SENDTO, 11
.equ OP_RECVFROM, 12
.equ OP_SHUTDOWN, 13
.equ OP_SETSOCKOPT, 14
.equ OP_GETSOCKOPT, 15

.equ AF_UNIX, 1
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SOL_SOCKET, 1
.equ SO_REUSEADDR, 2
.equ SHUT_WR, 1

.section .text
.global _start
.type _start,@function
_start:
  // Exercise socketpair followed by pointer-bearing send/recv socketcalls.
  mov eax, SYS_socketcall
  mov ebx, OP_SOCKETPAIR
  mov ecx, OFFSET socketpair_args
  int 0x80
  test eax, eax
  js .Lfail_socketpair

  mov eax, DWORD PTR [socket_fds]
  mov DWORD PTR [send_args], eax
  mov eax, DWORD PTR [socket_fds + 4]
  mov DWORD PTR [recv_args], eax
  mov eax, SYS_socketcall
  mov ebx, OP_SEND
  mov ecx, OFFSET send_args
  int 0x80
  cmp eax, 4
  jne .Lfail_send
  mov eax, SYS_socketcall
  mov ebx, OP_RECV
  mov ecx, OFFSET recv_args
  int 0x80
  cmp eax, 4
  jne .Lfail_recv
  cmp DWORD PTR [recv_buffer], 0x4b4f4f43 // "COOK"
  jne .Lfail_recv_payload

  // Exercise the scalar shutdown route. Datagram sockets need not expose
  // stream EOF semantics, so the test does not block waiting for one.
  mov eax, DWORD PTR [socket_fds]
  mov DWORD PTR [shutdown_args], eax
  mov eax, SYS_socketcall
  mov ebx, OP_SHUTDOWN
  mov ecx, OFFSET shutdown_args
  int 0x80
  test eax, eax
  js .Lfail_shutdown

  // Create an IPv4 datagram socket, set/get a flat socket option, and bind
  // loopback to an ephemeral port.
  mov eax, SYS_socketcall
  mov ebx, OP_SOCKET
  mov ecx, OFFSET socket_args
  int 0x80
  test eax, eax
  js .Lfail_udp_socket
  mov DWORD PTR [udp_server_fd], eax
  mov DWORD PTR [sockopt_set_args], eax
  mov DWORD PTR [sockopt_get_args], eax
  mov DWORD PTR [getsockname_args], eax

  mov eax, SYS_socketcall
  mov ebx, OP_SETSOCKOPT
  mov ecx, OFFSET sockopt_set_args
  int 0x80
  test eax, eax
  js .Lfail_setsockopt
  mov eax, SYS_socketcall
  mov ebx, OP_GETSOCKOPT
  mov ecx, OFFSET sockopt_get_args
  int 0x80
  test eax, eax
  js .Lfail_getsockopt
  cmp DWORD PTR [sockopt_result], 1
  jne .Lfail_getsockopt_value
  cmp DWORD PTR [sockopt_length], 4
  jne .Lfail_getsockopt_value

  mov eax, DWORD PTR [udp_server_fd]
  mov DWORD PTR [bind_args], eax
  mov eax, SYS_socketcall
  mov ebx, OP_BIND
  mov ecx, OFFSET bind_args
  int 0x80
  test eax, eax
  js .Lfail_bind

  mov eax, SYS_socketcall
  mov ebx, OP_GETSOCKNAME
  mov ecx, OFFSET getsockname_args
  int 0x80
  test eax, eax
  js .Lfail_getsockname
  cmp DWORD PTR [server_name_length], 16
  jne .Lfail_name_value
  cmp WORD PTR [server_name], AF_INET
  jne .Lfail_name_value
  cmp WORD PTR [server_name + 2], 0
  je .Lfail_name_value
  cmp DWORD PTR [server_name + 4], 0x0100007f
  jne .Lfail_name_value

  // Connect a second UDP socket to the bound address and verify peer-name
  // output before sending a datagram back through sendto/recvfrom.
  mov eax, SYS_socketcall
  mov ebx, OP_SOCKET
  mov ecx, OFFSET socket_args
  int 0x80
  test eax, eax
  js .Lfail_udp_socket
  mov DWORD PTR [udp_client_fd], eax
  mov eax, DWORD PTR [udp_client_fd]
  mov DWORD PTR [connect_args], eax
  mov DWORD PTR [getpeername_args], eax
  mov DWORD PTR [sendto_args], eax
  mov eax, DWORD PTR [udp_server_fd]
  mov DWORD PTR [recvfrom_args], eax

  mov eax, SYS_socketcall
  mov ebx, OP_CONNECT
  mov ecx, OFFSET connect_args
  int 0x80
  test eax, eax
  js .Lfail_connect

  mov eax, SYS_socketcall
  mov ebx, OP_GETPEERNAME
  mov ecx, OFFSET getpeername_args
  int 0x80
  test eax, eax
  js .Lfail_getpeername
  cmp WORD PTR [peer_name], AF_INET
  jne .Lfail_peer_value
  mov eax, DWORD PTR [server_name + 2]
  cmp DWORD PTR [peer_name + 2], eax
  jne .Lfail_peer_value

  mov eax, SYS_socketcall
  mov ebx, OP_SENDTO
  mov ecx, OFFSET sendto_args
  int 0x80
  cmp eax, 4
  jne .Lfail_sendto
  mov eax, SYS_socketcall
  mov ebx, OP_RECVFROM
  mov ecx, OFFSET recvfrom_args
  int 0x80
  cmp eax, 4
  jne .Lfail_recvfrom
  cmp DWORD PTR [udp_recv_buffer], 0x21504455 // "UDP!"
  jne .Lfail_recvfrom_payload
  cmp DWORD PTR [peer_name_length], 16
  jne .Lfail_recvfrom

  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, 16
  int 0x80
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_socketpair:          mov ebx, 31; jmp .Lfail
.Lfail_send:                mov ebx, 32; jmp .Lfail
.Lfail_recv:                mov ebx, 33; jmp .Lfail
.Lfail_recv_payload:        mov ebx, 34; jmp .Lfail
.Lfail_shutdown:            mov ebx, 35; jmp .Lfail
.Lfail_udp_socket:          mov ebx, 37; jmp .Lfail
.Lfail_setsockopt:          mov ebx, 38; jmp .Lfail
.Lfail_getsockopt:          mov ebx, 39; jmp .Lfail
.Lfail_getsockopt_value:     mov ebx, 40; jmp .Lfail
.Lfail_bind:                mov ebx, 41; jmp .Lfail
.Lfail_getsockname:         mov ebx, 42; jmp .Lfail
.Lfail_name_value:          mov ebx, 43; jmp .Lfail
.Lfail_connect:             mov ebx, 44; jmp .Lfail
.Lfail_getpeername:         mov ebx, 45; jmp .Lfail
.Lfail_peer_value:          mov ebx, 46; jmp .Lfail
.Lfail_sendto:              mov ebx, 47; jmp .Lfail
.Lfail_recvfrom:            mov ebx, 48; jmp .Lfail
.Lfail_recvfrom_payload:    mov ebx, 49
.Lfail:
  mov eax, SYS_exit
  int 0x80
.size _start, .-_start

.section .rodata
success:
  .ascii "SOCKETCALL32_OK\n"

.section .data
.balign 4
socketpair_args:
  .long AF_UNIX, SOCK_DGRAM, 0, socket_fds
socket_fds:
  .long -1, -1
send_args:
  .long 0, socket_payload, 4, 0
recv_args:
  .long 0, recv_buffer, 8, 0
shutdown_args:
  .long 0, SHUT_WR
socket_payload:
  .ascii "COOK"
recv_buffer:
  .zero 8

socket_args:
  .long AF_INET, SOCK_DGRAM, 0
udp_server_fd:
  .long -1
udp_client_fd:
  .long -1
sockopt_one:
  .long 1
sockopt_result:
  .long 0
sockopt_length:
  .long 4
sockopt_set_args:
  .long 0, SOL_SOCKET, SO_REUSEADDR, sockopt_one, 4
sockopt_get_args:
  .long 0, SOL_SOCKET, SO_REUSEADDR, sockopt_result, sockopt_length

bind_args:
  .long 0, server_bind_address, 16
server_bind_address:
  .word AF_INET
  .word 0
  .long 0x0100007f
  .zero 8
getsockname_args:
  .long 0, server_name, server_name_length
server_name_length:
  .long 16
server_name:
  .zero 16
connect_args:
  .long 0, server_name, 16
getpeername_args:
  .long 0, peer_name, peer_name_length
peer_name_length:
  .long 16
peer_name:
  .zero 16
sendto_args:
  .long 0, udp_send_buffer, 4, 0, server_name, 16
udp_send_buffer:
  .ascii "UDP!"
recvfrom_args:
  .long 0, udp_recv_buffer, 8, 0, peer_name, peer_name_length
udp_recv_buffer:
  .zero 8

.section .note.GNU-stack,"",@progbits
