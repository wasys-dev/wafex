// SPDX-License-Identifier: MIT
// Build only for isolated target-VM development:
//   clang-18 --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//     -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-mincore.S \
//     -o /tmp/elf-mincore
.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_mmap, 9
.equ SYS_mprotect, 10
.equ SYS_munmap, 11
.equ SYS_mincore, 27
.equ SYS_getpid, 39
.equ SYS_exit, 60
.equ SYS_ftruncate, 77
.equ SYS_unlink, 87
.equ SYS_openat, 257
.equ AT_FDCWD, -100
.equ O_RDWR_CREAT_TRUNC_CLOEXEC, 0x80242
.equ PROT_NONE, 0
.equ PROT_READ, 1
.equ PROT_WRITE, 2
.equ MAP_PRIVATE, 2
.equ MAP_PRIVATE_ANONYMOUS, 0x22
.equ PAGE_SIZE, 4096

.section .rodata
.Lhex:
  .ascii "0123456789abcdef"
.Lfile_byte:
  .byte 0x5a
.Lsuccess:
  .ascii "MINCORE_OK\n"
.Lsuccess_end:

.section .data
.Lfile_path:
  .ascii "/tmp/fex-mincore-"
.Lfile_pid:
  .ascii "00000000"
  .byte 0

.section .bss
.balign 8
.Lcheck_vector:
  .zero 2
.Lhole_vector:
  .zero 4
.Lfile_vector:
  .zero 2

.section .text
.global _start
.type _start,@function
_start:
  cld
  mov $-1, %r13
  mov $-1, %r14
  mov $-1, %r15
  mov $-1, %rbp

  mov $SYS_getpid, %eax
  syscall
  test %rax, %rax
  js .Lfail_pid
  mov %eax, %r8d
  lea .Lfile_pid(%rip), %rdi
  lea .Lhex(%rip), %r9
  mov $8, %ecx
.Lformat_pid:
  mov %r8d, %eax
  shr $28, %eax
  and $15, %eax
  movzbl (%r9,%rax), %edx
  mov %dl, (%rdi)
  inc %rdi
  shl $4, %r8d
  dec %ecx
  jnz .Lformat_pid

  mov $SYS_unlink, %eax
  lea .Lfile_path(%rip), %rdi
  syscall

  # Touch every page before querying it; a PROT_NONE VMA remains queryable.
  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov $(4 * PAGE_SIZE), %esi
  mov $(PROT_READ | PROT_WRITE), %edx
  mov $MAP_PRIVATE_ANONYMOUS, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_anon_mmap
  mov %rax, %r13
  movb $0x11, 0(%r13)
  movb $0x22, PAGE_SIZE(%r13)
  movb $0x33, (2 * PAGE_SIZE)(%r13)
  movb $0x44, (3 * PAGE_SIZE)(%r13)

  # x86 mincore rejects an unaligned start before inspecting mappings.
  mov $SYS_mincore, %eax
  lea 1(%r13), %rdi
  mov $PAGE_SIZE, %esi
  lea .Lcheck_vector(%rip), %rdx
  syscall
  cmp $-22, %rax
  jne .Lfail_unaligned

  mov $SYS_mprotect, %eax
  lea PAGE_SIZE(%r13), %rdi
  mov $PAGE_SIZE, %esi
  mov $PROT_NONE, %edx
  syscall
  test %rax, %rax
  js .Lfail_none_protect

  movb $0xaa, .Lcheck_vector(%rip)
  movb $0xaa, .Lcheck_vector+1(%rip)
  mov $SYS_mincore, %eax
  mov %r13, %rdi
  mov $(2 * PAGE_SIZE), %esi
  lea .Lcheck_vector(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_none_mincore
  cmpb $1, .Lcheck_vector(%rip)
  jne .Lfail_none_first
  cmpb $1, .Lcheck_vector+1(%rip)
  jne .Lfail_none_second

  # The output vector itself faults after one byte. mincore must retain that
  # valid prefix and return EFAULT.
  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov $(2 * PAGE_SIZE), %esi
  mov $(PROT_READ | PROT_WRITE), %edx
  mov $MAP_PRIVATE_ANONYMOUS, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_vector_mmap
  mov %rax, %r14
  movb $0xaa, (PAGE_SIZE - 1)(%r14)
  movb $0xaa, PAGE_SIZE(%r14)
  mov $SYS_mprotect, %eax
  lea PAGE_SIZE(%r14), %rdi
  mov $PAGE_SIZE, %esi
  mov $PROT_READ, %edx
  syscall
  test %rax, %rax
  js .Lfail_vector_protect
  mov $SYS_mincore, %eax
  mov %r13, %rdi
  mov $(2 * PAGE_SIZE), %esi
  lea (PAGE_SIZE - 1)(%r14), %rdx
  syscall
  cmp $-14, %rax
  jne .Lfail_vector_result
  cmpb $1, (PAGE_SIZE - 1)(%r14)
  jne .Lfail_vector_prefix
  cmpb $0xaa, PAGE_SIZE(%r14)
  jne .Lfail_vector_tail

  # A later hole returns ENOMEM after copying statuses for the preceding VMA.
  mov $SYS_munmap, %eax
  lea (2 * PAGE_SIZE)(%r13), %rdi
  mov $PAGE_SIZE, %esi
  syscall
  test %rax, %rax
  js .Lfail_hole_unmap
  movb $0xaa, .Lhole_vector(%rip)
  movb $0xaa, .Lhole_vector+1(%rip)
  movb $0xaa, .Lhole_vector+2(%rip)
  movb $0xaa, .Lhole_vector+3(%rip)
  mov $SYS_mincore, %eax
  mov %r13, %rdi
  mov $(4 * PAGE_SIZE), %esi
  lea .Lhole_vector(%rip), %rdx
  syscall
  cmp $-12, %rax
  jne .Lfail_hole_result
  cmpb $1, .Lhole_vector(%rip)
  jne .Lfail_hole_prefix0
  cmpb $1, .Lhole_vector+1(%rip)
  jne .Lfail_hole_prefix1
  cmpb $0xaa, .Lhole_vector+2(%rip)
  jne .Lfail_hole_tail0
  cmpb $0xaa, .Lhole_vector+3(%rip)
  jne .Lfail_hole_tail1

  # A file mapping beyond page-rounded EOF is a BusError range, not resident.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_path(%rip), %rsi
  mov $O_RDWR_CREAT_TRUNC_CLOEXEC, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %ebp
  mov $SYS_ftruncate, %eax
  mov %ebp, %edi
  mov $PAGE_SIZE, %esi
  syscall
  test %rax, %rax
  jne .Lfail_truncate
  mov $SYS_write, %eax
  mov %ebp, %edi
  lea .Lfile_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_file_write

  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov $(2 * PAGE_SIZE), %esi
  mov $(PROT_READ | PROT_WRITE), %edx
  mov $MAP_PRIVATE, %r10d
  mov %ebp, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_file_mmap
  mov %rax, %r15
  movb (%r15), %al
  movb $0xaa, .Lfile_vector(%rip)
  movb $0xaa, .Lfile_vector+1(%rip)
  mov $SYS_mincore, %eax
  mov %r15, %rdi
  mov $(2 * PAGE_SIZE), %esi
  lea .Lfile_vector(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_file_mincore
  cmpb $1, .Lfile_vector(%rip)
  jne .Lfail_file_present
  cmpb $0, .Lfile_vector+1(%rip)
  jne .Lfail_file_eof

  xor %r12d, %r12d
  jmp .Lcleanup

.Lfail_pid:             mov $1, %r12d; jmp .Lcleanup
.Lfail_anon_mmap:       mov $2, %r12d; jmp .Lcleanup
.Lfail_unaligned:       mov $3, %r12d; jmp .Lcleanup
.Lfail_none_protect:    mov $4, %r12d; jmp .Lcleanup
.Lfail_none_mincore:    mov $5, %r12d; jmp .Lcleanup
.Lfail_none_first:      mov $6, %r12d; jmp .Lcleanup
.Lfail_none_second:     mov $7, %r12d; jmp .Lcleanup
.Lfail_vector_mmap:     mov $8, %r12d; jmp .Lcleanup
.Lfail_vector_protect:  mov $9, %r12d; jmp .Lcleanup
.Lfail_vector_result:   mov $10, %r12d; jmp .Lcleanup
.Lfail_vector_prefix:   mov $11, %r12d; jmp .Lcleanup
.Lfail_vector_tail:     mov $12, %r12d; jmp .Lcleanup
.Lfail_hole_unmap:      mov $13, %r12d; jmp .Lcleanup
.Lfail_hole_result:     mov $14, %r12d; jmp .Lcleanup
.Lfail_hole_prefix0:    mov $15, %r12d; jmp .Lcleanup
.Lfail_hole_prefix1:    mov $16, %r12d; jmp .Lcleanup
.Lfail_hole_tail0:      mov $17, %r12d; jmp .Lcleanup
.Lfail_hole_tail1:      mov $18, %r12d; jmp .Lcleanup
.Lfail_open:            mov $19, %r12d; jmp .Lcleanup
.Lfail_truncate:        mov $20, %r12d; jmp .Lcleanup
.Lfail_file_write:      mov $21, %r12d; jmp .Lcleanup
.Lfail_file_mmap:       mov $22, %r12d; jmp .Lcleanup
.Lfail_file_mincore:    mov $23, %r12d; jmp .Lcleanup
.Lfail_file_present:    mov $24, %r12d; jmp .Lcleanup
.Lfail_file_eof:        mov $25, %r12d

.Lcleanup:
  cmp $-1, %r15
  je .Lcleanup_vector
  mov $SYS_munmap, %eax
  mov %r15, %rdi
  mov $(2 * PAGE_SIZE), %esi
  syscall
.Lcleanup_vector:
  cmp $-1, %r14
  je .Lcleanup_anon
  mov $SYS_munmap, %eax
  mov %r14, %rdi
  mov $(2 * PAGE_SIZE), %esi
  syscall
.Lcleanup_anon:
  cmp $-1, %r13
  je .Lcleanup_file
  mov $SYS_munmap, %eax
  mov %r13, %rdi
  mov $(4 * PAGE_SIZE), %esi
  syscall
.Lcleanup_file:
  cmp $-1, %rbp
  je .Lcleanup_unlink
  mov $SYS_close, %eax
  mov %ebp, %edi
  syscall
.Lcleanup_unlink:
  mov $SYS_unlink, %eax
  lea .Lfile_path(%rip), %rdi
  syscall
  test %r12d, %r12d
  jne .Lexit
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_token
  xor %r12d, %r12d
.Lexit:
  mov $SYS_exit, %eax
  mov %r12d, %edi
  syscall
  ud2
.Lfail_token:
  mov $26, %r12d
  jmp .Lexit
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
