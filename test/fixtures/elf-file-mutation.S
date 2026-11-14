// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-file-mutation.S \
//   -o /tmp/elf-file-mutation && /tmp/elf-file-mutation

.equ SYS_write, 1
.equ SYS_open, 2
.equ SYS_close, 3
.equ SYS_fstat, 5
.equ SYS_lseek, 8
.equ SYS_unlink, 87
.equ SYS_chown, 92
.equ SYS_lchown, 94
.equ SYS_getuid, 102
.equ SYS_getgid, 104
.equ SYS_truncate, 76
.equ O_RDWR_CREAT_EXCL, 0xc2
.equ SEEK_END, 2
.equ STAT_UID, 28
.equ STAT_GID, 32
.equ STAT_SIZE, 48

.section .rodata
.Lpayload:
  .ascii "abcdef"
.Lsuccess:
  .ascii "FILE_MUTATION_OK\n"
.Lsuccess_end:
.Lhex_digits:
  .ascii "0123456789abcdef"

.section .data
.balign 8
.Lpath:
  .ascii "/tmp/fex-file-mutation-"
.Lpath_pid:
  .space 9

.section .bss
.balign 16
.Lstat_buffer:
  .zero 144

.section .text
.global _start
.type _start,@function
_start:
  // Generate a per-process pathname to avoid colliding with other runs.
  mov $39, %eax
  syscall
  test %rax, %rax
  js .Lfail_getpid
  mov %eax, %r15d
  mov %r15d, %r8d
  lea .Lpath_pid(%rip), %rdi
  lea .Lhex_digits(%rip), %r9
  mov $8, %ecx
.Lwrite_pid_hex:
  mov %r8d, %eax
  shr $28, %eax
  and $15, %eax
  movb (%r9,%rax,1), %dl
  movb %dl, (%rdi)
  inc %rdi
  shl $4, %r8d
  dec %ecx
  jnz .Lwrite_pid_hex
  movb $0, (%rdi)

  // Create and write a private file before exercising pathname truncate.
  mov $SYS_open, %eax
  lea .Lpath(%rip), %rdi
  mov $O_RDWR_CREAT_EXCL, %esi
  mov $0600, %edx
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %r12d

  mov $SYS_write, %eax
  mov %r12d, %edi
  lea .Lpayload(%rip), %rsi
  mov $6, %edx
  syscall
  cmp $6, %rax
  jne .Lfail_write_file

  mov $SYS_truncate, %eax
  lea .Lpath(%rip), %rdi
  mov $3, %esi
  syscall
  test %rax, %rax
  jne .Lfail_truncate

  mov $SYS_lseek, %eax
  mov %r12d, %edi
  xor %esi, %esi
  mov $SEEK_END, %edx
  syscall
  cmp $3, %rax
  jne .Lfail_size

  // Chown to the process's existing uid/gid, which is valid for the owner.
  mov $SYS_getuid, %eax
  syscall
  test %rax, %rax
  js .Lfail_getuid
  mov %eax, %r13d
  mov $SYS_getgid, %eax
  syscall
  test %rax, %rax
  js .Lfail_getgid
  mov %eax, %r14d

  mov $SYS_chown, %eax
  lea .Lpath(%rip), %rdi
  mov %r13d, %esi
  mov %r14d, %edx
  syscall
  test %rax, %rax
  jne .Lfail_chown

  mov $SYS_lchown, %eax
  lea .Lpath(%rip), %rdi
  mov %r13d, %esi
  mov %r14d, %edx
  syscall
  test %rax, %rax
  jne .Lfail_lchown

  mov $SYS_fstat, %eax
  mov %r12d, %edi
  lea .Lstat_buffer(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_fstat
  cmpq $3, .Lstat_buffer+STAT_SIZE(%rip)
  jne .Lfail_stat_data
  cmpl %r13d, .Lstat_buffer+STAT_UID(%rip)
  jne .Lfail_stat_data
  cmpl %r14d, .Lstat_buffer+STAT_GID(%rip)
  jne .Lfail_stat_data

  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
  test %rax, %rax
  jne .Lfail_unlink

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

.Lfail_getpid:      mov $1, %edi; jmp .Lexit_fail
.Lfail_open:        mov $2, %edi; jmp .Lexit_fail
.Lfail_write_file:  mov $3, %edi; jmp .Lexit_fail
.Lfail_truncate:    mov $4, %edi; jmp .Lexit_fail
.Lfail_size:        mov $5, %edi; jmp .Lexit_fail
.Lfail_getuid:      mov $6, %edi; jmp .Lexit_fail
.Lfail_getgid:      mov $7, %edi; jmp .Lexit_fail
.Lfail_chown:       mov $8, %edi; jmp .Lexit_fail
.Lfail_lchown:      mov $9, %edi; jmp .Lexit_fail
.Lfail_fstat:       mov $10, %edi; jmp .Lexit_fail
.Lfail_stat_data:   mov $11, %edi; jmp .Lexit_fail
.Lfail_close:       mov $12, %edi; jmp .Lexit_fail
.Lfail_unlink:      mov $13, %edi; jmp .Lexit_fail
.Lfail_stdout:      mov $14, %edi
.Lexit_fail:
  mov $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
