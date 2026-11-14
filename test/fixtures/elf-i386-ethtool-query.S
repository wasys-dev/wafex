// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-ethtool-query.S \
//     -o /tmp/elf-i386-ethtool-query
// Exercise i386 SIOCETHTOOL's nested 32-bit pointer conversion on loopback.
// ETHTOOL_GLINK is read-only and is supported by the loopback device.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_ioctl, 54
.equ SYS_socketcall, 102

.equ OP_SOCKET, 1
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SIOCETHTOOL, 0x8946
.equ ETHTOOL_GLINK, 10
.equ SUCCESS_LEN, 22

.section .text
.global _start
.type _start,@function
_start:
  mov eax, SYS_socketcall
  mov ebx, OP_SOCKET
  mov ecx, OFFSET socket_args
  int 0x80
  test eax, eax
  js .Lfail_socket
  mov DWORD PTR [socket_fd], eax

  // The 32-byte i386 ifreq contains a 32-bit pointer at union offset 16.
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCETHTOOL
  mov edx, OFFSET ifreq
  int 0x80
  test eax, eax
  js .Lfail_glink
  cmp DWORD PTR [link_value], ETHTOOL_GLINK
  jne .Lfail_query_command
  cmp DWORD PTR [link_value + 4], 1
  jne .Lfail_query_value
  cmp DWORD PTR [ifreq + 16], OFFSET link_value
  jne .Lfail_ifreq_pointer
  cmp DWORD PTR [ifreq + 20], 0x10203040
  jne .Lfail_ifreq_padding
  cmp DWORD PTR [ifreq + 24], 0x50607080
  jne .Lfail_ifreq_padding
  cmp DWORD PTR [ifreq + 28], 0x90a0b0c0
  jne .Lfail_ifreq_padding

  // A bad nested address is passed through the real ioctl fault path. The
  // descriptor error still takes precedence when both are invalid.
  mov DWORD PTR [ifreq + 16], 0xffffffff
  mov eax, SYS_ioctl
  mov ebx, -1
  mov ecx, SIOCETHTOOL
  mov edx, OFFSET ifreq
  int 0x80
  cmp eax, -9
  jne .Lfail_bad_fd

  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCETHTOOL
  mov edx, OFFSET ifreq
  int 0x80
  cmp eax, -14
  jne .Lfail_bad_inner

  mov eax, SYS_close
  mov ebx, DWORD PTR [socket_fd]
  int 0x80
  test eax, eax
  js .Lfail_close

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

.Lfail_socket:          mov ebx, 21; jmp .Lfail
.Lfail_glink:            mov ebx, 22; jmp .Lfail
.Lfail_query_command:    mov ebx, 23; jmp .Lfail
.Lfail_query_value:      mov ebx, 24; jmp .Lfail
.Lfail_ifreq_pointer:    mov ebx, 25; jmp .Lfail
.Lfail_ifreq_padding:    mov ebx, 26; jmp .Lfail
.Lfail_bad_fd:           mov ebx, 27; jmp .Lfail
.Lfail_bad_inner:        mov ebx, 28; jmp .Lfail
.Lfail_close:            mov ebx, 29; jmp .Lfail
.Lfail_output:           mov ebx, 30
.Lfail:
  mov eax, SYS_close
  mov ecx, ebx
  mov ebx, DWORD PTR [socket_fd]
  int 0x80
  mov ebx, ecx
  mov eax, SYS_exit
  int 0x80
  ud2
.size _start, .-_start

.section .rodata
.balign 4
success: .ascii "I386_ETHTOOL_GLINK_OK\n"

.section .data
.balign 4
socket_args: .long AF_INET, SOCK_DGRAM, 0
socket_fd: .long -1
ifreq:
  .ascii "lo"
  .zero 14
  .long link_value
  .long 0x10203040
  .long 0x50607080
  .long 0x90a0b0c0
.balign 4
link_value:
  .long ETHTOOL_GLINK
  .long 0
