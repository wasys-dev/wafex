// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-stat64.S -o /tmp/elf-i386-stat64
// Exercise the 96-byte i386 stat64 ABI for path, symlink, fd, and *at calls.

.section .text
.global _start
.type _start,@function
_start:
  # Use the PID in both names so concurrent native runs do not collide.
  movl $20, %eax                    # __NR_getpid
  int $0x80
  movl %eax, %ecx
  leal file_pid+7, %edi
  movl $8, %edx
.Lmake_file_pid:
  movl %ecx, %eax
  andl $15, %eax
  cmpl $10, %eax
  jb .Lfile_digit
  addl $('a'-10), %eax
  jmp .Lfile_store_digit
.Lfile_digit:
  addl $'0', %eax
.Lfile_store_digit:
  movb %al, (%edi)
  shrl $4, %ecx
  decl %edi
  decl %edx
  jnz .Lmake_file_pid

  movl $20, %eax                    # __NR_getpid
  int $0x80
  movl %eax, %ecx
  leal link_pid+7, %edi
  movl $8, %edx
.Lmake_link_pid:
  movl %ecx, %eax
  andl $15, %eax
  cmpl $10, %eax
  jb .Llink_digit
  addl $('a'-10), %eax
  jmp .Llink_store_digit
.Llink_digit:
  addl $'0', %eax
.Llink_store_digit:
  movb %al, (%edi)
  shrl $4, %ecx
  decl %edi
  decl %edx
  jnz .Lmake_link_pid

  # openat(AT_FDCWD, path, O_CREAT|O_EXCL|O_RDWR, 0600)
  movl $295, %eax                   # __NR_openat
  movl $-100, %ebx
  movl $file_path, %ecx
  movl $0xc2, %edx
  movl $0600, %esi
  int $0x80
  testl %eax, %eax
  js fail_open
  movl %eax, file_fd

  movl $4, %eax                     # __NR_write
  movl file_fd, %ebx
  movl $payload, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_write

  # stat64(path): regular file, size 1, padding zero, inode fields consistent.
  movl $195, %eax                   # __NR_stat64
  movl $file_path, %ebx
  movl $stat_path, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_stat_path
  call check_regular
  testl %eax, %eax
  jne fail_stat_layout

  # fstat64(fd) and fstatat_64(AT_FDCWD,path) report the same inode/size.
  movl $197, %eax                   # __NR_fstat64
  movl file_fd, %ebx
  movl $stat_fd, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_fstat
  movl stat_fd+88, %eax
  cmpl stat_path+88, %eax
  jne fail_inode
  movl stat_fd+92, %eax
  cmpl stat_path+92, %eax
  jne fail_inode

  movl $300, %eax                   # __NR_fstatat64
  movl $-100, %ebx
  movl $file_path, %ecx
  movl $stat_at, %edx
  xorl %esi, %esi
  int $0x80
  testl %eax, %eax
  jne fail_fstatat
  movl stat_at+88, %eax
  cmpl stat_path+88, %eax
  jne fail_inode
  movl stat_at+92, %eax
  cmpl stat_path+92, %eax
  jne fail_inode

  # symlink(target, link), then stat follows and lstat/fstatat nofollow don't.
  movl $83, %eax                    # __NR_symlink
  movl $file_path, %ebx
  movl $link_path, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_symlink

  movl $196, %eax                   # __NR_lstat64
  movl $link_path, %ebx
  movl $stat_link, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_lstat
  movl stat_link+16, %eax
  andl $0170000, %eax
  cmpl $0120000, %eax
  jne fail_link_mode

  movl $195, %eax                   # __NR_stat64
  movl $link_path, %ebx
  movl $stat_follow, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_stat_link
  movl stat_follow+16, %eax
  andl $0170000, %eax
  cmpl $0100000, %eax
  jne fail_follow_mode
  movl stat_follow+88, %eax
  cmpl stat_path+88, %eax
  jne fail_inode
  movl stat_follow+92, %eax
  cmpl stat_path+92, %eax
  jne fail_inode

  movl $300, %eax                   # fstatat64(..., AT_SYMLINK_NOFOLLOW)
  movl $-100, %ebx
  movl $link_path, %ecx
  movl $stat_nofollow, %edx
  movl $0x100, %esi
  int $0x80
  testl %eax, %eax
  jne fail_fstatat_nofollow
  movl stat_nofollow+16, %eax
  andl $0170000, %eax
  cmpl $0120000, %eax
  jne fail_nofollow_mode

  # A null pathname is accepted with AT_EMPTY_PATH and refers to file_fd.
  movl $300, %eax                   # __NR_fstatat64
  movl file_fd, %ebx
  xorl %ecx, %ecx
  movl $stat_empty, %edx
  movl $0x1000, %esi                # AT_EMPTY_PATH
  int $0x80
  testl %eax, %eax
  jne fail_empty_path
  movl stat_empty+88, %eax
  cmpl stat_path+88, %eax
  jne fail_inode
  movl stat_empty+92, %eax
  cmpl stat_path+92, %eax
  jne fail_inode

  # A bad output address must return EFAULT after the path lookup.
  movl $195, %eax
  movl $file_path, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax                    # -EFAULT
  jne fail_bad_output

  # Remove our symlink and file and close the descriptor.
  movl $10, %eax                    # __NR_unlink
  movl $link_path, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup
  movl $10, %eax
  movl $file_path, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup
  movl $6, %eax                     # __NR_close
  movl file_fd, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup

  movl $4, %eax                     # __NR_write
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne fail
  movl $1, %eax                     # __NR_exit
  movl $7, %ebx
  int $0x80

# Check the common regular-file fields and explicit reserved padding.
check_regular:
  movl stat_path+16, %eax
  andl $0170000, %eax
  cmpl $0100000, %eax
  jne .Lbad_regular
  cmpl $1, stat_path+44
  jne .Lbad_regular
  cmpl $0, stat_path+48
  jne .Lbad_regular
  cmpl $0, stat_path+8
  jne .Lbad_regular
  cmpl $0, stat_path+40
  jne .Lbad_regular
  movl stat_path+12, %eax
  cmpl stat_path+88, %eax
  jne .Lbad_regular
  cmpl $1000000000, stat_path+68
  jae .Lbad_regular
  cmpl $1000000000, stat_path+76
  jae .Lbad_regular
  cmpl $1000000000, stat_path+84
  jae .Lbad_regular
  xorl %eax, %eax
  ret
.Lbad_regular:
  movl $1, %eax
  ret

fail_open:             movl $21, %ebx; jmp fail_exit
fail_write:            movl $22, %ebx; jmp fail_exit
fail_stat_path:        movl $23, %ebx; jmp fail_exit
fail_stat_layout:      movl $24, %ebx; jmp fail_exit
fail_fstat:             movl $25, %ebx; jmp fail_exit
fail_inode:             movl $26, %ebx; jmp fail_exit
fail_fstatat:           movl $27, %ebx; jmp fail_exit
fail_symlink:           movl $28, %ebx; jmp fail_exit
fail_lstat:             movl $29, %ebx; jmp fail_exit
fail_link_mode:         movl $30, %ebx; jmp fail_exit
fail_stat_link:         movl $31, %ebx; jmp fail_exit
fail_follow_mode:       movl $32, %ebx; jmp fail_exit
fail_fstatat_nofollow:  movl $33, %ebx; jmp fail_exit
fail_nofollow_mode:     movl $34, %ebx; jmp fail_exit
fail_empty_path:        movl $35, %ebx; jmp fail_exit
fail_bad_output:        movl $36, %ebx; jmp fail_exit
fail_cleanup:           movl $37, %ebx; jmp fail_exit
fail:
  movl $1, %ebx
fail_exit:
  movl $1, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
payload:
  .byte 0x5a
success:
  .ascii "STAT64_OK\n"
.set success_len, .-success

.section .data
.balign 4
file_fd:
  .long -1
file_path:
  .ascii "/tmp/fex-stat64-"
file_pid:
  .ascii "00000000"
  .byte 0
link_path:
  .ascii "/tmp/fex-stat64-link-"
link_pid:
  .ascii "00000000"
  .byte 0

.section .bss
.balign 8
stat_path:
  .zero 96
stat_fd:
  .zero 96
stat_at:
  .zero 96
stat_link:
  .zero 96
stat_follow:
  .zero 96
stat_nofollow:
  .zero 96
stat_empty:
  .zero 96

.section .note.GNU-stack,"",@progbits
