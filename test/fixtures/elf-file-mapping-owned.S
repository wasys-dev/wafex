# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-file-mapping-owned.S -o /tmp/elf-file-mapping-owned && /tmp/elf-file-mapping-owned

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_openat, 257
.equ SYS_close, 3
.equ SYS_lseek, 8
.equ SYS_mmap, 9
.equ SYS_munmap, 11
.equ SYS_ftruncate, 77
.equ SYS_unlink, 87
.equ AT_FDCWD, -100
.equ O_RDWR_CREAT_EXCL_CLOEXEC, 0x800c2
.equ MAP_PRIVATE_FIXED_NOREPLACE, 0x100002
.equ MAP_PRIVATE_FIXED, 0x12
.equ PROT_READ_WRITE, 3
.equ SEEK_SET, 0

.section .rodata
.balign 8
.Linitial_marker:
  .quad 0x8877665544332211
.Lreplacement_marker:
  .quad 0x1122334455667788
.Lsuccess:
  .ascii "FILE_PRIVATE_MAPPING_OK\n"
.Lsuccess_end:
.Lfailure:
  .ascii "FILE_PRIVATE_MAPPING_FAIL\n"
.Lfailure_end:
.Lhex:
  .ascii "0123456789abcdef"

.section .data
.Lpath:
  .ascii "/tmp/fex-file-map-owned-"
.Lpid:
  .space 9
.balign 8
.Lfd:
  .long -1
.Lcreated:
  .long 0
.Lmappings:
  .long 0
.Lreadback:
  .quad 0

.section .text
.global _start
.type _start,@function
_start:
  # Use a per-process path to keep concurrent fixture runs independent.
  mov $39, %eax
  syscall
  test %rax, %rax
  js .Lfail_getpid
  mov %eax, %r8d
  lea .Lpid(%rip), %rdi
  lea .Lhex(%rip), %r9
  mov $8, %ecx
.Lwrite_pid:
  mov %r8d, %eax
  shr $28, %eax
  and $15, %eax
  movb (%r9,%rax), %dl
  movb %dl, (%rdi)
  inc %rdi
  shl $4, %r8d
  dec %ecx
  jnz .Lwrite_pid
  movb $0, (%rdi)

  # Create a file with distinct markers at offsets 0 and 4096.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  mov $O_RDWR_CREAT_EXCL_CLOEXEC, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open_create
  mov %eax, .Lfd(%rip)
  movl $1, .Lcreated(%rip)

  mov $SYS_write, %eax
  mov .Lfd(%rip), %edi
  lea .Lreplacement_marker(%rip), %rsi
  mov $8, %edx
  syscall
  cmp $8, %rax
  jne .Lfail_write_first_marker

  mov $SYS_lseek, %eax
  mov .Lfd(%rip), %edi
  mov $4096, %esi
  mov $SEEK_SET, %edx
  syscall
  cmp $4096, %rax
  jne .Lfail_seek_marker

  mov $SYS_write, %eax
  mov .Lfd(%rip), %edi
  lea .Linitial_marker(%rip), %rsi
  mov $8, %edx
  syscall
  cmp $8, %rax
  jne .Lfail_write_second_marker

  mov $SYS_ftruncate, %eax
  mov .Lfd(%rip), %edi
  mov $12288, %esi
  syscall
  test %rax, %rax
  jne .Lfail_ftruncate

  # Map two pages from file offset 4096 at a high fixed guest address.
  mov $SYS_mmap, %eax
  movabs $0x400000000000, %rdi
  mov $8192, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_PRIVATE_FIXED_NOREPLACE, %r10d
  mov .Lfd(%rip), %r8d
  mov $4096, %r9d
  syscall
  movabs $0x400000000000, %r12
  cmp %r12, %rax
  jne .Lfail_map_file
  movl $1, .Lmappings(%rip)

  # The mapping has its own file reference after the descriptor is closed.
  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_initial
  movl $-1, .Lfd(%rip)

  movabs $0x8877665544332211, %r14
  cmp %r14, (%r12)
  jne .Lfail_initial_contents
  cmpq $0, 4096(%r12)
  jne .Lfail_zero_tail

  # Write through MAP_PRIVATE, then verify the underlying file is unchanged.
  movabs $0xaabbccddeeff0011, %rax
  mov %rax, (%r12)

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open_readback
  mov %eax, .Lfd(%rip)

  mov $SYS_lseek, %eax
  mov .Lfd(%rip), %edi
  mov $4096, %esi
  mov $SEEK_SET, %edx
  syscall
  cmp $4096, %rax
  jne .Lfail_seek_readback

  mov $SYS_read, %eax
  mov .Lfd(%rip), %edi
  lea .Lreadback(%rip), %rsi
  mov $8, %edx
  syscall
  cmp $8, %rax
  jne .Lfail_readback
  movabs $0x8877665544332211, %r14
  cmp %r14, .Lreadback(%rip)
  jne .Lfail_cow

  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_readback
  movl $-1, .Lfd(%rip)

  # Unmap only the first page; the adjacent page remains mapped and zeroed.
  mov $SYS_munmap, %eax
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail_unmap_first
  cmpq $0, 4096(%r12)
  jne .Lfail_adjacent_page

  # Replace that page with a fixed mapping of the file's first page.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open_replace
  mov %eax, .Lfd(%rip)

  mov $SYS_mmap, %eax
  mov %r12, %rdi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_PRIVATE_FIXED, %r10d
  mov .Lfd(%rip), %r8d
  xor %r9d, %r9d
  syscall
  cmp %r12, %rax
  jne .Lfail_fixed_replace

  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_replace
  movl $-1, .Lfd(%rip)

  movabs $0x1122334455667788, %r14
  cmp %r14, (%r12)
  jne .Lfail_replacement_contents
  cmpq $0, 4096(%r12)
  jne .Lfail_adjacent_after_replace

  mov $SYS_munmap, %eax
  mov %r12, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne .Lfail_final_unmap
  movl $0, .Lmappings(%rip)

  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
  test %rax, %rax
  jne .Lfail_unlink
  movl $0, .Lcreated(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_stdout
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_getpid:                  mov $1, %edi; jmp .Lfail
.Lfail_open_create:             mov $2, %edi; jmp .Lfail
.Lfail_write_first_marker:      mov $3, %edi; jmp .Lfail
.Lfail_seek_marker:             mov $4, %edi; jmp .Lfail
.Lfail_write_second_marker:     mov $5, %edi; jmp .Lfail
.Lfail_ftruncate:               mov $6, %edi; jmp .Lfail
.Lfail_map_file:                mov $7, %edi; jmp .Lfail
.Lfail_close_initial:           mov $8, %edi; jmp .Lfail
.Lfail_initial_contents:        mov $9, %edi; jmp .Lfail
.Lfail_zero_tail:               mov $10, %edi; jmp .Lfail
.Lfail_open_readback:           mov $11, %edi; jmp .Lfail
.Lfail_seek_readback:           mov $12, %edi; jmp .Lfail
.Lfail_readback:                mov $13, %edi; jmp .Lfail
.Lfail_cow:                     mov $14, %edi; jmp .Lfail
.Lfail_close_readback:          mov $15, %edi; jmp .Lfail
.Lfail_unmap_first:             mov $16, %edi; jmp .Lfail
.Lfail_adjacent_page:           mov $17, %edi; jmp .Lfail
.Lfail_open_replace:            mov $18, %edi; jmp .Lfail
.Lfail_fixed_replace:           mov $19, %edi; jmp .Lfail
.Lfail_close_replace:           mov $20, %edi; jmp .Lfail
.Lfail_replacement_contents:    mov $21, %edi; jmp .Lfail
.Lfail_adjacent_after_replace:  mov $22, %edi; jmp .Lfail
.Lfail_final_unmap:              mov $23, %edi; jmp .Lfail
.Lfail_unlink:                   mov $24, %edi; jmp .Lfail
.Lfail_stdout:                   mov $25, %edi
.Lfail:
  mov %edi, %r15d
  cmpl $0, .Lfd(%rip)
  jl .Lcleanup_mapping
  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
.Lcleanup_mapping:
  cmpl $0, .Lmappings(%rip)
  je .Lcleanup_file
  mov $SYS_munmap, %eax
  movabs $0x400000000000, %rdi
  mov $8192, %esi
  syscall
.Lcleanup_file:
  cmpl $0, .Lcreated(%rip)
  je .Lreport_fail
  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
.Lreport_fail:
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lfailure(%rip), %rsi
  mov $(.Lfailure_end-.Lfailure), %edx
  syscall
  mov $60, %eax
  mov %r15d, %edi
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
