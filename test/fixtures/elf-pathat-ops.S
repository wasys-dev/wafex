// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-pathat-ops.S \
//   -o /tmp/elf-pathat-ops && /tmp/elf-pathat-ops

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_openat, 257
.equ SYS_mkdirat, 258
.equ SYS_unlinkat, 263
.equ SYS_renameat, 264
.equ SYS_linkat, 265
.equ SYS_symlinkat, 266
.equ SYS_renameat2, 316
.equ SYS_getpid, 39
.equ AT_FDCWD, -100
.equ AT_REMOVEDIR, 0x200
.equ RENAME_NOREPLACE, 1
.equ O_CREAT_EXCL_RDWR, 0xc2

.macro MAKE_CHILD Destination, Suffix
  lea .Ldir_path(%rip), %rsi
  lea \Destination(%rip), %rdi
.Lcopy_dir_\@:
  movb (%rsi), %al
  movb %al, (%rdi)
  inc %rsi
  inc %rdi
  test %al, %al
  jnz .Lcopy_dir_\@
  dec %rdi
  movb $'/', (%rdi)
  inc %rdi
  lea \Suffix(%rip), %rsi
.Lcopy_suffix_\@:
  movb (%rsi), %al
  movb %al, (%rdi)
  inc %rsi
  inc %rdi
  test %al, %al
  jnz .Lcopy_suffix_\@
.endm

.section .rodata
.Lhex_digits:
  .ascii "0123456789abcdef"
.Lsuffix_a:
  .asciz "a"
.Lsuffix_b:
  .asciz "b"
.Lsuffix_c:
  .asciz "c"
.Lsuffix_d:
  .asciz "d"
.Lsuffix_link:
  .asciz "link"
.Lpayload:
  .ascii "at-data"
.Lsuccess:
  .ascii "PATHAT_OPS_OK\n"
.Lsuccess_end:

.section .data
.balign 8
.Ldir_path:
  .ascii "/tmp/fex-pathat-"
.Ldir_pid:
  .space 9
.Lfile_a:
  .zero 64
.Lfile_b:
  .zero 64
.Lfile_c:
  .zero 64
.Lfile_d:
  .zero 64
.Lsymlink:
  .zero 64

.section .bss
.balign 16
.Lread_buffer:
  .zero 8

.section .text
.global _start
.type _start,@function
_start:
  // Build a per-process directory name to avoid collisions across runs.
  mov $SYS_getpid, %eax
  syscall
  test %rax, %rax
  js .Lfail_getpid
  mov %eax, %r8d
  lea .Ldir_pid(%rip), %rdi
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

  MAKE_CHILD .Lfile_a, .Lsuffix_a
  MAKE_CHILD .Lfile_b, .Lsuffix_b
  MAKE_CHILD .Lfile_c, .Lsuffix_c
  MAKE_CHILD .Lfile_d, .Lsuffix_d
  MAKE_CHILD .Lsymlink, .Lsuffix_link

  mov $SYS_mkdirat, %eax
  mov $AT_FDCWD, %edi
  lea .Ldir_path(%rip), %rsi
  mov $0700, %edx
  syscall
  test %rax, %rax
  jne .Lfail_mkdirat

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_a(%rip), %rsi
  mov $O_CREAT_EXCL_RDWR, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_openat
  mov %eax, %r12d

  mov $SYS_write, %eax
  mov %r12d, %edi
  lea .Lpayload(%rip), %rsi
  mov $7, %edx
  syscall
  cmp $7, %rax
  jne .Lfail_write

  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_linkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_a(%rip), %rsi
  mov $AT_FDCWD, %edx
  lea .Lfile_b(%rip), %r10
  xor %r8d, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_linkat

  mov $SYS_renameat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_b(%rip), %rsi
  mov $AT_FDCWD, %edx
  lea .Lfile_c(%rip), %r10
  syscall
  test %rax, %rax
  jne .Lfail_renameat

  mov $SYS_renameat2, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_c(%rip), %rsi
  mov $AT_FDCWD, %edx
  lea .Lfile_d(%rip), %r10
  mov $RENAME_NOREPLACE, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_renameat2

  mov $SYS_symlinkat, %eax
  lea .Lfile_d(%rip), %rdi
  mov $AT_FDCWD, %esi
  lea .Lsymlink(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_symlinkat

  // Opening through the new symlink confirms that the target pathname was
  // preserved exactly by the adapter.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lsymlink(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_symlink_open
  mov %eax, %r12d
  mov $SYS_read, %eax
  mov %r12d, %edi
  lea .Lread_buffer(%rip), %rsi
  mov $7, %edx
  syscall
  cmp $7, %rax
  jne .Lfail_symlink_read
  lea .Lread_buffer(%rip), %rsi
  lea .Lpayload(%rip), %rdi
  mov $7, %ecx
.Lcompare_payload:
  movb (%rsi), %al
  cmpb (%rdi), %al
  jne .Lfail_symlink_data
  inc %rsi
  inc %rdi
  dec %ecx
  jnz .Lcompare_payload
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lsymlink(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_unlink_symlink

  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_a(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_unlink_a

  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_d(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_unlink_d

  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Ldir_path(%rip), %rsi
  mov $AT_REMOVEDIR, %edx
  syscall
  test %rax, %rax
  jne .Lfail_rmdir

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

.Lfail_getpid:          mov $1, %edi; jmp .Lexit_fail
.Lfail_mkdirat:         mov $2, %edi; jmp .Lexit_fail
.Lfail_openat:          mov $3, %edi; jmp .Lexit_fail
.Lfail_write:           mov $4, %edi; jmp .Lexit_fail
.Lfail_close:           mov $5, %edi; jmp .Lexit_fail
.Lfail_linkat:          mov $6, %edi; jmp .Lexit_fail
.Lfail_renameat:        mov $7, %edi; jmp .Lexit_fail
.Lfail_renameat2:       mov $8, %edi; jmp .Lexit_fail
.Lfail_symlinkat:       mov $9, %edi; jmp .Lexit_fail
.Lfail_symlink_open:    mov $10, %edi; jmp .Lexit_fail
.Lfail_symlink_read:    mov $11, %edi; jmp .Lexit_fail
.Lfail_symlink_data:    mov $12, %edi; jmp .Lexit_fail
.Lfail_unlink_symlink:  mov $13, %edi; jmp .Lexit_fail
.Lfail_unlink_a:        mov $14, %edi; jmp .Lexit_fail
.Lfail_unlink_d:        mov $15, %edi; jmp .Lexit_fail
.Lfail_rmdir:           mov $16, %edi; jmp .Lexit_fail
.Lfail_stdout:          mov $17, %edi
.Lexit_fail:
  mov $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
