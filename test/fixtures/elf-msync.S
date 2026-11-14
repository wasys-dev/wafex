// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-msync.S -o /tmp/elf-msync
.global _start
.type _start,@function

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_mmap, 9
.equ SYS_munmap, 11
.equ SYS_msync, 26
.equ SYS_ftruncate, 77
.equ SYS_getpid, 39
.equ SYS_openat, 257
.equ SYS_unlinkat, 263
.equ SYS_exit, 60
.equ AT_FDCWD, -100
.equ PROT_READ_WRITE, 3
.equ MAP_SHARED, 1
.equ MAP_PRIVATE_ANON, 0x22
.equ MS_ASYNC, 1
.equ MS_INVALIDATE, 2
.equ MS_SYNC, 4

.section .text
_start:
  # Ordinary anonymous mappings require no host pointer conversion for msync.
  xor %edi, %edi
  mov $8192, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_PRIVATE_ANON, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  mov $SYS_mmap, %eax
  syscall
  test %rax, %rax
  js .Lfail_anon_mmap
  mov %rax, %r12

  mov %r12, %rdi
  mov $8192, %esi
  mov $MS_SYNC, %edx
  mov $SYS_msync, %eax
  syscall
  test %rax, %rax
  jne .Lfail_anon_sync

  mov %r12, %rdi
  mov $0, %esi
  mov $0, %edx
  mov $SYS_msync, %eax
  syscall
  test %rax, %rax
  jne .Lfail_zero_length

  # MS_ASYNC is a valid no-op on the current Linux implementation.
  mov %r12, %rdi
  mov $8192, %esi
  mov $MS_ASYNC, %edx
  mov $SYS_msync, %eax
  syscall
  test %rax, %rax
  jne .Lfail_async

  # MS_INVALIDATE is valid for this unlocked anonymous mapping.
  mov %r12, %rdi
  mov $8192, %esi
  mov $MS_INVALIDATE, %edx
  mov $SYS_msync, %eax
  syscall
  test %rax, %rax
  jne .Lfail_invalidate

  mov %r12, %rdi
  add $1, %rdi
  mov $4096, %esi
  mov $MS_SYNC, %edx
  mov $SYS_msync, %eax
  syscall
  cmp $-22, %rax
  jne .Lfail_alignment

  mov %r12, %rdi
  mov $4096, %esi
  mov $8, %edx
  mov $SYS_msync, %eax
  syscall
  cmp $-22, %rax
  jne .Lfail_flags

  mov %r12, %rdi
  mov $8192, %esi
  mov $(MS_SYNC|MS_ASYNC), %edx
  mov $SYS_msync, %eax
  syscall
  cmp $-22, %rax
  jne .Lfail_sync_async

  # Removing the second guest page leaves a hole. msync must report it.
  lea 4096(%r12), %rdi
  mov $4096, %esi
  mov $SYS_munmap, %eax
  syscall
  test %rax, %rax
  jne .Lfail_anon_unmap

  mov %r12, %rdi
  mov $8192, %esi
  mov $MS_SYNC, %edx
  mov $SYS_msync, %eax
  syscall
  cmp $-12, %rax
  jne .Lfail_hole

  mov %r12, %rdi
  mov $4096, %esi
  mov $SYS_munmap, %eax
  syscall
  test %rax, %rax
  jne .Lfail_anon_unmap

  # Create a unique shared file mapping and require a real MS_SYNC flush.
  mov $SYS_getpid, %eax
  syscall
  mov %eax, %r13d
  lea file_path+15(%rip), %rsi
  mov $7, %ecx
.Lpid_hex:
  mov %r13d, %eax
  and $15, %eax
  cmp $10, %eax
  jb .Lpid_digit
  add $('a'-10), %eax
  jmp .Lpid_store
.Lpid_digit:
  add $'0', %eax
.Lpid_store:
  mov %al, (%rsi,%rcx)
  shr $4, %r13d
  dec %ecx
  jns .Lpid_hex

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea file_path(%rip), %rsi
  mov $0x242, %edx                # O_RDWR|O_CREAT|O_TRUNC
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %r14d

  mov $SYS_ftruncate, %eax
  mov %r14d, %edi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail_truncate

  xor %edi, %edi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED, %r10d
  mov %r14d, %r8d
  xor %r9d, %r9d
  mov $SYS_mmap, %eax
  syscall
  test %rax, %rax
  js .Lfail_file_mmap
  mov %rax, %r12
  movb $0x5a, (%r12)

  mov %r12, %rdi
  mov $4096, %esi
  mov $MS_SYNC, %edx
  mov $SYS_msync, %eax
  syscall
  test %rax, %rax
  jne .Lfail_file_sync
  cmpb $0x5a, (%r12)
  jne .Lfail_file_data

  mov %r12, %rdi
  mov $4096, %esi
  mov $SYS_munmap, %eax
  syscall
  test %rax, %rax
  jne .Lfail_file_unmap

  mov $SYS_close, %eax
  mov %r14d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea file_path(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_unlink

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lfail_anon_mmap:    mov $1, %edi; jmp .Lexit
.Lfail_anon_sync:    mov $2, %edi; jmp .Lexit
.Lfail_zero_length:  mov $3, %edi; jmp .Lexit
.Lfail_async:        mov $4, %edi; jmp .Lexit
.Lfail_invalidate:   mov $5, %edi; jmp .Lexit
.Lfail_alignment:    mov $6, %edi; jmp .Lexit
.Lfail_flags:        mov $7, %edi; jmp .Lexit
.Lfail_sync_async:   mov $8, %edi; jmp .Lexit
.Lfail_anon_unmap:   mov $9, %edi; jmp .Lexit
.Lfail_hole:         mov $10, %edi; jmp .Lexit
.Lfail_open:         mov $11, %edi; jmp .Lexit
.Lfail_truncate:     mov $12, %edi; jmp .Lexit
.Lfail_file_mmap:    mov $13, %edi; jmp .Lexit
.Lfail_file_sync:    mov $14, %edi; jmp .Lexit
.Lfail_file_data:    mov $15, %edi; jmp .Lexit
.Lfail_file_unmap:   mov $16, %edi; jmp .Lexit
.Lfail_close:        mov $17, %edi; jmp .Lexit
.Lfail_unlink:       mov $18, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
success:
  .ascii "msync: flags, range, holes and shared file sync pass\n"
success_end:

.section .data
.balign 1
file_path:
  .ascii "/tmp/fex-msync-00000000\0"

.section .note.GNU-stack,"",@progbits
