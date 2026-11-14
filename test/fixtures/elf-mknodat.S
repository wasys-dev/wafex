# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-mknodat.S \
#   -o /tmp/elf-mknodat && /tmp/elf-mknodat

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_getpid, 39
.equ SYS_mknod, 133
.equ SYS_exit, 60
.equ SYS_newfstatat, 262
.equ SYS_unlinkat, 263
.equ SYS_openat, 257
.equ SYS_mknodat, 259
.equ AT_FDCWD, -100
.equ O_DIRECTORY_CLOEXEC, 0x90000
.equ O_RDONLY_NONBLOCK_CLOEXEC, 0x80800
.equ O_WRONLY_NONBLOCK_CLOEXEC, 0x80801
.equ O_RDWR, 2
.equ SEEK_SET, 0
.equ S_IFIFO_0600, 0x1180
.equ S_IFREG_0600, 0x8180
.equ S_IFSOCK_0600, 0xC180
.equ S_IFMT, 0xF000
.equ S_IFIFO, 0x1000
.equ S_IFREG, 0x8000
.equ EFAULT, 14
.equ EINVAL, 22

.section .rodata
.Lhex:
  .ascii "0123456789abcdef"
.Ltmp:
  .asciz "/tmp"
.Lbyte:
  .ascii "N"
.Lsuccess:
  .ascii "MKNODAT_OK\n"
.Lsuccess_end:

.section .data
.Lfifo_name:
  .ascii "fex-mknodat-fifo-"
.Lfifo_digits:
  .ascii "0000000000000000"
  .byte 0
.Lregular_path:
  .ascii "/tmp/fex-mknodat-regular-"
.Lregular_digits:
  .ascii "0000000000000000"
  .byte 0
.Linvalid_name:
  .ascii "fex-mknodat-invalid-"
.Linvalid_digits:
  .ascii "0000000000000000"
  .byte 0

.section .bss
.balign 16
.Lstat:
  .zero 144
.Ldirfd:
  .zero 4
.Lreadfd:
  .zero 4
.Lwritefd:
  .zero 4
.Lregularfd:
  .zero 4
.Lreadbyte:
  .zero 1

.section .text
.global _start
.type _start,@function
_start:
  mov $SYS_getpid, %eax
  syscall
  mov %eax, %r12d
  mov %r12d, %r8d
  lea .Lfifo_digits(%rip), %rdi
  mov $16, %ecx
.Lformat_fifo_pid:
  mov %r8d, %eax
  and $15, %eax
  lea .Lhex(%rip), %rdx
  movzbl (%rdx,%rax), %edx
  mov %dl, -1(%rdi,%rcx)
  shr $4, %r8d
  loop .Lformat_fifo_pid
  mov %r12d, %r8d
  lea .Lregular_digits(%rip), %rdi
  mov $16, %ecx
.Lformat_regular_pid:
  mov %r8d, %eax
  and $15, %eax
  lea .Lhex(%rip), %rdx
  movzbl (%rdx,%rax), %edx
  mov %dl, -1(%rdi,%rcx)
  shr $4, %r8d
  loop .Lformat_regular_pid
  mov %r12d, %r8d
  lea .Linvalid_digits(%rip), %rdi
  mov $16, %ecx
.Lformat_invalid_pid:
  mov %r8d, %eax
  and $15, %eax
  lea .Lhex(%rip), %rdx
  movzbl (%rdx,%rax), %edx
  mov %dl, -1(%rdi,%rcx)
  shr $4, %r8d
  loop .Lformat_invalid_pid

  # Keep an open /tmp directory and use a relative mknodat path.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Ltmp(%rip), %rsi
  mov $O_DIRECTORY_CLOEXEC, %edx
  syscall
  test %rax, %rax
  js .Lfail_directory
  mov %eax, .Ldirfd(%rip)

  # Create a FIFO with mknodat, then verify its x86-64 stat mode.
  mov $SYS_mknodat, %eax
  mov .Ldirfd(%rip), %edi
  lea .Lfifo_name(%rip), %rsi
  mov $S_IFIFO_0600, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_fifo_create

  mov $SYS_newfstatat, %eax
  mov .Ldirfd(%rip), %edi
  lea .Lfifo_name(%rip), %rsi
  lea .Lstat(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_fifo_stat
  mov .Lstat+24(%rip), %eax
  and $S_IFMT, %eax
  cmp $S_IFIFO, %eax
  jne .Lfail_fifo_type

  # Invalid node types and invalid guest paths retain the kernel error ABI.
  mov $SYS_mknodat, %eax
  mov .Ldirfd(%rip), %edi
  lea .Linvalid_name(%rip), %rsi
  mov $0xF180, %edx            # Unknown node type must be rejected by the kernel.
  xor %r10d, %r10d
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_invalid_mode
  mov $SYS_mknodat, %eax
  mov .Ldirfd(%rip), %edi
  movabs $0xfffffffffffff000, %rsi
  mov $S_IFIFO_0600, %edx
  xor %r10d, %r10d
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_path

  # Open both ends without blocking, then transfer one byte through the FIFO.
  mov $SYS_openat, %eax
  mov .Ldirfd(%rip), %edi
  lea .Lfifo_name(%rip), %rsi
  mov $O_RDONLY_NONBLOCK_CLOEXEC, %edx
  syscall
  test %rax, %rax
  js .Lfail_fifo_reader
  mov %eax, .Lreadfd(%rip)
  mov $SYS_openat, %eax
  mov .Ldirfd(%rip), %edi
  lea .Lfifo_name(%rip), %rsi
  mov $O_WRONLY_NONBLOCK_CLOEXEC, %edx
  syscall
  test %rax, %rax
  js .Lfail_fifo_writer
  mov %eax, .Lwritefd(%rip)
  mov $SYS_write, %eax
  mov .Lwritefd(%rip), %edi
  lea .Lbyte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_fifo_write
  mov $SYS_read, %eax
  mov .Lreadfd(%rip), %edi
  lea .Lreadbyte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_fifo_read
  cmpb $'N', .Lreadbyte(%rip)
  jne .Lfail_fifo_payload

  mov $SYS_close, %eax
  mov .Lreadfd(%rip), %edi
  syscall
  mov $SYS_close, %eax
  mov .Lwritefd(%rip), %edi
  syscall
  mov $SYS_unlinkat, %eax
  mov .Ldirfd(%rip), %edi
  lea .Lfifo_name(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_fifo_unlink

  # Also create a regular file through the legacy mknod/AT_FDCWD entry.
  mov $SYS_mknod, %eax
  lea .Lregular_path(%rip), %rdi
  mov $S_IFREG_0600, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_regular_create
  mov $SYS_newfstatat, %eax
  mov $AT_FDCWD, %edi
  lea .Lregular_path(%rip), %rsi
  lea .Lstat(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_regular_stat
  mov .Lstat+24(%rip), %eax
  and $S_IFMT, %eax
  cmp $S_IFREG, %eax
  jne .Lfail_regular_type
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lregular_path(%rip), %rsi
  mov $O_RDWR, %edx
  syscall
  test %rax, %rax
  js .Lfail_regular_open
  mov %eax, .Lregularfd(%rip)
  mov $SYS_close, %eax
  mov .Lregularfd(%rip), %edi
  syscall
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lregular_path(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_regular_unlink

  mov $SYS_close, %eax
  mov .Ldirfd(%rip), %edi
  syscall
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write_marker
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_directory:       mov $1, %edi; jmp .Lexit_fail
.Lfail_fifo_create:     mov $2, %edi; jmp .Lexit_fail
.Lfail_fifo_stat:       mov $3, %edi; jmp .Lexit_fail
.Lfail_fifo_type:       mov $4, %edi; jmp .Lexit_fail
.Lfail_invalid_mode:    mov $5, %edi; jmp .Lexit_fail
.Lfail_bad_path:        mov $6, %edi; jmp .Lexit_fail
.Lfail_fifo_reader:     mov $7, %edi; jmp .Lexit_fail
.Lfail_fifo_writer:     mov $8, %edi; jmp .Lexit_fail
.Lfail_fifo_write:      mov $9, %edi; jmp .Lexit_fail
.Lfail_fifo_read:       mov $10, %edi; jmp .Lexit_fail
.Lfail_fifo_payload:    mov $11, %edi; jmp .Lexit_fail
.Lfail_fifo_unlink:     mov $12, %edi; jmp .Lexit_fail
.Lfail_regular_create:  mov $13, %edi; jmp .Lexit_fail
.Lfail_regular_stat:    mov $14, %edi; jmp .Lexit_fail
.Lfail_regular_type:    mov $15, %edi; jmp .Lexit_fail
.Lfail_regular_open:    mov $16, %edi; jmp .Lexit_fail
.Lfail_regular_unlink:  mov $17, %edi; jmp .Lexit_fail
.Lfail_write_marker:    mov $18, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
