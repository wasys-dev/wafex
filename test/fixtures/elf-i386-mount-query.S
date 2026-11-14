// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-mount-query.S \
//     -o /tmp/elf-i386-mount-query
// Exercise the i386 pointer and size ABI for listmount/statmount.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_statmount, 457
.equ SYS_listmount, 458
.equ LSMT_ROOT, -1
.equ STATMOUNT_FS_TYPE, 0x20
.equ STATMOUNT_MNT_POINT, 0x10
.equ MNT_ID_REQ_SIZE_VER0, 24
.equ MNT_ID_REQ_SIZE_VER1, 32
.equ STATMOUNT_MIN_SIZE, 512
.equ STATMOUNT_BUFFER_SIZE, 4096
.equ MOUNT_ID_CAPACITY, 8
.equ SUCCESS_LEN, 23

.section .text
.global _start
.type _start,@function
_start:
  // Start at the root of the mount namespace and request a bounded ID list.
  mov DWORD PTR [request], MNT_ID_REQ_SIZE_VER0
  mov DWORD PTR [request + 4], 0
  mov DWORD PTR [request + 8], 0xffffffff
  mov DWORD PTR [request + 12], 0xffffffff
  mov DWORD PTR [request + 16], 0
  mov DWORD PTR [request + 20], 0

  mov eax, SYS_listmount
  mov ebx, OFFSET request
  mov ecx, OFFSET mount_ids
  mov edx, MOUNT_ID_CAPACITY
  xor esi, esi
  int 0x80
  test eax, eax
  jle .Lfail_listmount
  cmp eax, MOUNT_ID_CAPACITY
  ja .Lfail_listmount

  // Query the first returned mount ID and verify requested variable fields.
  mov DWORD PTR [request], MNT_ID_REQ_SIZE_VER1
  mov DWORD PTR [request + 4], 0
  mov eax, DWORD PTR [mount_ids]
  mov DWORD PTR [request + 8], eax
  mov eax, DWORD PTR [mount_ids + 4]
  mov DWORD PTR [request + 12], eax
  mov DWORD PTR [request + 16], STATMOUNT_FS_TYPE | STATMOUNT_MNT_POINT
  mov DWORD PTR [request + 20], 0
  mov DWORD PTR [request + 24], 0
  mov DWORD PTR [request + 28], 0

  mov eax, SYS_statmount
  mov ebx, OFFSET request
  mov ecx, OFFSET statmount_buffer
  mov edx, STATMOUNT_BUFFER_SIZE
  xor esi, esi
  int 0x80
  test eax, eax
  js .Lfail_statmount

  mov eax, DWORD PTR [statmount_buffer]
  cmp eax, STATMOUNT_MIN_SIZE
  jbe .Lfail_size
  cmp eax, STATMOUNT_BUFFER_SIZE
  ja .Lfail_size
  mov eax, DWORD PTR [statmount_buffer + 8]
  and eax, (STATMOUNT_FS_TYPE | STATMOUNT_MNT_POINT)
  cmp eax, (STATMOUNT_FS_TYPE | STATMOUNT_MNT_POINT)
  jne .Lfail_mask

  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, SUCCESS_LEN
  int 0x80
  cmp eax, SUCCESS_LEN
  jne .Lfail_write
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_listmount:
  mov ebx, 1
  jmp .Lexit
.Lfail_statmount:
  mov ebx, 2
  jmp .Lexit
.Lfail_size:
  mov ebx, 3
  jmp .Lexit
.Lfail_mask:
  mov ebx, 4
  jmp .Lexit
.Lfail_write:
  mov ebx, 5
.Lexit:
  mov eax, SYS_exit
  int 0x80
.size _start, .-_start

.section .rodata
success:
  .ascii "i386 mount query: pass\n"
success_end:

.section .data
.balign 8
request:
  .long MNT_ID_REQ_SIZE_VER0
  .long 0
  .quad LSMT_ROOT
  .quad 0
  .long 0
  .long 0

.section .bss
.balign 8
mount_ids:
  .zero 8 * MOUNT_ID_CAPACITY
.balign 8
statmount_buffer:
  .zero STATMOUNT_BUFFER_SIZE

.section .note.GNU-stack,"",@progbits
