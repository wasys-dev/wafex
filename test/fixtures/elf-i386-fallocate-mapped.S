// SPDX-License-Identifier: MIT
// Pass a new temporary file path on ext4. The file is sparse above 4 GiB.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_open, 5
.equ SYS_close, 6
.equ SYS_unlink, 10
.equ SYS_munmap, 91
.equ SYS_pread64, 180
.equ SYS_pwrite64, 181
.equ SYS_mmap2, 192
.equ SYS_ftruncate64, 194
.equ SYS_fallocate, 324
.equ PAGE_SIZE, 4096
.equ OFFSET_LOW, 3 * PAGE_SIZE
.equ OFFSET_HIGH, 1
.equ FILE_END_LOW, OFFSET_LOW + PAGE_SIZE
.equ MMAP_PAGE_OFFSET, (OFFSET_HIGH << 20) + 3
.equ PUNCH_HOLE_KEEP_SIZE, 3
.equ OPEN_FLAGS, 0x80c2  // O_LARGEFILE | O_EXCL | O_CREAT | O_RDWR
.equ INITIAL_BYTES, 0x5a114273

.section .rodata
.Linitial:
  .long INITIAL_BYTES
.Lsuccess:
  .ascii "I386_FALLOCATE_MAPPED_HIGH_OFFSET_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .bss
.balign 4
.Lpath: .skip 4
.Lfd: .skip 4
.Lshared: .skip 4
.Lclean: .skip 4
.Lreadback: .skip 4

.section .text
.globl _start
.type _start,@function
_start:
  cmpl $2, (%esp)
  jne .Lfail
  mov 8(%esp), %ebx
  mov %ebx, .Lpath
  mov $SYS_open, %eax
  mov $OPEN_FLAGS, %ecx
  mov $0600, %edx
  int $0x80
  test %eax, %eax
  js .Lfail
  mov %eax, .Lfd

  mov $SYS_ftruncate64, %eax
  mov .Lfd, %ebx
  mov $FILE_END_LOW, %ecx
  mov $OFFSET_HIGH, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail

  // Put the same bytes at both offset 0x3000 and 0x100003000.
  xor %edi, %edi
.Lseed:
  mov $SYS_pwrite64, %eax
  mov .Lfd, %ebx
  mov $.Linitial, %ecx
  mov $4, %edx
  mov $OFFSET_LOW, %esi
  int $0x80
  cmp $4, %eax
  jne .Lfail
  inc %edi
  cmp $2, %edi
  jne .Lseed

  mov $1, %esi  // MAP_SHARED
  call .Lmap_high
  mov %eax, .Lshared
  mov $2, %esi  // MAP_PRIVATE
  call .Lmap_high
  mov %eax, .Lclean

  mov .Lshared, %eax
  cmpl $INITIAL_BYTES, (%eax)
  jne .Lfail
  mov .Lclean, %eax
  cmpl $INITIAL_BYTES, (%eax)
  jne .Lfail

  // fallocate(fd, PUNCH_HOLE | KEEP_SIZE, 0x100003000, PAGE_SIZE)
  mov $SYS_fallocate, %eax
  mov .Lfd, %ebx
  mov $PUNCH_HOLE_KEEP_SIZE, %ecx
  mov $OFFSET_LOW, %edx
  mov $OFFSET_HIGH, %esi
  mov $PAGE_SIZE, %edi
  xor %ebp, %ebp
  int $0x80
  test %eax, %eax
  jne .Lfail
  mov .Lshared, %eax
  cmpl $0, (%eax)
  jne .Lfail
  mov .Lclean, %eax
  cmpl $0, (%eax)
  jne .Lfail

  // Read the file at both offsets to verify KEEP_SIZE and high-word routing.
  xor %edi, %edi
.Lverify:
  mov $SYS_pread64, %eax
  mov .Lfd, %ebx
  mov $.Lreadback, %ecx
  mov $4, %edx
  mov $OFFSET_LOW, %esi
  int $0x80
  cmp $4, %eax
  jne .Lfail
  test %edi, %edi
  jnz .Lexpect_high
  cmpl $INITIAL_BYTES, .Lreadback
  jne .Lfail
  inc %edi
  jmp .Lverify
.Lexpect_high:
  cmpl $0, .Lreadback
  jne .Lfail
  mov $SYS_pread64, %eax
  mov .Lfd, %ebx
  mov $.Lreadback, %ecx
  mov $1, %edx
  mov $(FILE_END_LOW - 1), %esi
  int $0x80
  cmp $1, %eax
  jne .Lfail
  mov $SYS_pread64, %eax
  inc %esi
  int $0x80
  test %eax, %eax
  jne .Lfail

  mov .Lshared, %ebx
  call .Lunmap
  mov .Lclean, %ebx
  call .Lunmap
  mov $SYS_close, %eax
  mov .Lfd, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail
  mov $SYS_unlink, %eax
  mov .Lpath, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail
  xor %ebx, %ebx
  jmp .Lexit
.Lfail:
  mov $1, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2

.Lmap_high:
  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $PAGE_SIZE, %ecx
  mov $1, %edx  // PROT_READ
  mov .Lfd, %edi
  mov $MMAP_PAGE_OFFSET, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail
  ret
.Lunmap:
  mov $SYS_munmap, %eax
  mov $PAGE_SIZE, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail
  ret
.size _start, .-_start
