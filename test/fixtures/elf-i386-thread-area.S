// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-thread-area.S \
//   -o /tmp/elf-i386-thread-area
// Verifies x86 set_thread_area/get_thread_area and a real %gs data access.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_set_thread_area, 243
.equ SYS_get_thread_area, 244
.equ EINVAL, 22
.equ TLS_ENTRY, 12
.equ TLS_SELECTOR, ((TLS_ENTRY << 3) | 3)
.equ TLS_FLAGS, 0x51 // 32-bit, writable data, page limit, present, usable
.equ TLS_VALUE, 0x76543210

.section .rodata
.Lsuccess:
  .ascii "I386_THREAD_AREA_OK\n"
.set SUCCESS_SIZE, .-.Lsuccess

.section .data
.balign 4
.Luser_desc:
  .long -1
  .long .Ltls_data
  .long 0xfffff
  .long TLS_FLAGS
.Ltls_data:
  .long TLS_VALUE

.section .text
.global _start
.type _start,@function
_start:
  // Automatic allocation must select the first empty TLS descriptor and
  // return the chosen index in the caller's user_desc.
  mov $.Luser_desc, %ebx
  mov $SYS_set_thread_area, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_set
  cmpl $TLS_ENTRY, .Luser_desc
  jne .Lbad_entry

  // get_thread_area must report the actual descriptor fields.
  mov $.Luser_desc, %ebx
  mov $SYS_get_thread_area, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_get
  cmpl $TLS_ENTRY, .Luser_desc
  jne .Lbad_get_entry
  cmpl $.Ltls_data, .Luser_desc+4
  jne .Lbad_get_base
  cmpl $0xfffff, .Luser_desc+8
  jne .Lbad_get_limit
  cmpl $TLS_FLAGS, .Luser_desc+12
  jne .Lbad_get_flags

  // Load the TLS selector and prove that the translated segment base reaches
  // the selected guest data.
  mov $TLS_SELECTOR, %ax
  mov %ax, %gs
  mov %gs:0, %eax
  cmpl $TLS_VALUE, %eax
  jne .Lbad_gs

  // Linux accepts an all-zero descriptor as an empty-slot request. Clearing
  // the selected entry must make that same slot available to auto allocation.
  movl $TLS_ENTRY, .Luser_desc
  movl $0, .Luser_desc+4
  movl $0, .Luser_desc+8
  movl $0, .Luser_desc+12
  mov $.Luser_desc, %ebx
  mov $SYS_set_thread_area, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_clear

  mov $.Luser_desc, %ebx
  mov $SYS_get_thread_area, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_empty_get
  cmpl $TLS_ENTRY, .Luser_desc
  jne .Lbad_empty_entry
  cmpl $0, .Luser_desc+4
  jne .Lbad_empty_base
  cmpl $0, .Luser_desc+8
  jne .Lbad_empty_limit
  cmpl $0x28, .Luser_desc+12
  jne .Lbad_empty_flags

  // Reuse the cleared slot through automatic allocation.
  movl $-1, .Luser_desc
  movl $.Ltls_data, .Luser_desc+4
  movl $0xfffff, .Luser_desc+8
  movl $TLS_FLAGS, .Luser_desc+12
  mov $.Luser_desc, %ebx
  mov $SYS_set_thread_area, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_reallocate
  cmpl $TLS_ENTRY, .Luser_desc
  jne .Lbad_reallocate_entry

  // An explicit out-of-range entry is rejected without indexing past the GDT.
  movl $15, .Luser_desc
  movl $.Ltls_data, .Luser_desc+4
  movl $0xfffff, .Luser_desc+8
  movl $TLS_FLAGS, .Luser_desc+12
  mov $.Luser_desc, %ebx
  mov $SYS_set_thread_area, %eax
  int $0x80
  cmpl $-EINVAL, %eax
  jne .Lbad_index

  mov $.Luser_desc, %ebx
  mov $SYS_get_thread_area, %eax
  int $0x80
  cmpl $-EINVAL, %eax
  jne .Lbad_get_index

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $SUCCESS_SIZE, %edx
  int $0x80
  cmpl $SUCCESS_SIZE, %eax
  jne .Lbad_write
  mov $7, %ebx
  jmp .Lexit

.Lbad_set:
  mov $31, %ebx
  jmp .Lexit
.Lbad_entry:
  mov $32, %ebx
  jmp .Lexit
.Lbad_get:
  mov $33, %ebx
  jmp .Lexit
.Lbad_get_entry:
  mov $34, %ebx
  jmp .Lexit
.Lbad_get_base:
  mov $35, %ebx
  jmp .Lexit
.Lbad_get_limit:
  mov $36, %ebx
  jmp .Lexit
.Lbad_get_flags:
  mov $37, %ebx
  jmp .Lexit
.Lbad_gs:
  mov $38, %ebx
  jmp .Lexit
.Lbad_clear:
  mov $39, %ebx
  jmp .Lexit
.Lbad_empty_get:
  mov $40, %ebx
  jmp .Lexit
.Lbad_empty_entry:
  mov $41, %ebx
  jmp .Lexit
.Lbad_empty_base:
  mov $42, %ebx
  jmp .Lexit
.Lbad_empty_limit:
  mov $43, %ebx
  jmp .Lexit
.Lbad_empty_flags:
  mov $44, %ebx
  jmp .Lexit
.Lbad_reallocate:
  mov $47, %ebx
  jmp .Lexit
.Lbad_reallocate_entry:
  mov $48, %ebx
  jmp .Lexit
.Lbad_index:
  mov $45, %ebx
  jmp .Lexit
.Lbad_get_index:
  mov $49, %ebx
  jmp .Lexit
.Lbad_write:
  mov $46, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
