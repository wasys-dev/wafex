// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-stat-legacy.S -o /tmp/elf-i386-stat-legacy
// Checks the i386 32-byte oldstat and 64-byte stat wire formats.

.section .text
.global _start
.type _start,@function
_start:
  # Create a private one-byte file and symlink under /tmp.
  movl $20, %eax                    # __NR_getpid
  int $0x80
  movl %eax, %ecx
  leal file_pid+7, %edi
  movl $8, %edx
.Lpid_digits:
  movl %ecx, %eax
  andl $15, %eax
  cmpl $10, %eax
  jb .Lpid_decimal
  addl $('a'-10), %eax
  jmp .Lpid_store
.Lpid_decimal:
  addl $'0', %eax
.Lpid_store:
  movb %al, (%edi)
  shrl $4, %ecx
  decl %edi
  decl %edx
  jnz .Lpid_digits

  movl $20, %eax
  int $0x80
  movl %eax, %ecx
  leal link_pid+7, %edi
  movl $8, %edx
.Llink_pid_digits:
  movl %ecx, %eax
  andl $15, %eax
  cmpl $10, %eax
  jb .Llink_pid_decimal
  addl $('a'-10), %eax
  jmp .Llink_pid_store
.Llink_pid_decimal:
  addl $'0', %eax
.Llink_pid_store:
  movb %al, (%edi)
  shrl $4, %ecx
  decl %edi
  decl %edx
  jnz .Llink_pid_digits

  movl $5, %eax                    # open(file, O_CREAT|O_EXCL|O_RDWR, 0600)
  movl $file_path, %ebx
  movl $0xc2, %ecx
  movl $0600, %edx
  int $0x80
  testl %eax, %eax
  js fail_open
  movl %eax, file_fd

  movl $4, %eax                    # write one byte
  movl file_fd, %ebx
  movl $payload, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_write

  # stat(106): 64-byte i386 struct stat with old 8:8 device encoding.
  movl $106, %eax
  movl $file_path, %ebx
  movl $stat_file, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_stat
  call check_stat32_regular
  testl %eax, %eax
  jne fail_stat_layout

  # The modern 96-byte stat64 view carries the same encoded device in its low
  # word; this checks that stat32 preserves the high half of new_encode_dev.
  movl $195, %eax                   # __NR_stat64
  movl $file_path, %ebx
  movl $stat64_file, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_stat64
  movl stat64_file, %eax
  cmpl stat_file, %eax
  jne fail_device_encoding

  # fstat(108) returns the same inode and size.
  movl $108, %eax
  movl file_fd, %ebx
  movl $stat_fd, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_fstat
  movl stat_fd+4, %eax
  cmpl stat_file+4, %eax
  jne fail_inode
  cmpl $1, stat_fd+20
  jne fail_inode

  # stat's path lookup follows the symlink; lstat reports the link itself.
  movl $83, %eax                    # symlink(file_path, link_path)
  movl $file_path, %ebx
  movl $link_path, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_symlink

  movl $107, %eax                   # lstat(link_path)
  movl $link_path, %ebx
  movl $stat_link, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_lstat
  movl stat_link+8, %eax
  andl $0170000, %eax
  cmpl $0120000, %eax
  jne fail_link_mode

  movl $106, %eax                   # stat(link_path)
  movl $link_path, %ebx
  movl $stat_follow, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_stat_link
  movl stat_follow+4, %eax
  cmpl stat_file+4, %eax
  jne fail_inode

  # The old ABI has a 16-bit inode. A file such as /dev/null fits, while
  # temporary filesystem inodes may correctly produce EOVERFLOW.
  movl $18, %eax                    # oldstat("/dev/null")
  movl $dev_null, %ebx
  movl $old_devnull, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_oldstat
  movzwl old_devnull+2, %eax
  cmpl $5, %eax
  jne fail_oldstat_layout
  movzwl old_devnull+4, %eax        # character device mode
  andl $0170000, %eax
  cmpl $0020000, %eax
  jne fail_oldstat_layout
  cmpl $0, old_devnull+14           # explicit wire alignment padding
  jne fail_oldstat_layout

  # oldfstat(28) uses the same legacy wire layout.
  movl $5, %eax                     # open /dev/null read-only
  movl $dev_null, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  js fail_open_devnull
  movl %eax, devnull_fd
  movl $28, %eax                    # oldfstat
  movl devnull_fd, %ebx
  movl $old_fd, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_oldfstat
  movzwl old_fd+2, %eax
  cmpl $5, %eax
  jne fail_oldfstat_layout
  movzwl old_fd+4, %eax
  andl $0170000, %eax
  cmpl $0020000, %eax
  jne fail_oldfstat_layout

  # oldstat on our temporary file follows the kernel's 16-bit inode rule.
  movl $18, %eax
  movl $file_path, %ebx
  movl $old_file, %ecx
  int $0x80
  cmpl $65535, stat_file+4
  ja .Lexpect_old_file_overflow
  testl %eax, %eax
  jne fail_oldstat_file
  movzwl old_file+2, %eax
  movl stat_file+4, %edx
  cmpl %edx, %eax
  jne fail_oldstat_layout
  cmpl $1, old_file+16
  jne fail_oldstat_layout
  jmp .Lold_file_done
.Lexpect_old_file_overflow:
  cmpl $-75, %eax                   # EOVERFLOW if inode does not fit
  jne fail_oldstat_file
.Lold_file_done:

  # oldlstat must either return the link's representable fields or EOVERFLOW.
  movl $84, %eax                    # oldlstat(link_path)
  movl $link_path, %ebx
  movl $old_link, %ecx
  int $0x80
  cmpl $65535, stat_link+4
  ja .Lexpect_old_link_overflow
  testl %eax, %eax
  jne fail_oldlstat
  movzwl old_link+2, %eax
  cmpl stat_link+4, %eax
  jne fail_oldlstat_layout
  movzwl old_link+6, %eax
  andl $0170000, %eax
  cmpl $0120000, %eax
  jne fail_oldlstat_layout
  jmp .Lold_link_done
.Lexpect_old_link_overflow:
  cmpl $-75, %eax
  jne fail_oldlstat
.Lold_link_done:

  # Errors and output copy order: path lookup first, then EFAULT; invalid fd
  # reports EBADF before touching the result pointer.
  movl $106, %eax
  movl $missing_path, %ebx
  movl $stat_file, %ecx
  int $0x80
  cmpl $-2, %eax                    # ENOENT
  jne fail_missing
  movl $108, %eax
  movl $-1, %ebx
  movl $stat_file, %ecx
  int $0x80
  cmpl $-9, %eax                    # EBADF
  jne fail_bad_fd
  movl $106, %eax
  movl $file_path, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax                   # EFAULT
  jne fail_bad_output
  movl $18, %eax                    # oldstat output EFAULT
  movl $dev_null, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax
  jne fail_bad_output

  # Remove only the objects and descriptors created by this fixture.
  movl $10, %eax                    # unlink symlink and file
  movl $link_path, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup
  movl $10, %eax
  movl $file_path, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup
  movl $6, %eax
  movl devnull_fd, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup
  movl $6, %eax
  movl file_fd, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup

  movl $4, %eax
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne fail
  movl $1, %eax
  movl $7, %ebx
  int $0x80

check_stat32_regular:
  movl stat_file+8, %eax
  andl $0170000, %eax
  cmpl $0100000, %eax
  jne .Lbad_stat32
  cmpl $1, stat_file+20
  jne .Lbad_stat32
  cmpl $0, stat_file
  je .Lbad_stat32
  cmpl $0, stat_file+16
  jne .Lbad_stat32
  cmpl $0, stat_file+56
  jne .Lbad_stat32
  cmpl $0, stat_file+60
  jne .Lbad_stat32
  cmpl $1000000000, stat_file+36
  jae .Lbad_stat32
  cmpl $1000000000, stat_file+44
  jae .Lbad_stat32
  cmpl $1000000000, stat_file+52
  jae .Lbad_stat32
  xorl %eax, %eax
  ret
.Lbad_stat32:
  movl $1, %eax
  ret

fail_open:             movl $1, %ebx; jmp fail_exit
fail_write:            movl $2, %ebx; jmp fail_exit
fail_stat:             movl $3, %ebx; jmp fail_exit
fail_stat_layout:      movl $4, %ebx; jmp fail_exit
fail_stat64:           movl $24, %ebx; jmp fail_exit
fail_device_encoding:  movl $25, %ebx; jmp fail_exit
fail_fstat:            movl $5, %ebx; jmp fail_exit
fail_inode:            movl $6, %ebx; jmp fail_exit
fail_symlink:          movl $7, %ebx; jmp fail_exit
fail_lstat:            movl $8, %ebx; jmp fail_exit
fail_link_mode:        movl $9, %ebx; jmp fail_exit
fail_stat_link:        movl $10, %ebx; jmp fail_exit
fail_oldstat:          movl $11, %ebx; jmp fail_exit
fail_oldstat_layout:   movl $12, %ebx; jmp fail_exit
fail_open_devnull:     movl $13, %ebx; jmp fail_exit
fail_oldfstat:         movl $14, %ebx; jmp fail_exit
fail_oldfstat_layout:  movl $15, %ebx; jmp fail_exit
fail_oldstat_file:     movl $16, %ebx; jmp fail_exit
fail_oldlstat:         movl $17, %ebx; jmp fail_exit
fail_oldlstat_layout:  movl $18, %ebx; jmp fail_exit
fail_missing:          movl $19, %ebx; jmp fail_exit
fail_bad_fd:           movl $20, %ebx; jmp fail_exit
fail_bad_output:       movl $21, %ebx; jmp fail_exit
fail_cleanup:          movl $22, %ebx; jmp fail_exit
fail:                  movl $23, %ebx
fail_exit:
  movl $1, %eax
  int $0x80

.section .rodata
dev_null: .asciz "/dev/null"
missing_path: .asciz "/fex-legacy-stat-must-not-exist"
payload: .ascii "x"
success: .ascii "I386_STAT_LEGACY_OK\n"
.set success_len, . - success

.section .data
file_path: .ascii "/tmp/fex-stat-legacy-"
file_pid: .ascii "00000000"
         .byte 0
link_path: .ascii "/tmp/fex-stat-link-"
link_pid: .ascii "00000000"
         .byte 0

.section .bss
.align 4
file_fd: .long 0
devnull_fd: .long 0
stat_file: .space 64
stat64_file: .space 96
stat_fd: .space 64
stat_link: .space 64
stat_follow: .space 64
old_devnull: .space 32
old_fd: .space 32
old_file: .space 32
old_link: .space 32
