# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-shared-mapping-owned.S -o /tmp/elf-shared-mapping-owned && /tmp/elf-shared-mapping-owned

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_openat, 257
.equ SYS_close, 3
.equ SYS_pread64, 17
.equ SYS_mmap, 9
.equ SYS_mprotect, 10
.equ SYS_munmap, 11
.equ SYS_ftruncate, 77
.equ SYS_unlink, 87
.equ SYS_getpid, 39
.equ SYS_exit, 60
.equ AT_FDCWD, -100
.equ O_RDONLY_CLOEXEC, 0x80000
.equ O_RDWR_CREAT_EXCL_CLOEXEC, 0x800c2
.equ MAP_SHARED_FIXED_NOREPLACE, 0x100001
.equ MAP_SHARED_ANON_FIXED_NOREPLACE, 0x100021
.equ PROT_READ_WRITE, 3

.section .rodata
.balign 8
.Lmarker:
  .quad 0x8877665544332211
.Lsuccess:
  .ascii "SHARED_MAPPING_OK\n"
.Lsuccess_end:
.Lhex:
  .ascii "0123456789abcdef"

.section .data
.Lpath:
  .ascii "/tmp/fex-shared-map-owned-"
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
.Lstage:
  .byte 0

.section .text
.global _start
.type _start,@function
_start:
  movb $1, .Lstage(%rip)
  mov $SYS_getpid, %eax
  syscall
  test %rax, %rax
  js .Lfail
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

  movb $2, .Lstage(%rip)
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  mov $O_RDWR_CREAT_EXCL_CLOEXEC, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail
  mov %eax, .Lfd(%rip)
  movl $1, .Lcreated(%rip)

  movb $3, .Lstage(%rip)
  mov $SYS_ftruncate, %eax
  mov .Lfd(%rip), %edi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne .Lfail

  # Two guest virtual addresses map the same shared file page.
  movb $4, .Lstage(%rip)
  mov $SYS_mmap, %eax
  movabs $0x500000000000, %rdi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED_FIXED_NOREPLACE, %r10d
  mov .Lfd(%rip), %r8d
  mov $4096, %r9d
  syscall
  movabs $0x500000000000, %r12
  cmp %r12, %rax
  jne .Lfail
  movl $1, .Lmappings(%rip)

  movb $5, .Lstage(%rip)
  mov $SYS_mmap, %eax
  movabs $0x500000002000, %rdi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED_FIXED_NOREPLACE, %r10d
  mov .Lfd(%rip), %r8d
  mov $4096, %r9d
  syscall
  movabs $0x500000002000, %r13
  cmp %r13, %rax
  jne .Lfail
  movl $2, .Lmappings(%rip)

  movb $6, .Lstage(%rip)
  movabs $0x1122334455667788, %rax
  mov %rax, (%r12)
  movabs $0x1122334455667788, %r14
  cmp %r14, (%r13)
  jne .Lfail

  # Verify the update reached the file, not just a guest alias.
  movb $7, .Lstage(%rip)
  mov $SYS_pread64, %eax
  mov .Lfd(%rip), %edi
  lea .Lreadback(%rip), %rsi
  mov $8, %edx
  mov $4096, %r10d
  syscall
  cmp $8, %rax
  jne .Lfail
  cmp %r14, .Lreadback(%rip)
  jne .Lfail

  movb $8, .Lstage(%rip)
  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail
  movl $-1, .Lfd(%rip)

  # A shared anonymous mapping is accepted too. NOMMU may implement the
  # kernel-side process-sharing semantics as private because it has no fork.
  movb $9, .Lstage(%rip)
  mov $SYS_mmap, %eax
  movabs $0x500000004000, %rdi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED_ANON_FIXED_NOREPLACE, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $0x500000004000, %r15
  cmp %r15, %rax
  jne .Lfail
  movl $3, .Lmappings(%rip)
  movabs $0x0123456789abcdef, %rax
  mov %rax, (%r15)
  cmp %rax, (%r15)
  jne .Lfail

  movb $10, .Lstage(%rip)
  mov $SYS_munmap, %eax
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail
  movl $2, .Lmappings(%rip)
  mov $SYS_munmap, %eax
  mov %r13, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail
  movl $1, .Lmappings(%rip)
  mov $SYS_munmap, %eax
  mov %r15, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail
  movl $0, .Lmappings(%rip)

  # A read-only shared backing may be mapped read-only but cannot acquire
  # write permission later, and a writable MAP_SHARED request must fail.
  movb $11, .Lstage(%rip)
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  mov $O_RDONLY_CLOEXEC, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail
  mov %eax, .Lfd(%rip)

  movb $12, .Lstage(%rip)
  mov $SYS_mmap, %eax
  movabs $0x500000000000, %rdi
  mov $4096, %esi
  mov $1, %edx
  mov $MAP_SHARED_FIXED_NOREPLACE, %r10d
  mov .Lfd(%rip), %r8d
  mov $4096, %r9d
  syscall
  movabs $0x500000000000, %r12
  cmp %r12, %rax
  jne .Lfail
  movl $1, .Lmappings(%rip)
  movabs $0x1122334455667788, %r14
  cmp %r14, (%r12)
  jne .Lfail

  movb $13, .Lstage(%rip)
  mov $SYS_mprotect, %eax
  mov %r12, %rdi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  syscall
  cmp $-13, %rax
  jne .Lfail

  movb $14, .Lstage(%rip)
  mov $SYS_munmap, %eax
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail
  movl $0, .Lmappings(%rip)

  movb $15, .Lstage(%rip)
  mov $SYS_mmap, %eax
  movabs $0x500000000000, %rdi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED_FIXED_NOREPLACE, %r10d
  mov .Lfd(%rip), %r8d
  mov $4096, %r9d
  syscall
  cmp $-13, %rax
  jne .Lfail

  movb $16, .Lstage(%rip)
  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail
  movl $-1, .Lfd(%rip)

  movb $17, .Lstage(%rip)
  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
  test %rax, %rax
  jne .Lfail
  movl $0, .Lcreated(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $.Lsuccess_end-.Lsuccess, %edx
  syscall
  cmp $.Lsuccess_end-.Lsuccess, %rax
  jne .Lfail
  mov $7, %edi
  jmp .Lexit

.Lfail:
  # Close only the file and mappings created by this fixture, then return the
  # stage as a useful failure code for the outer runner.
  mov .Lmappings(%rip), %ecx
  test %ecx, %ecx
  jz .Lcleanup_fd
  cmp $3, %ecx
  jb .Lcleanup_second
  mov $SYS_munmap, %eax
  movabs $0x500000004000, %rdi
  mov $4096, %esi
  syscall
.Lcleanup_second:
  cmp $2, %ecx
  jb .Lcleanup_first
  mov $SYS_munmap, %eax
  movabs $0x500000002000, %rdi
  mov $4096, %esi
  syscall
.Lcleanup_first:
  cmp $1, %ecx
  jb .Lcleanup_fd
  mov $SYS_munmap, %eax
  movabs $0x500000000000, %rdi
  mov $4096, %esi
  syscall
.Lcleanup_fd:
  mov .Lfd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_path
  mov $SYS_close, %eax
  syscall
.Lcleanup_path:
  cmpl $0, .Lcreated(%rip)
  je .Lfailure_exit
  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
.Lfailure_exit:
  movzbl .Lstage(%rip), %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2
