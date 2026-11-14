// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-statfs.S -o /tmp/elf-i386-statfs
// Exercises the i386 statfs/statfs64 wire layouts and strict statfs64 size checks.

.section .text
.global _start
.type _start,@function
_start:
  # statfs("/tmp", 64-byte i386 struct statfs)
  movl $99, %eax
  movl $path, %ebx
  movl $statfs_path, %ecx
  int $0x80
  testl %eax, %eax
  js fail_statfs
  cmpl $0, statfs_path+4
  jle fail_statfs_layout
  cmpl $0, statfs_path+48
  jne fail_statfs_padding
  cmpl $0, statfs_path+52
  jne fail_statfs_padding
  cmpl $0, statfs_path+56
  jne fail_statfs_padding
  cmpl $0, statfs_path+60
  jne fail_statfs_padding

  # fstatfs on the same path.
  movl $5, %eax                    # open("/tmp", O_RDONLY)
  movl $path, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  js fail_open
  movl %eax, fd
  movl $100, %eax                  # fstatfs
  movl fd, %ebx
  movl $statfs_fd, %ecx
  int $0x80
  testl %eax, %eax
  js fail_fstatfs
  movl statfs_fd+4, %eax
  cmpl statfs_path+4, %eax
  jne fail_statfs_layout

  # statfs64: 84-byte compat struct, counters are 64-bit at offset 8.
  movl $268, %eax
  movl $path, %ebx
  movl $84, %ecx
  movl $statfs64_path, %edx
  int $0x80
  testl %eax, %eax
  js fail_statfs64
  cmpl $0, statfs64_path+4
  jle fail_statfs64_layout
  cmpl $0, statfs64_path+68
  jne fail_statfs64_padding
  cmpl $0, statfs64_path+72
  jne fail_statfs64_padding
  cmpl $0, statfs64_path+76
  jne fail_statfs64_padding
  cmpl $0, statfs64_path+80
  jne fail_statfs64_padding

  # fstatfs64 on the same descriptor.
  movl $269, %eax
  movl fd, %ebx
  movl $84, %ecx
  movl $statfs64_fd, %edx
  int $0x80
  testl %eax, %eax
  js fail_fstatfs64
  movl statfs64_fd+8, %eax
  cmpl statfs64_path+8, %eax
  jne fail_statfs64_layout
  movl statfs64_fd+12, %eax
  cmpl statfs64_path+12, %eax
  jne fail_statfs64_layout

  # Linux validates the statfs64 size before pathname/FD lookup.
  movl $268, %eax
  movl $bad_path, %ebx
  movl $83, %ecx
  movl $statfs64_path, %edx
  int $0x80
  cmpl $-22, %eax                 # -EINVAL
  jne fail_size_check
  movl $269, %eax
  movl $-1, %ebx
  movl $83, %ecx
  movl $statfs64_fd, %edx
  int $0x80
  cmpl $-22, %eax                 # -EINVAL
  jne fail_size_check

  # Valid query followed by an invalid result pointer is EFAULT.
  movl $99, %eax
  movl $path, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax                 # -EFAULT
  jne fail_bad_output
  movl $268, %eax
  movl $path, %ebx
  movl $84, %ecx
  movl $1, %edx
  int $0x80
  cmpl $-14, %eax                 # -EFAULT
  jne fail_bad_output

  movl $6, %eax                   # close(fd)
  movl fd, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_close

  movl $4, %eax                   # write token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne fail
  movl $1, %eax                   # exit(7)
  movl $7, %ebx
  int $0x80

fail_statfs:          movl $1, %ebx; jmp fail_exit
fail_statfs_layout:   movl $2, %ebx; jmp fail_exit
fail_statfs_padding:  movl $3, %ebx; jmp fail_exit
fail_open:            movl $4, %ebx; jmp fail_exit
fail_fstatfs:         movl $5, %ebx; jmp fail_exit
fail_statfs64:        movl $6, %ebx; jmp fail_exit
fail_statfs64_layout: movl $8, %ebx; jmp fail_exit
fail_statfs64_padding:movl $9, %ebx; jmp fail_exit
fail_fstatfs64:       movl $10, %ebx; jmp fail_exit
fail_size_check:      movl $11, %ebx; jmp fail_exit
fail_bad_output:      movl $12, %ebx; jmp fail_exit
fail_close:           movl $13, %ebx; jmp fail_exit
fail:                 movl $14, %ebx
fail_exit:
  movl $1, %eax
  int $0x80

.section .rodata
path: .asciz "/tmp"
bad_path: .asciz "/fex-i386-statfs-path-must-not-exist"
success: .ascii "I386_STATFS_OK\n"
.set success_len, . - success

.section .bss
.align 4
fd: .long 0
statfs_path: .space 64
statfs_fd: .space 64
statfs64_path: .space 84
statfs64_fd: .space 84
