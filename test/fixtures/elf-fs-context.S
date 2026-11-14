// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-fs-context.S -o /tmp/elf-fs-context && /tmp/elf-fs-context
.global _start
.type _start,@function

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_fcntl, 72
.equ SYS_exit, 60
.equ SYS_open_tree, 428
.equ SYS_fsopen, 430
.equ SYS_fspick, 433
.equ AT_FDCWD, -100
.equ AT_EMPTY_PATH, 0x1000
.equ OPEN_TREE_CLOEXEC, 0x80000
.equ FSOPEN_CLOEXEC, 1
.equ FSPICK_CLOEXEC, 1
.equ F_GETFD, 1
.equ FD_CLOEXEC, 1

.section .text
_start:
  # open_tree without CLONE only returns an O_PATH handle. It does not mount
  # or alter the current namespace.
  mov $SYS_open_tree, %eax
  mov $AT_FDCWD, %edi
  lea relative_path(%rip), %rsi
  mov $OPEN_TREE_CLOEXEC, %edx
  syscall
  test %rax, %rax
  js .Lfail_open_tree
  mov %eax, %r12d

  mov $SYS_fcntl, %eax
  mov %r12d, %edi
  mov $F_GETFD, %esi
  xor %edx, %edx
  syscall
  test $FD_CLOEXEC, %eax
  jz .Lfail_cloexec

  # Empty path is permitted only with AT_EMPTY_PATH. This makes a second
  # harmless query through the first returned path fd.
  mov $SYS_open_tree, %eax
  mov %r12d, %edi
  lea empty_path(%rip), %rsi
  mov $(AT_EMPTY_PATH|OPEN_TREE_CLOEXEC), %edx
  syscall
  test %rax, %rax
  js .Lfail_empty_path
  mov %eax, %r13d

  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  # These operations only open and close fs_context descriptors. They never
  # issue fsconfig, create a mount, or change the current namespace.
  mov $SYS_fsopen, %eax
  lea filesystem_name(%rip), %rdi
  mov $FSOPEN_CLOEXEC, %esi
  syscall
  cmp $-1, %rax                 # EPERM when CAP_SYS_ADMIN is unavailable
  je .Lpermission_skip
  test %rax, %rax
  js .Lfail_fsopen
  mov %eax, %r12d
  mov $SYS_fcntl, %eax
  mov %r12d, %edi
  mov $F_GETFD, %esi
  xor %edx, %edx
  syscall
  test $FD_CLOEXEC, %eax
  jz .Lfail_fsopen_cloexec
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_fspick, %eax
  mov $AT_FDCWD, %edi
  lea root_path(%rip), %rsi
  mov $FSPICK_CLOEXEC, %edx
  syscall
  cmp $-1, %rax                 # same capability gate as fsopen
  je .Lpermission_skip
  test %rax, %rax
  js .Lfail_fspick
  mov %eax, %r12d
  mov $SYS_fcntl, %eax
  mov %r12d, %edi
  mov $F_GETFD, %esi
  xor %edx, %edx
  syscall
  test $FD_CLOEXEC, %eax
  jz .Lfail_fspick_cloexec
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lpermission_skip:
  mov $SYS_write, %eax
  mov $1, %edi
  lea permission_skip(%rip), %rsi
  mov $(permission_skip_end-permission_skip), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lfail_open_tree:         mov $1, %edi; jmp .Lexit
.Lfail_cloexec:            mov $2, %edi; jmp .Lexit
.Lfail_empty_path:         mov $3, %edi; jmp .Lexit
.Lfail_close:              mov $4, %edi; jmp .Lexit
.Lfail_fsopen:             mov $5, %edi; jmp .Lexit
.Lfail_fsopen_cloexec:     mov $6, %edi; jmp .Lexit
.Lfail_fspick:             mov $7, %edi; jmp .Lexit
.Lfail_fspick_cloexec:     mov $8, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
relative_path:
  .asciz "."
empty_path:
  .byte 0
root_path:
  .asciz "/"
filesystem_name:
  .asciz "tmpfs"
success:
  .ascii "fs context: open_tree query, fsopen/fspick and close pass\n"
success_end:
permission_skip:
  .ascii "FS_CONTEXT_NATIVE_NO_PERMISSION\n"
permission_skip_end:

.section .note.GNU-stack,"",@progbits
