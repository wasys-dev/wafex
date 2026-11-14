// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-mremap-grow-move.S \
//   -o /tmp/elf-i386-mremap-grow-move
// Forces an anonymous i386 mapping to move while growing, then checks the old
// contents, zero-filled tail, write access, and cleanup.

.equ SYS_write, 4
.equ SYS_munmap, 91
.equ SYS_exit, 1
.equ SYS_mmap2, 192
.equ SYS_mremap, 163
.equ PAGE_SIZE, 4096
.equ SOURCE_ADDRESS, 0x30000000
.equ BLOCKER_ADDRESS, SOURCE_ADDRESS + PAGE_SIZE

.section .rodata
.Lsuccess:
  .ascii "I386_MREMAP_MOVE_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .text
.globl _start
.type _start,@function
_start:
  # Reserve a single fixed anonymous page at SOURCE_ADDRESS.
  mov $SYS_mmap2, %eax
  mov $SOURCE_ADDRESS, %ebx
  mov $PAGE_SIZE, %ecx
  mov $3, %edx
  mov $0x32, %esi                 # MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $SOURCE_ADDRESS, %eax
  jne .Lfail_source_map

  # Populate a recognizable value before requesting mremap.
  movl $0x12345678, SOURCE_ADDRESS

  # Occupy the next page so an in-place growth cannot succeed.
  mov $SYS_mmap2, %eax
  mov $BLOCKER_ADDRESS, %ebx
  mov $PAGE_SIZE, %ecx
  mov $3, %edx
  mov $0x32, %esi
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $BLOCKER_ADDRESS, %eax
  jne .Lfail_blocker_map

  # mremap(source, PAGE_SIZE, 2*PAGE_SIZE, MREMAP_MAYMOVE, 0)
  mov $SYS_mremap, %eax
  mov $SOURCE_ADDRESS, %ebx
  mov $PAGE_SIZE, %ecx
  mov $(PAGE_SIZE * 2), %edx
  mov $1, %esi
  xor %edi, %edi
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_mremap
  cmp $SOURCE_ADDRESS, %eax
  je .Lfail_not_moved
  mov %eax, %ebp

  # The original bytes survive the move and the grown tail starts zeroed.
  cmpl $0x12345678, 0(%ebp)
  jne .Lfail_contents
  cmpl $0, PAGE_SIZE(%ebp)
  jne .Lfail_tail
  movl $0x76543210, PAGE_SIZE(%ebp)
  cmpl $0x76543210, PAGE_SIZE(%ebp)
  jne .Lfail_tail_write

  mov $SYS_munmap, %eax
  mov %ebp, %ebx
  mov $(PAGE_SIZE * 2), %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_new_unmap

  mov $SYS_munmap, %eax
  mov $BLOCKER_ADDRESS, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_blocker_unmap

  mov $SYS_write, %eax
  mov $1, %ebx
  lea .Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail_output

  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80
  ud2

.Lfail_source_map:  mov $11, %ebx; jmp .Lexit
.Lfail_blocker_map: mov $12, %ebx; jmp .Lexit
.Lfail_mremap:      mov $13, %ebx; jmp .Lexit
.Lfail_not_moved:   mov $14, %ebx; jmp .Lexit
.Lfail_contents:    mov $15, %ebx; jmp .Lexit
.Lfail_tail:        mov $16, %ebx; jmp .Lexit
.Lfail_tail_write:  mov $17, %ebx; jmp .Lexit
.Lfail_new_unmap:   mov $18, %ebx; jmp .Lexit
.Lfail_blocker_unmap: mov $19, %ebx; jmp .Lexit
.Lfail_output:      mov $20, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
