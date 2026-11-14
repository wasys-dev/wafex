# SPDX-License-Identifier: MIT
# Exercises the i386 fchmodat2 guest-path adapter on a private writable ext4
# test disk mounted at /mnt/data. AT_SYMLINK_NOFOLLOW must not change the
# target through a symlink; Linux reports EOPNOTSUPP for chmod of the link.
# Build with: as --32 test/fixtures/elf-i386-fchmodat2.S -o /tmp/elf-i386-fchmodat2.o
#             ld -m elf_i386 -static --build-id=none -e _start -o /tmp/elf-i386-fchmodat2 /tmp/elf-i386-fchmodat2.o

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_getpid, 20
.equ SYS_fstat64, 197
.equ SYS_openat, 295
.equ SYS_unlinkat, 301
.equ SYS_symlinkat, 304
.equ SYS_fchmodat2, 452
.equ AT_FDCWD, -100
.equ AT_SYMLINK_NOFOLLOW, 0x100
.equ O_DIRECTORY_CLOEXEC, 0x90000
.equ O_CREAT_EXCL_RDWR_CLOEXEC, 0x800c2
.equ S_IFMT, 0xf000
.equ S_IFREG, 0x8000

.section .rodata
.Lhex:
  .ascii "0123456789abcdef"
.Ldata_directory:
  .asciz "/mnt/data"
.Lsuccess:
  .ascii "I386_FCHMODAT2_OK\n"
.Lsuccess_end:

.section .data
.Ltarget_name:
  .ascii "fex-chmod2-target-"
.Ltarget_digits:
  .ascii "00000000"
  .byte 0
.Llink_name:
  .ascii "fex-chmod2-link-"
.Llink_digits:
  .ascii "00000000"
  .byte 0
.Ldirectory_fd:
  .long -1
.Ltarget_fd:
  .long -1
.Ltarget_created:
  .long 0
.Llink_created:
  .long 0
.Lexit_code:
  .long 0

.section .bss
.balign 8
.Lstat64:
  .zero 96

.section .text
.global _start
.type _start,@function
_start:
  cld
  movl $SYS_getpid, %eax
  int $0x80
  testl %eax, %eax
  js .Lfail_pid
  movl %eax, %ebx
  leal .Ltarget_digits+7, %edi
  movl $8, %ecx
.Lformat_target_pid:
  movl %ebx, %eax
  andl $0xf, %eax
  movzbl .Lhex(,%eax,1), %edx
  movb %dl, (%edi)
  shrl $4, %ebx
  decl %edi
  loop .Lformat_target_pid
  movl %eax, %ebx
  # Use the same process ID suffix for the symlink.
  movl $SYS_getpid, %eax
  int $0x80
  testl %eax, %eax
  js .Lfail_pid
  movl %eax, %ebx
  leal .Llink_digits+7, %edi
  movl $8, %ecx
.Lformat_link_pid:
  movl %ebx, %eax
  andl $0xf, %eax
  movzbl .Lhex(,%eax,1), %edx
  movb %dl, (%edi)
  shrl $4, %ebx
  decl %edi
  loop .Lformat_link_pid

  movl $SYS_openat, %eax
  movl $AT_FDCWD, %ebx
  movl $.Ldata_directory, %ecx
  movl $O_DIRECTORY_CLOEXEC, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_open_directory
  movl %eax, .Ldirectory_fd

  movl $SYS_openat, %eax
  movl .Ldirectory_fd, %ebx
  movl $.Ltarget_name, %ecx
  movl $O_CREAT_EXCL_RDWR_CLOEXEC, %edx
  movl $0600, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_create_target
  movl %eax, .Ltarget_fd
  movl $1, .Ltarget_created

  # The ordinary path follows the directory entry and changes the file mode.
  movl $SYS_fchmodat2, %eax
  movl .Ldirectory_fd, %ebx
  movl $.Ltarget_name, %ecx
  movl $0640, %edx
  xorl %esi, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_chmod_regular
  call .Lcheck_target_mode
  testl %eax, %eax
  jne .Lfail_regular_mode

  # Create a sibling symlink, then request nofollow chmod. The kernel reports
  # EOPNOTSUPP because the link's mode cannot be changed; the target must stay
  # at 0640.
  movl $SYS_symlinkat, %eax
  movl $.Ltarget_name, %ebx
  movl .Ldirectory_fd, %ecx
  movl $.Llink_name, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_symlink
  movl $1, .Llink_created

  movl $SYS_fchmodat2, %eax
  movl .Ldirectory_fd, %ebx
  movl $.Llink_name, %ecx
  movl $0600, %edx
  movl $AT_SYMLINK_NOFOLLOW, %esi
  int $0x80
  cmpl $-95, %eax
  jne .Lfail_nofollow_result
  call .Lcheck_target_mode
  testl %eax, %eax
  jne .Lfail_nofollow_changed_target

  movl $SYS_unlinkat, %eax
  movl .Ldirectory_fd, %ebx
  movl $.Llink_name, %ecx
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_unlink_link
  movl $0, .Llink_created

  movl $SYS_close, %eax
  movl .Ltarget_fd, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_close_target
  movl $-1, .Ltarget_fd
  movl $SYS_unlinkat, %eax
  movl .Ldirectory_fd, %ebx
  movl $.Ltarget_name, %ecx
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_unlink_target
  movl $0, .Ltarget_created
  movl $SYS_close, %eax
  movl .Ldirectory_fd, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_close_directory
  movl $-1, .Ldirectory_fd

  movl $SYS_write, %eax
  movl $1, %ebx
  movl $.Lsuccess, %ecx
  movl $(.Lsuccess_end-.Lsuccess), %edx
  int $0x80
  cmpl $(.Lsuccess_end-.Lsuccess), %eax
  jne .Lfail_marker
  movl $SYS_exit, %eax
  movl $7, %ebx
  int $0x80
  ud2

.Lcheck_target_mode:
  movl $SYS_fstat64, %eax
  movl .Ltarget_fd, %ebx
  movl $.Lstat64, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_fstat
  movl .Lstat64+16, %eax
  andl $S_IFMT, %eax
  cmpl $S_IFREG, %eax
  jne .Lfail_file_type
  movl .Lstat64+16, %eax
  andl $0777, %eax
  cmpl $0640, %eax
  jne .Lreturn_bad_mode
  xorl %eax, %eax
  ret
.Lreturn_bad_mode:
  movl $1, %eax
  ret

.Lfail_pid:                   movl $31, %ebx; jmp .Lfailure
.Lfail_open_directory:        movl $32, %ebx; jmp .Lfailure
.Lfail_create_target:         movl $33, %ebx; jmp .Lfailure
.Lfail_chmod_regular:         movl $34, %ebx; jmp .Lfailure
.Lfail_regular_mode:          movl $35, %ebx; jmp .Lfailure
.Lfail_symlink:               movl $36, %ebx; jmp .Lfailure
.Lfail_nofollow_result:       movl $37, %ebx; jmp .Lfailure
.Lfail_nofollow_changed_target: movl $38, %ebx; jmp .Lfailure
.Lfail_fstat:                 movl $39, %ebx; jmp .Lfailure
.Lfail_file_type:             movl $40, %ebx; jmp .Lfailure
.Lfail_unlink_link:           movl $41, %ebx; jmp .Lfailure
.Lfail_close_target:          movl $42, %ebx; jmp .Lfailure
.Lfail_unlink_target:         movl $43, %ebx; jmp .Lfailure
.Lfail_close_directory:       movl $44, %ebx; jmp .Lfailure
.Lfail_marker:                movl $45, %ebx
.Lfailure:
  movl %ebx, .Lexit_code
  movl .Ltarget_fd, %ebx
  cmpl $-1, %ebx
  je .Lcleanup_link
  movl $SYS_close, %eax
  int $0x80
.Lcleanup_link:
  cmpl $0, .Llink_created
  je .Lcleanup_target
  movl .Ldirectory_fd, %ebx
  cmpl $-1, %ebx
  je .Lcleanup_target
  movl $SYS_unlinkat, %eax
  movl $.Llink_name, %ecx
  xorl %edx, %edx
  int $0x80
.Lcleanup_target:
  cmpl $0, .Ltarget_created
  je .Lcleanup_directory
  movl .Ldirectory_fd, %ebx
  cmpl $-1, %ebx
  je .Lcleanup_directory
  movl $SYS_unlinkat, %eax
  movl $.Ltarget_name, %ecx
  xorl %edx, %edx
  int $0x80
.Lcleanup_directory:
  movl .Ldirectory_fd, %ebx
  cmpl $-1, %ebx
  je .Lexit_failure
  movl $SYS_close, %eax
  int $0x80
.Lexit_failure:
  movl $SYS_exit, %eax
  movl .Lexit_code, %ebx
  int $0x80
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
