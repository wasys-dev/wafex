// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-file-private-mmap2.S \
//   -o /tmp/elf-i386-file-private-mmap2
// Maps a regular file with MAP_PRIVATE, changes the guest view, and verifies
// the backing file still contains its original bytes.

.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_open, 5
.equ SYS_close, 6
.equ SYS_unlink, 10
.equ SYS_lseek, 19
.equ SYS_munmap, 91
.equ SYS_mmap2, 192
.equ SYS_exit, 1
.equ PAGE_SIZE, 4096

.section .rodata
.Lpath:
  .asciz "/tmp/fex-i386-private-mmap2.bin"
.Loriginal:
  .ascii "abcdef"
.Lchanged:
  .byte 'X'
.Lsuccess:
  .ascii "I386_PRIVATE_MMAP2_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .bss
.balign 4
.Lreadback:
  .skip 6

.section .text
.globl _start
.type _start,@function
_start:
  # open(path, O_RDWR|O_CREAT|O_TRUNC, 0600)
  mov $SYS_open, %eax
  lea .Lpath, %ebx
  mov $0x242, %ecx
  mov $0600, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_open
  mov %eax, %edi

  # Seed the file with six bytes.
  mov $SYS_write, %eax
  mov %edi, %ebx
  lea .Loriginal, %ecx
  mov $6, %edx
  int $0x80
  cmp $6, %eax
  jne .Lfail_seed

  # mmap2(NULL, PAGE_SIZE, PROT_READ|PROT_WRITE, MAP_PRIVATE, fd, 0)
  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $PAGE_SIZE, %ecx
  mov $3, %edx
  mov $2, %esi
  # edi still contains the file descriptor.
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_mmap
  mov %eax, %ebp

  # Change the private mapping and verify that its view changed.
  movb $'X', 0(%ebp)
  cmpb $'X', 0(%ebp)
  jne .Lfail_private_write

  # Read the original file bytes through the same descriptor.
  mov $SYS_lseek, %eax
  mov %edi, %ebx
  xor %ecx, %ecx
  xor %edx, %edx
  int $0x80
  cmp $0, %eax
  jne .Lfail_seek

  mov $SYS_read, %eax
  mov %edi, %ebx
  lea .Lreadback, %ecx
  mov $6, %edx
  int $0x80
  cmp $6, %eax
  jne .Lfail_read
  lea .Lreadback, %esi
  lea .Loriginal, %ecx
  mov $6, %edx
.Lcompare:
  movb (%esi), %al
  cmpb (%ecx), %al
  jne .Lfail_cow
  inc %esi
  inc %ecx
  dec %edx
  jne .Lcompare

  mov $SYS_munmap, %eax
  mov %ebp, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_unmap

  mov $SYS_close, %eax
  mov %edi, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_close

  mov $SYS_unlink, %eax
  lea .Lpath, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_unlink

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

.Lfail_open:          mov $11, %ebx; jmp .Lexit
.Lfail_seed:          mov $12, %ebx; jmp .Lexit
.Lfail_mmap:          mov $13, %ebx; jmp .Lexit
.Lfail_private_write: mov $14, %ebx; jmp .Lexit
.Lfail_seek:          mov $15, %ebx; jmp .Lexit
.Lfail_read:          mov $16, %ebx; jmp .Lexit
.Lfail_cow:           mov $17, %ebx; jmp .Lexit
.Lfail_unmap:         mov $18, %ebx; jmp .Lexit
.Lfail_close:         mov $19, %ebx; jmp .Lexit
.Lfail_unlink:        mov $20, %ebx; jmp .Lexit
.Lfail_output:        mov $21, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
