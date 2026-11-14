// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-lsm-list-modules.S \
//   -o /tmp/elf-i386-lsm-list-modules
// Exercises the i386 pointer ABI for lsm_list_modules and its u64 ID array.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_lsm_list_modules, 461

.section .rodata
.Lsuccess:
  .ascii "i386 lsm_list_modules: size, IDs and guards pass\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .data
.balign 8
.Lsize:
  .long 0
.Lsize_guard:
  .long 0x5A5A5A5A
.Lids:
  .rept 33
  .quad 0xA5A5A5A5A5A5A5A5
  .endr

.section .text
.globl _start
.type _start,@function
_start:
  # A zero-capacity query must report E2BIG and the byte count, without
  # touching the ID buffer or the adjacent size guard.
  mov $SYS_lsm_list_modules, %eax
  lea .Lids, %ebx
  lea .Lsize, %ecx
  xor %edx, %edx
  int $0x80
  cmp $-7, %eax                    # E2BIG
  jne .Lfail_query
  cmpl $0x5A5A5A5A, .Lsize_guard
  jne .Lfail_size_guard
  cmpl $0xA5A5A5A5, .Lsize
  je .Lfail_size
  cmpl $0xA5A5A5A5, .Lids
  jne .Lfail_query_ids
  cmpl $0xA5A5A5A5, .Lids+4
  jne .Lfail_query_ids
  mov .Lsize, %eax
  test %eax, %eax
  jz .Lfail_size
  cmp $256, %eax
  ja .Lfail_size
  test $7, %eax
  jne .Lfail_size

  # Retry with capacity for 32 u64 IDs. The syscall returns the module count,
  # while the u32 size word returns the number of bytes actually written.
  movl $256, .Lsize
  mov $SYS_lsm_list_modules, %eax
  lea .Lids, %ebx
  lea .Lsize, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax
  js .Lfail_list
  test %eax, %eax
  jz .Lfail_count
  cmp $32, %eax
  ja .Lfail_count
  mov %eax, %ebp
  shl $3, %eax
  cmp .Lsize, %eax
  jne .Lfail_size_count
  cmpl $0x5A5A5A5A, .Lsize_guard
  jne .Lfail_size_guard

  # Every active module ID is nonzero. The first qword after the reported
  # output and the outer guard must retain their sentinels.
  lea .Lids, %esi
.Lcheck_ids:
  mov (%esi), %eax
  or 4(%esi), %eax
  jz .Lfail_id
  add $8, %esi
  dec %ebp
  jne .Lcheck_ids
  mov .Lsize, %ecx
  lea .Lids(%ecx), %esi
  cmpl $0xA5A5A5A5, (%esi)
  jne .Lfail_id_guard
  cmpl $0xA5A5A5A5, 4(%esi)
  jne .Lfail_id_guard
  cmpl $0xA5A5A5A5, .Lids+256
  jne .Lfail_id_guard
  cmpl $0xA5A5A5A5, .Lids+260
  jne .Lfail_id_guard

  mov $SYS_write, %eax
  mov $1, %ebx
  lea .Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail_write
  mov $7, %ebx
  jmp .Lexit

.Lfail_query:       mov $1, %ebx; jmp .Lexit
.Lfail_size_guard:  mov $2, %ebx; jmp .Lexit
.Lfail_size:        mov $3, %ebx; jmp .Lexit
.Lfail_query_ids:   mov $4, %ebx; jmp .Lexit
.Lfail_list:        mov $5, %ebx; jmp .Lexit
.Lfail_count:       mov $6, %ebx; jmp .Lexit
.Lfail_size_count:  mov $7, %ebx; jmp .Lexit
.Lfail_id:          mov $8, %ebx; jmp .Lexit
.Lfail_id_guard:    mov $9, %ebx; jmp .Lexit
.Lfail_write:       mov $10, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
