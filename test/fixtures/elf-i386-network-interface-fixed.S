// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-network-interface-fixed.S \
//     -o /tmp/elf-i386-network-interface-fixed
// Exercise fixed-layout i386 ifreq getter conversion and a no-op MTU setter on
// loopback. The setter may report EPERM on hosts without CAP_NET_ADMIN.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_ioctl, 54
.equ SYS_socketcall, 102

.equ OP_SOCKET, 1
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ IFF_LOOPBACK, 0x8
.equ SIOCGIFFLAGS, 0x8913
.equ SIOCGIFADDR, 0x8915
.equ SIOCGIFMTU, 0x8921
.equ SIOCSIFMTU, 0x8922
.equ SUCCESS_SETTER_LEN, 24
.equ SUCCESS_UNPRIVILEGED_LEN, 34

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

  // SIOCGIFMTU writes a 32-bit integer into the 32-byte guest ifreq.
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCGIFMTU
  mov edx, OFFSET ifreq
  int 0x80
  test eax, eax
  js .Lfail_mtu
  mov eax, DWORD PTR [ifreq + 16]
  test eax, eax
  jle .Lfail_mtu_value
  mov DWORD PTR [saved_mtu], eax
  cmp DWORD PTR [ifreq + 20], 0x10203040
  jne .Lfail_mtu_padding
  cmp DWORD PTR [ifreq + 24], 0x50607080
  jne .Lfail_mtu_padding
  cmp DWORD PTR [ifreq + 28], 0x90a0b0c0
  jne .Lfail_mtu_padding

  // SIOCGIFFLAGS returns a 16-bit flags field at union offset zero.
  mov DWORD PTR [ifreq + 16], 0x13572468
  mov DWORD PTR [ifreq + 20], 0x10203040
  mov DWORD PTR [ifreq + 24], 0x50607080
  mov DWORD PTR [ifreq + 28], 0x90a0b0c0
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCGIFFLAGS
  mov edx, OFFSET ifreq
  int 0x80
  test eax, eax
  js .Lfail_flags
  test WORD PTR [ifreq + 16], IFF_LOOPBACK
  jz .Lfail_flags_value
  cmp DWORD PTR [ifreq + 20], 0x10203040
  jne .Lfail_flags_padding
  cmp DWORD PTR [ifreq + 24], 0x50607080
  jne .Lfail_flags_padding
  cmp DWORD PTR [ifreq + 28], 0x90a0b0c0
  jne .Lfail_flags_padding

  // SIOCGIFADDR validates sockaddr family and the loopback IPv4 address.
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCGIFADDR
  mov edx, OFFSET ifreq
  int 0x80
  test eax, eax
  js .Lfail_addr
  cmp WORD PTR [ifreq + 16], AF_INET
  jne .Lfail_addr_value
  cmp DWORD PTR [ifreq + 20], 0x0100007f
  jne .Lfail_addr_value

  // Set the existing MTU back to the value just read. This is a no-op when
  // permitted; EPERM is reported distinctly on an unprivileged native host.
  mov DWORD PTR [ifreq], 0x00006f6c
  mov DWORD PTR [ifreq + 4], 0
  mov DWORD PTR [ifreq + 8], 0
  mov DWORD PTR [ifreq + 12], 0
  mov eax, DWORD PTR [saved_mtu]
  mov DWORD PTR [ifreq + 16], eax
  mov DWORD PTR [ifreq + 20], 0x10203040
  mov DWORD PTR [ifreq + 24], 0x50607080
  mov DWORD PTR [ifreq + 28], 0x90a0b0c0
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCSIFMTU
  mov edx, OFFSET ifreq
  int 0x80
  test eax, eax
  jz .Lsetter_success
  cmp eax, -1
  je .Lsetter_permission_denied
  jmp .Lfail_setter

.Lsetter_success:
  // Setter calls must not copy the kernel's host ifreq back over guest input.
  mov eax, DWORD PTR [saved_mtu]
  cmp DWORD PTR [ifreq + 16], eax
  jne .Lfail_setter_copyback
  cmp DWORD PTR [ifreq + 20], 0x10203040
  jne .Lfail_setter_copyback
  cmp DWORD PTR [ifreq + 24], 0x50607080
  jne .Lfail_setter_copyback
  cmp DWORD PTR [ifreq + 28], 0x90a0b0c0
  jne .Lfail_setter_copyback
  mov ecx, OFFSET success_setter
  mov edx, SUCCESS_SETTER_LEN
  jmp .Lwrite_success

.Lsetter_permission_denied:
  mov ecx, OFFSET success_unprivileged
  mov edx, SUCCESS_UNPRIVILEGED_LEN

.Lwrite_success:
  mov eax, SYS_close
  mov ebx, DWORD PTR [socket_fd]
  int 0x80
  test eax, eax
  js .Lfail_close

  mov eax, SYS_write
  mov ebx, 1
  int 0x80
  cmp eax, edx
  jne .Lfail_output
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_socket:             mov ebx, 21; jmp .Lfail
.Lfail_mtu:                mov ebx, 22; jmp .Lfail
.Lfail_mtu_value:          mov ebx, 23; jmp .Lfail
.Lfail_mtu_padding:        mov ebx, 24; jmp .Lfail
.Lfail_flags:              mov ebx, 25; jmp .Lfail
.Lfail_flags_value:        mov ebx, 26; jmp .Lfail
.Lfail_flags_padding:      mov ebx, 27; jmp .Lfail
.Lfail_addr:               mov ebx, 28; jmp .Lfail
.Lfail_addr_value:         mov ebx, 29; jmp .Lfail
.Lfail_setter:             mov ebx, 30; jmp .Lfail
.Lfail_setter_copyback:    mov ebx, 31; jmp .Lfail
.Lfail_close:              mov ebx, 32; jmp .Lfail
.Lfail_output:             mov ebx, 33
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
success_setter: .ascii "I386_IFREQ_FIXED_SET_OK\n"
success_unprivileged: .ascii "I386_IFREQ_FIXED_GET_OK_SET_EPERM\n"

.section .data
.balign 4
socket_args: .long AF_INET, SOCK_DGRAM, 0
socket_fd: .long -1
saved_mtu: .long 0
ifreq:
  .ascii "lo"
  .zero 14
  .long 0
  .long 0x10203040
  .long 0x50607080
  .long 0x90a0b0c0
