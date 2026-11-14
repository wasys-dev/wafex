// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-vmsplice.S \
//     -o /tmp/elf-i386-vmsplice
// Exercise the i386 8-byte iovec vmsplice ABI with a private pipe.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_munmap, 91
.equ SYS_mmap2, 192
.equ SYS_vmsplice, 316
.equ SYS_pipe2, 331

.equ O_CLOEXEC, 0x80000
.equ PROT_NONE, 0
.equ MAP_PRIVATE_ANONYMOUS, 0x22
.equ EINVAL, 22
.equ EBADF, 9
.equ EFAULT, 14
.equ PAYLOAD_LEN, 8
.equ SUCCESS_LEN, 17

.section .text
.global _start
.type _start,@function
_start:
  mov eax, SYS_pipe2
  mov ebx, OFFSET pipe_fds
  mov ecx, O_CLOEXEC
  int 0x80
  test eax, eax
  js .Lfail_pipe

  // One valid iovec is sent through the real vmsplice syscall, then read back
  // and checked byte-for-byte.
  mov eax, SYS_vmsplice
  mov ebx, DWORD PTR [pipe_fds + 4]
  mov ecx, OFFSET good_iovec
  mov edx, 1
  xor esi, esi
  int 0x80
  cmp eax, PAYLOAD_LEN
  jne .Lfail_vmsplice

  mov eax, SYS_read
  mov ebx, DWORD PTR [pipe_fds]
  mov ecx, OFFSET readback
  mov edx, PAYLOAD_LEN
  int 0x80
  cmp eax, PAYLOAD_LEN
  jne .Lfail_read
  mov eax, DWORD PTR [readback]
  cmp eax, DWORD PTR [payload]
  jne .Lfail_read
  mov eax, DWORD PTR [readback + 4]
  cmp eax, DWORD PTR [payload + 4]
  jne .Lfail_read

  // A zero-vector call does not inspect its iovec pointer.
  mov eax, SYS_vmsplice
  mov ebx, DWORD PTR [pipe_fds + 4]
  mov ecx, 0xffffffff
  xor edx, edx
  xor esi, esi
  int 0x80
  test eax, eax
  jne .Lfail_zero_count

  // Flags are checked before fd and iovec import; fd/access mode precedes
  // count/iovec import; a valid fd then reaches count and descriptor errors.
  mov eax, SYS_vmsplice
  mov ebx, -1
  mov ecx, 0xffffffff
  mov edx, 1
  mov esi, 0x80000000
  int 0x80
  cmp eax, -EINVAL
  jne .Lfail_flag_order

  mov eax, SYS_vmsplice
  mov ebx, -1
  mov ecx, 0xffffffff
  mov edx, 1
  xor esi, esi
  int 0x80
  cmp eax, -EBADF
  jne .Lfail_fd_order

  mov eax, SYS_vmsplice
  mov ebx, DWORD PTR [pipe_fds + 4]
  mov ecx, 0xffffffff
  mov edx, 1025
  xor esi, esi
  int 0x80
  cmp eax, -EINVAL
  jne .Lfail_count

  mov eax, SYS_vmsplice
  mov ebx, DWORD PTR [pipe_fds + 4]
  mov ecx, 0xffffffff
  mov edx, 1
  xor esi, esi
  int 0x80
  cmp eax, -EFAULT
  jne .Lfail_iovec_fault

  mov eax, SYS_vmsplice
  mov ebx, DWORD PTR [pipe_fds + 4]
  mov ecx, OFFSET negative_iovec
  mov edx, 1
  xor esi, esi
  int 0x80
  cmp eax, -EINVAL
  jne .Lfail_negative_length

  // Use a valid guest mapping with no read permission as the bad payload.
  // A fixed high address can be a real stack or VDSO/syscall mapping.
  mov eax, SYS_mmap2
  xor ebx, ebx
  mov ecx, 4096
  mov edx, PROT_NONE
  mov esi, MAP_PRIVATE_ANONYMOUS
  mov edi, -1
  xor ebp, ebp
  int 0x80
  cmp eax, -4095
  jae .Lfail_payload_map
  mov DWORD PTR [bad_payload_iovec], eax

  mov eax, SYS_vmsplice
  mov ebx, DWORD PTR [pipe_fds + 4]
  mov ecx, OFFSET bad_payload_iovec
  mov edx, 1
  xor esi, esi
  int 0x80
  cmp eax, -EFAULT
  jne .Lfail_payload_fault

  mov eax, SYS_munmap
  mov ebx, DWORD PTR [bad_payload_iovec]
  mov ecx, 4096
  int 0x80
  test eax, eax
  jne .Lfail_payload_unmap

  mov eax, SYS_close
  mov ebx, DWORD PTR [pipe_fds]
  int 0x80
  test eax, eax
  jne .Lfail_close
  mov eax, SYS_close
  mov ebx, DWORD PTR [pipe_fds + 4]
  int 0x80
  test eax, eax
  jne .Lfail_close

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

.Lfail_pipe:             mov ebx, 21; jmp .Lfail
.Lfail_vmsplice:         mov ebx, 22; jmp .Lfail
.Lfail_read:             mov ebx, 23; jmp .Lfail
.Lfail_zero_count:       mov ebx, 24; jmp .Lfail
.Lfail_flag_order:       mov ebx, 25; jmp .Lfail
.Lfail_fd_order:         mov ebx, 26; jmp .Lfail
.Lfail_count:            mov ebx, 27; jmp .Lfail
.Lfail_iovec_fault:      mov ebx, 28; jmp .Lfail
.Lfail_negative_length:  mov ebx, 29; jmp .Lfail
.Lfail_payload_fault:    mov ebx, 30; jmp .Lfail
.Lfail_close:            mov ebx, 31; jmp .Lfail
.Lfail_output:           mov ebx, 32
.Lfail_payload_map:      mov ebx, 33; jmp .Lfail
.Lfail_payload_unmap:    mov ebx, 34; jmp .Lfail
.Lfail:
  mov eax, SYS_exit
  int 0x80
  ud2
.size _start, .-_start

.section .rodata
.balign 4
payload: .ascii "i386pipe"
success: .ascii "I386_VMSPLICE_OK\n"

.section .data
.balign 4
pipe_fds: .long -1, -1
good_iovec: .long payload, PAYLOAD_LEN
negative_iovec: .long payload, 0xffffffff
bad_payload_iovec: .long 0, 1
readback: .space PAYLOAD_LEN
