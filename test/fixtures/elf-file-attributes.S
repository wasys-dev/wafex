# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-file-attributes.S \
#   -o /tmp/elf-file-attributes && /tmp/elf-file-attributes

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_getuid, 102
.equ SYS_exit, 60
.equ SYS_fchownat, 260
.equ SYS_newfstatat, 262
.equ SYS_unlinkat, 263
.equ SYS_symlinkat, 266
.equ SYS_fchmodat, 268
.equ SYS_openat, 257
.equ SYS_fchmodat2, 452
.equ AT_FDCWD, -100
.equ AT_SYMLINK_NOFOLLOW, 0x100
.equ AT_EMPTY_PATH, 0x1000
.equ EOPNOTSUPP, 95

.section .rodata
.Lhex:
  .ascii "0123456789abcdef"
.Lempty:
  .asciz ""
.Lsuccess:
  .ascii "FILE_ATTRIBUTES_OK\n"
.Lsuccess_end:
.Ltmp_directory:
  .asciz "/tmp"

.section .data
.Lfile_path:
  .ascii "/tmp/fex-file-attributes-"
.Lfile_digits:
  .ascii "0000000000000000"
  .byte 0
.Llink_path:
  .ascii "/tmp/fex-file-attributes-link-"
.Llink_digits:
  .ascii "0000000000000000"
  .byte 0

.section .bss
.balign 8
.Lstat_buffer:
  .zero 144

.section .text
.global _start
.type _start,@function
_start:
  mov $-1, %r12d
  mov $-1, %r13d
  mov $SYS_getuid, %eax
  syscall
  mov %eax, %r14d

  # Use this process id to give the temporary file a unique name.
  mov $39, %eax
  syscall
  mov %eax, %r8d
  lea .Lfile_digits(%rip), %rdi
  lea .Llink_digits(%rip), %rsi
  mov $16, %ecx
.Lformat_pid:
  mov %r8d, %eax
  and $15, %eax
  lea .Lhex(%rip), %rdx
  movzbl (%rdx,%rax), %edx
  mov %dl, -1(%rdi,%rcx)
  mov %dl, -1(%rsi,%rcx)
  shr $4, %r8d
  loop .Lformat_pid

  # Remove leftovers from an interrupted prior run by the same process id.
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Llink_path(%rip), %rsi
  xor %edx, %edx
  syscall
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_path(%rip), %rsi
  xor %edx, %edx
  syscall

  # Keep a directory descriptor so relative pathname calls exercise dirfd.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Ltmp_directory(%rip), %rsi
  mov $0x90000, %edx              # O_DIRECTORY | O_CLOEXEC
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_directory
  mov %eax, %r13d

  # Create a file and exercise the legacy fchmodat syscall.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_path(%rip), %rsi
  mov $0xC2, %edx                 # O_CREAT | O_EXCL | O_RDWR
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %r12d

  mov $SYS_fchmodat, %eax
  mov %r13d, %edi
  lea .Lfile_path+5(%rip), %rsi   # Relative to the open /tmp directory.
  mov $0640, %edx
  syscall
  test %rax, %rax
  jne .Lfail_chmodat
  lea .Lfile_path(%rip), %rsi
  mov $0640, %edx
  call .Lcheck_mode
  test %eax, %eax
  jne .Lfail_mode_0640

  # fchownat must pass AT_SYMLINK_NOFOLLOW to the kernel for a link path.
  mov $SYS_symlinkat, %eax
  lea .Lfile_path(%rip), %rdi
  mov %r13d, %esi
  lea .Llink_path+5(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_symlink

  mov $SYS_fchownat, %eax
  mov %r13d, %edi
  lea .Llink_path+5(%rip), %rsi
  mov %r14d, %edx                # Preserve the current symlink owner.
  mov $-1, %r10d                 # Preserve its group.
  mov $AT_SYMLINK_NOFOLLOW, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_chown_nofollow

  # Empty pathname plus AT_EMPTY_PATH addresses the open file descriptor.
  mov $SYS_fchownat, %eax
  mov %r12d, %edi
  lea .Lempty(%rip), %rsi
  mov $-1, %edx
  mov $-1, %r10d
  mov $AT_EMPTY_PATH, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_chown_empty

  # fchmodat2 also supports the kernel's empty-path operation.
  mov $SYS_fchmodat2, %eax
  mov %r12d, %edi
  lea .Lempty(%rip), %rsi
  mov $0604, %edx
  mov $AT_EMPTY_PATH, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_chmod_empty

  # On Linux, changing a symlink's mode is unsupported; verify the kernel's
  # AT_SYMLINK_NOFOLLOW result rather than accidentally chmodding its target.
  mov $SYS_fchmodat2, %eax
  mov %r13d, %edi
  lea .Llink_path+5(%rip), %rsi
  mov $0600, %edx
  mov $AT_SYMLINK_NOFOLLOW, %r10d
  syscall
  cmp $-EOPNOTSUPP, %rax
  jne .Lfail_chmod_nofollow

  lea .Lfile_path(%rip), %rsi
  mov $0604, %edx
  call .Lcheck_mode
  test %eax, %eax
  jne .Lfail_mode_0604

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write
  mov $7, %r15d
  jmp .Lcleanup

# Input pathname in RSI and expected low permission bits in EDX.
.Lcheck_mode:
  mov %edx, %ebx
  mov $SYS_newfstatat, %eax
  mov $AT_FDCWD, %edi
  lea .Lstat_buffer(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lcheck_mode_failed
  mov .Lstat_buffer+24(%rip), %eax
  and $0777, %eax
  cmp %ebx, %eax
  setne %al
  movzbl %al, %eax
  ret
.Lcheck_mode_failed:
  mov $1, %eax
  ret

.Lfail_open:           mov $1, %r15d; jmp .Lcleanup
.Lfail_chmodat:        mov $2, %r15d; jmp .Lcleanup
.Lfail_mode_0640:      mov $3, %r15d; jmp .Lcleanup
.Lfail_symlink:        mov $4, %r15d; jmp .Lcleanup
.Lfail_chown_nofollow: mov $5, %r15d; jmp .Lcleanup
.Lfail_chown_empty:    mov $6, %r15d; jmp .Lcleanup
.Lfail_chmod_empty:    mov $8, %r15d; jmp .Lcleanup
.Lfail_chmod_nofollow: mov $9, %r15d; jmp .Lcleanup
.Lfail_mode_0604:      mov $10, %r15d; jmp .Lcleanup
.Lfail_write:          mov $11, %r15d
.Lfail_directory:      mov $12, %r15d; jmp .Lcleanup
.Lcleanup:
  test %r13d, %r13d
  js .Lcleanup_absolute
  mov $SYS_unlinkat, %eax
  mov %r13d, %edi
  lea .Llink_path+5(%rip), %rsi
  xor %edx, %edx
  syscall
  mov $SYS_unlinkat, %eax
  mov %r13d, %edi
  lea .Lfile_path+5(%rip), %rsi
  xor %edx, %edx
  syscall
  jmp .Lclose_fds
.Lcleanup_absolute:
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Llink_path(%rip), %rsi
  xor %edx, %edx
  syscall
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lfile_path(%rip), %rsi
  xor %edx, %edx
  syscall
.Lclose_fds:
  test %r12d, %r12d
  js .Lclose_directory
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
.Lclose_directory:
  test %r13d, %r13d
  js .Lexit
  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
.Lexit:
  mov $SYS_exit, %eax
  mov %r15d, %edi
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
