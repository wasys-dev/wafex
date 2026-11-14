// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-network-interface.S \
//     -o /tmp/elf-i386-network-interface
// Exercise the i386 SIOCGIFINDEX/SIOCGIFNAME 32-byte ifreq wire format using
// only the existing loopback interface; no network state is changed.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_ioctl, 54
.equ SYS_socketcall, 102

.equ OP_SOCKET, 1
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SIOCGIFNAME, 0x8910
.equ SIOCGIFINDEX, 0x8933
.equ SUCCESS_LEN, 20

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

  // if_nametoindex("lo"): the complete 32-byte ifreq must round trip, with
  // the signed 32-bit index in the first union word.
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCGIFINDEX
  mov edx, OFFSET ifreq
  int 0x80
  test eax, eax
  js .Lfail_index
  cmp DWORD PTR [ifreq + 16], 0
  jle .Lfail_index_value
  cmp BYTE PTR [ifreq], 'l'
  jne .Lfail_index_value
  cmp BYTE PTR [ifreq + 1], 'o'
  jne .Lfail_index_value
  cmp BYTE PTR [ifreq + 2], 0
  jne .Lfail_index_value
  cmp DWORD PTR [ifreq + 20], 0x10203040
  jne .Lfail_index_padding
  cmp DWORD PTR [ifreq + 24], 0x50607080
  jne .Lfail_index_padding
  cmp DWORD PTR [ifreq + 28], 0x90a0b0c0
  jne .Lfail_index_padding
  mov eax, DWORD PTR [ifreq + 16]
  mov DWORD PTR [saved_index], eax

  // if_indextoname(index): clobber the name input and ensure the kernel writes
  // it back while leaving the index and remaining 12 union bytes intact.
  mov DWORD PTR [ifreq], 0x78787878
  mov DWORD PTR [ifreq + 4], 0x78787878
  mov DWORD PTR [ifreq + 8], 0x78787878
  mov DWORD PTR [ifreq + 12], 0x78787878
  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCGIFNAME
  mov edx, OFFSET ifreq
  int 0x80
  test eax, eax
  js .Lfail_name
  cmp BYTE PTR [ifreq], 'l'
  jne .Lfail_name_value
  cmp BYTE PTR [ifreq + 1], 'o'
  jne .Lfail_name_value
  cmp BYTE PTR [ifreq + 2], 0
  jne .Lfail_name_value
  mov eax, DWORD PTR [saved_index]
  cmp DWORD PTR [ifreq + 16], eax
  jne .Lfail_name_value
  cmp DWORD PTR [ifreq + 20], 0x10203040
  jne .Lfail_name_padding
  cmp DWORD PTR [ifreq + 24], 0x50607080
  jne .Lfail_name_padding
  cmp DWORD PTR [ifreq + 28], 0x90a0b0c0
  jne .Lfail_name_padding

  // Invalid fd wins over an invalid pointer; a valid fd reaches the expected
  // guest copy fault for the same address.
  mov eax, SYS_ioctl
  mov ebx, -1
  mov ecx, SIOCGIFINDEX
  mov edx, 0xffffffff
  int 0x80
  cmp eax, -9
  jne .Lfail_bad_fd

  mov eax, SYS_ioctl
  mov ebx, DWORD PTR [socket_fd]
  mov ecx, SIOCGIFNAME
  mov edx, 0xffffffff
  int 0x80
  cmp eax, -14
  jne .Lfail_bad_pointer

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

.Lfail_socket:         mov ebx, 21; jmp .Lfail
.Lfail_index:          mov ebx, 22; jmp .Lfail
.Lfail_index_value:    mov ebx, 23; jmp .Lfail
.Lfail_index_padding:  mov ebx, 24; jmp .Lfail
.Lfail_name:           mov ebx, 25; jmp .Lfail
.Lfail_name_value:     mov ebx, 26; jmp .Lfail
.Lfail_name_padding:   mov ebx, 27; jmp .Lfail
.Lfail_bad_fd:         mov ebx, 28; jmp .Lfail
.Lfail_bad_pointer:    mov ebx, 29; jmp .Lfail
.Lfail_output:         mov ebx, 30
.Lfail:
  mov eax, SYS_exit
  int 0x80
  ud2
.size _start, .-_start

.section .rodata
.balign 4
success: .ascii "I386_IFREQ_QUERY_OK\n"

.section .data
.balign 4
socket_args: .long AF_INET, SOCK_DGRAM, 0
socket_fd: .long -1
saved_index: .long 0
ifreq:
  .ascii "lo"
  .zero 14
  .long -1
  .long 0x10203040
  .long 0x50607080
  .long 0x90a0b0c0
