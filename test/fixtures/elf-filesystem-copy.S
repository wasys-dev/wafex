// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-filesystem-copy.S \
//   -o /tmp/elf-filesystem-copy && /tmp/elf-filesystem-copy

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_open, 2
.equ SYS_close, 3
.equ SYS_stat, 4
.equ SYS_fstat, 5
.equ SYS_readlink, 89
.equ SYS_openat, 257
.equ SYS_newfstatat, 262
.equ SYS_readlinkat, 267
.equ AT_FDCWD, -100
.equ EFAULT, 14
.equ STAT_INO, 8
.equ STAT_SIZE, 48
.equ LINK_CAPACITY, 512
.equ STAT_SIZE_BYTES, 144

.section .rodata
.Lproc_exe:
  .asciz "/proc/self/exe"
.Lsuccess:
  .ascii "FILESYSTEM_COPY_OK\n"
.Lsuccess_end:

// Put the terminating NUL at the last byte of a guest 4 KiB page. The next
// page remains part of the ordinary load segment; this exercises string-copy
// termination at the boundary without relying on host mprotect behavior.
.balign 4096
.space 4096 - 15
.Lproc_exe_page_end:
  .ascii "/proc/self/exe"
  .byte 0

.section .bss
.balign 16
.Lelf_header:
  .zero 4
.Lreadlink_buffer:
  .zero LINK_CAPACITY + 1
.Lreadlinkat_buffer:
  .zero LINK_CAPACITY + 1
.Lstat_path:
  .zero STAT_SIZE_BYTES
.Lfstat_fd:
  .zero STAT_SIZE_BYTES
.Lnewfstatat_path:
  .zero STAT_SIZE_BYTES

.section .text
.global _start
.type _start,@function
_start:
  // Exercise open with a guest pathname whose NUL is the final byte of a page.
  mov $SYS_open, %eax
  lea .Lproc_exe_page_end(%rip), %rdi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %r12d

  // Read enough bytes to verify that /proc/self/exe resolves to this ELF.
  mov $SYS_read, %eax
  mov %r12d, %edi
  lea .Lelf_header(%rip), %rsi
  mov $4, %edx
  syscall
  cmp $4, %rax
  jne .Lfail_read
  cmpl $0x464c457f, .Lelf_header(%rip)
  jne .Lfail_elf_header

  // Exercise openat independently on the same boundary-terminated path.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lproc_exe_page_end(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_openat
  mov %eax, %r13d

  mov $SYS_read, %eax
  mov %r13d, %edi
  lea .Lelf_header(%rip), %rsi
  mov $4, %edx
  syscall
  cmp $4, %rax
  jne .Lfail_read
  cmpl $0x464c457f, .Lelf_header(%rip)
  jne .Lfail_elf_header

  // Fill both output buffers with a sentinel. readlink must return the exact
  // byte count without writing a terminating NUL at that position.
  lea .Lreadlink_buffer(%rip), %rdi
  mov $(LINK_CAPACITY + 1), %ecx
  mov $0xa5, %al
.Lfill_readlink:
  mov %al, (%rdi)
  inc %rdi
  dec %ecx
  jnz .Lfill_readlink

  mov $SYS_readlink, %eax
  lea .Lproc_exe(%rip), %rdi
  lea .Lreadlink_buffer(%rip), %rsi
  mov $LINK_CAPACITY, %edx
  syscall
  test %rax, %rax
  jle .Lfail_readlink
  cmp $LINK_CAPACITY, %rax
  ja .Lfail_readlink
  mov %rax, %r14
  lea .Lreadlink_buffer(%rip), %rsi
  cmpb $0xa5, (%rsi,%r14,1)
  jne .Lfail_readlink_terminator

  lea .Lreadlinkat_buffer(%rip), %rdi
  mov $(LINK_CAPACITY + 1), %ecx
  mov $0xa5, %al
.Lfill_readlinkat:
  mov %al, (%rdi)
  inc %rdi
  dec %ecx
  jnz .Lfill_readlinkat

  mov $SYS_readlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lproc_exe(%rip), %rsi
  lea .Lreadlinkat_buffer(%rip), %rdx
  mov $LINK_CAPACITY, %r10d
  syscall
  cmp %r14, %rax
  jne .Lfail_readlinkat
  lea .Lreadlinkat_buffer(%rip), %rdi
  cmpb $0xa5, (%rdi,%r14,1)
  jne .Lfail_readlinkat_terminator

  // The two calls must return the same exact bytes. Also use the returned
  // pathname in a later stat call, so a truncated or corrupted link fails.
  lea .Lreadlink_buffer(%rip), %rsi
  lea .Lreadlinkat_buffer(%rip), %rdi
  mov %r14, %rcx
.Lcompare_links:
  test %rcx, %rcx
  jz .Llinks_equal
  movb (%rsi), %al
  cmpb (%rdi), %al
  jne .Lfail_readlink_bytes
  inc %rsi
  inc %rdi
  dec %rcx
  jmp .Lcompare_links
.Llinks_equal:
  lea .Lreadlink_buffer(%rip), %rsi
  movb $0, (%rsi,%r14,1)

  // The pathname produced by readlink must itself resolve to the same file.
  mov $SYS_stat, %eax
  mov %rsi, %rdi
  lea .Lstat_path(%rip), %rsi
  syscall
  test %rax, %rax
  js .Lfail_stat

  mov $SYS_fstat, %eax
  mov %r12d, %edi
  lea .Lfstat_fd(%rip), %rsi
  syscall
  test %rax, %rax
  js .Lfail_fstat

  mov $SYS_newfstatat, %eax
  mov $AT_FDCWD, %edi
  lea .Lreadlink_buffer(%rip), %rsi
  lea .Lnewfstatat_path(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_newfstatat

  // Compare device, inode, and size across stat, fstat, and newfstatat.
  mov .Lstat_path+0(%rip), %rax
  cmp .Lfstat_fd+0(%rip), %rax
  jne .Lfail_stat_identity
  cmp .Lnewfstatat_path+0(%rip), %rax
  jne .Lfail_stat_identity
  mov .Lstat_path+STAT_INO(%rip), %rax
  cmp .Lfstat_fd+STAT_INO(%rip), %rax
  jne .Lfail_stat_identity
  cmp .Lnewfstatat_path+STAT_INO(%rip), %rax
  jne .Lfail_stat_identity
  mov .Lstat_path+STAT_SIZE(%rip), %rax
  cmp .Lfstat_fd+STAT_SIZE(%rip), %rax
  jne .Lfail_stat_identity
  cmp .Lnewfstatat_path+STAT_SIZE(%rip), %rax
  jne .Lfail_stat_identity

  // A pathname pointer beyond the process linear-memory range must report
  // EFAULT. This is deliberately not the small address 1, which may be mapped
  // by an incomplete guest VMA setup.
  mov $SYS_open, %eax
  movabs $0xfffffffffffff000, %rdi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_path

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write

  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall

  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_open:          mov $1, %edi; jmp .Lexit_fail
.Lfail_read:          mov $2, %edi; jmp .Lexit_fail
.Lfail_elf_header:    mov $3, %edi; jmp .Lexit_fail
.Lfail_openat:        mov $4, %edi; jmp .Lexit_fail
.Lfail_readlink:      mov $5, %edi; jmp .Lexit_fail
.Lfail_readlinkat:    mov $6, %edi; jmp .Lexit_fail
.Lfail_readlink_terminator:   mov $7, %edi; jmp .Lexit_fail
.Lfail_readlinkat_terminator: mov $8, %edi; jmp .Lexit_fail
.Lfail_readlink_bytes: mov $9, %edi; jmp .Lexit_fail
.Lfail_stat:          mov $10, %edi; jmp .Lexit_fail
.Lfail_fstat:         mov $11, %edi; jmp .Lexit_fail
.Lfail_newfstatat:    mov $12, %edi; jmp .Lexit_fail
.Lfail_stat_identity: mov $13, %edi; jmp .Lexit_fail
.Lfail_bad_path:      mov $14, %edi; jmp .Lexit_fail
.Lfail_write:         mov $15, %edi
.Lexit_fail:
  mov $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
