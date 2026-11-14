// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-msync-mincore.S \
//   -o /tmp/elf-i386-msync-mincore
// Exercises the software-mapped i386 msync/mincore pointer ABI.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_open, 5
.equ SYS_close, 6
.equ SYS_unlink, 10
.equ SYS_getpid, 20
.equ SYS_munmap, 91
.equ SYS_msync, 144
.equ SYS_mmap2, 192
.equ SYS_pread64, 180
.equ SYS_mincore, 218

.equ PAGE_SIZE, 4096
.equ PROT_READ_WRITE, 3
.equ MAP_SHARED, 1
.equ MAP_PRIVATE_ANON, 0x22
.equ MS_SYNC, 4

.section .rodata
.Linitial:
  .ascii "orig"
.Lchanged:
  .ascii "sync"
.Lsuccess:
  .ascii "i386 msync/mincore: guest pointers and shared writeback pass\n"
.set SUCCESS_LENGTH, .-.Lsuccess
.Lzero_path:
  .asciz "/dev/zero"

.section .data
.balign 1
.Lpath:
  .asciz "/tmp/fex-msync-mincore-00000000.bin"
.section .bss
.balign 4
.Lanonymous_mapping:
  .skip 4
.Lfile_mapping:
  .skip 4
.Lfile_alias:
  .skip 4
.Lfile_eof_mapping:
  .skip 4
.Lzero_mapping:
  .skip 4
.Lfile_fd:
  .skip 4
.Lzero_fd:
  .skip 4
.Lfile_created:
  .skip 4
.Lexit_code:
  .skip 4
.Lstatus_vector:
  .skip 3
.Lreadback:
  .skip 4

.section .text
.globl _start
.type _start,@function
_start:
  movl $-1, .Lfile_fd
  movl $-1, .Lzero_fd

  # Reserve two anonymous pages, touch each, and query their status bytes.
  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $(2*PAGE_SIZE), %ecx
  mov $PROT_READ_WRITE, %edx
  mov $MAP_PRIVATE_ANON, %esi
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_anon_mmap
  mov %eax, .Lanonymous_mapping
  movb $0x31, (%eax)
  movb $0x32, PAGE_SIZE(%eax)

  movb $0xA5, .Lstatus_vector+2
  mov $SYS_mincore, %eax
  mov .Lanonymous_mapping, %ebx
  mov $(2*PAGE_SIZE), %ecx
  lea .Lstatus_vector, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_mincore
  cmpb $1, .Lstatus_vector
  jne .Lfail_mincore_status
  cmpb $1, .Lstatus_vector+1
  jne .Lfail_mincore_status
  cmpb $0xA5, .Lstatus_vector+2
  jne .Lfail_mincore_guard

  # A valid msync on the same two-page guest range must succeed.
  mov $SYS_msync, %eax
  mov .Lanonymous_mapping, %ebx
  mov $(2*PAGE_SIZE), %ecx
  mov $MS_SYNC, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_anon_msync

  mov $SYS_munmap, %eax
  mov .Lanonymous_mapping, %ebx
  mov $(2*PAGE_SIZE), %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_anon_unmap
  movl $0, .Lanonymous_mapping

  # Use a PID-specific pathname so this fixture only removes its own file.
  mov $SYS_getpid, %eax
  int $0x80
  mov %eax, %ebp
  lea .Lpath+23, %esi
  mov $7, %ecx
.Lpid_hex:
  mov %ebp, %eax
  and $15, %eax
  cmp $10, %eax
  jb .Lpid_digit
  add $('a'-10), %eax
  jmp .Lpid_store
.Lpid_digit:
  add $('0'), %eax
.Lpid_store:
  mov %al, (%esi,%ecx)
  shr $4, %ebp
  dec %ecx
  jns .Lpid_hex

  # Create and seed a regular file, then map it shared.
  mov $SYS_open, %eax
  lea .Lpath, %ebx
  mov $0x242, %ecx                 # O_RDWR|O_CREAT|O_TRUNC
  mov $0600, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_open
  mov %eax, .Lfile_fd
  movl $1, .Lfile_created

  mov $SYS_write, %eax
  mov .Lfile_fd, %ebx
  lea .Linitial, %ecx
  mov $4, %edx
  int $0x80
  cmp $4, %eax
  jne .Lfail_seed

  # A complete page beyond EOF is still a valid mapping; accesses to it are
  # represented as a guest bus error by the software address space.
  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $PAGE_SIZE, %ecx
  mov $1, %edx
  mov $MAP_SHARED, %esi
  mov .Lfile_fd, %edi
  mov $1, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_file_eof_mmap
  mov %eax, .Lfile_eof_mapping
  mov $SYS_msync, %eax
  mov .Lfile_eof_mapping, %ebx
  mov $PAGE_SIZE, %ecx
  mov $1, %edx                      # MS_ASYNC validates the published VMA without touching EOF bytes
  int $0x80
  test %eax, %eax
  jne .Lfail_file_eof_msync
  mov $SYS_munmap, %eax
  mov .Lfile_eof_mapping, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_file_eof_unmap
  movl $0, .Lfile_eof_mapping

  # Preserve the host-backed shared mapping path for nonregular files.
  mov $SYS_open, %eax
  lea .Lzero_path, %ebx
  mov $2, %ecx                      # O_RDWR
  xor %edx, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_zero_open
  mov %eax, .Lzero_fd
  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $PAGE_SIZE, %ecx
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED, %esi
  mov .Lzero_fd, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_zero_mmap
  mov %eax, .Lzero_mapping
  movl $0x5a, (%eax)
  cmpl $0x5a, (%eax)
  jne .Lfail_zero_contents
  mov $SYS_munmap, %eax
  mov .Lzero_mapping, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_zero_unmap
  movl $0, .Lzero_mapping
  mov $SYS_close, %eax
  mov .Lzero_fd, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_zero_close
  movl $-1, .Lzero_fd

  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $PAGE_SIZE, %ecx
  mov $1, %edx                      # PROT_READ alias must still observe shared writes
  mov $MAP_SHARED, %esi
  mov .Lfile_fd, %edi
  xor %ebp, %ebp                   # offset in pages
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_file_alias_mmap
  mov %eax, .Lfile_alias

  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $PAGE_SIZE, %ecx
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED, %esi
  mov .Lfile_fd, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_file_mmap
  mov %eax, .Lfile_mapping
  movl $0x636e7973, (%eax)         # little-endian "sync"

  # Both guest virtual mappings must resolve to the same shared backing page.
  mov .Lfile_alias, %eax
  cmpl $0x636e7973, (%eax)
  jne .Lfail_file_alias_contents

  mov $SYS_msync, %eax
  mov .Lfile_alias, %ebx
  mov $PAGE_SIZE, %ecx
  mov $MS_SYNC, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_file_msync

  # pread the backing file through the same FD and compare exact bytes.
  mov $SYS_pread64, %eax
  mov .Lfile_fd, %ebx
  lea .Lreadback, %ecx
  mov $4, %edx
  xor %esi, %esi
  xor %edi, %edi
  int $0x80
  cmp $4, %eax
  jne .Lfail_readback
  cmpl $0x636e7973, .Lreadback
  jne .Lfail_file_contents

  movl $0, .Lexit_code
  jmp .Lcleanup

.Lfail_anon_mmap:       movl $1, .Lexit_code; jmp .Lcleanup
.Lfail_mincore:         movl $2, .Lexit_code; jmp .Lcleanup
.Lfail_mincore_status:  movl $3, .Lexit_code; jmp .Lcleanup
.Lfail_mincore_guard:   movl $4, .Lexit_code; jmp .Lcleanup
.Lfail_anon_msync:      movl $5, .Lexit_code; jmp .Lcleanup
.Lfail_anon_unmap:      movl $6, .Lexit_code; jmp .Lcleanup
.Lfail_open:            movl $7, .Lexit_code; jmp .Lcleanup
.Lfail_seed:            movl $8, .Lexit_code; jmp .Lcleanup
.Lfail_file_mmap:       movl $9, .Lexit_code; jmp .Lcleanup
.Lfail_file_msync:      movl $10, .Lexit_code; jmp .Lcleanup
.Lfail_readback:        movl $11, .Lexit_code; jmp .Lcleanup
.Lfail_file_contents:   movl $12, .Lexit_code; jmp .Lcleanup
.Lfail_file_alias_mmap: movl $13, .Lexit_code; jmp .Lcleanup
.Lfail_file_alias_contents: movl $14, .Lexit_code
.Lfail_file_eof_mmap:   movl $15, .Lexit_code; jmp .Lcleanup
.Lfail_file_eof_msync:  movl $16, .Lexit_code; jmp .Lcleanup
.Lfail_file_eof_unmap:  movl $17, .Lexit_code; jmp .Lcleanup
.Lfail_zero_open:       movl $18, .Lexit_code; jmp .Lcleanup
.Lfail_zero_mmap:       movl $19, .Lexit_code; jmp .Lcleanup
.Lfail_zero_contents:   movl $20, .Lexit_code; jmp .Lcleanup
.Lfail_zero_unmap:      movl $21, .Lexit_code; jmp .Lcleanup
.Lfail_zero_close:      movl $22, .Lexit_code

.Lcleanup:
  cmpl $0, .Lanonymous_mapping
  je .Lcleanup_file_map
  mov $SYS_munmap, %eax
  mov .Lanonymous_mapping, %ebx
  mov $(2*PAGE_SIZE), %ecx
  int $0x80
.Lcleanup_file_map:
  cmpl $0, .Lfile_eof_mapping
  je .Lcleanup_eof_mapping
  mov $SYS_munmap, %eax
  mov .Lfile_eof_mapping, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
.Lcleanup_eof_mapping:
  cmpl $0, .Lzero_mapping
  je .Lcleanup_zero_mapping
  mov $SYS_munmap, %eax
  mov .Lzero_mapping, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
.Lcleanup_zero_mapping:
  cmpl $0, .Lfile_alias
  je .Lcleanup_file_alias
  mov $SYS_munmap, %eax
  mov .Lfile_alias, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
.Lcleanup_file_alias:
  cmpl $0, .Lfile_mapping
  je .Lcleanup_close
  mov $SYS_munmap, %eax
  mov .Lfile_mapping, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
.Lcleanup_close:
  cmpl $0, .Lzero_fd
  jl .Lcleanup_file_fd
  mov $SYS_close, %eax
  mov .Lzero_fd, %ebx
  int $0x80
.Lcleanup_file_fd:
  cmpl $0, .Lfile_fd
  jl .Lcleanup_unlink
  mov $SYS_close, %eax
  mov .Lfile_fd, %ebx
  int $0x80
.Lcleanup_unlink:
  cmpl $0, .Lfile_created
  je .Lexit
  mov $SYS_unlink, %eax
  lea .Lpath, %ebx
  int $0x80
.Lexit:
  mov .Lexit_code, %ebx
  test %ebx, %ebx
  jne .Ldo_exit
  mov $SYS_write, %eax
  mov $1, %ebx
  lea .Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  mov $7, %ebx
.Ldo_exit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
