# SPDX-License-Identifier: MIT
# Exercises i386 mknodat, fchmodat, and fchownat with 32-bit guest pathnames
# on the private writable ext4 test disk mounted at /mnt/data.
# Build with: clang-18 -m32 -nostdlib -static -Wl,-m,elf_i386 -Wl,-e,_start \
#   test/fixtures/elf-i386-node-attributes.S -o /tmp/elf-i386-node-attributes

.equ SYS_exit, 1
.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_getpid, 20
.equ SYS_fstat64, 197
.equ SYS_getuid32, 199
.equ SYS_getgid32, 200
.equ SYS_openat, 295
.equ SYS_mknodat, 297
.equ SYS_fchownat, 298
.equ SYS_unlinkat, 301
.equ SYS_fchmodat, 306
.equ AT_FDCWD, -100
.equ O_DIRECTORY_CLOEXEC, 0x90000
.equ O_NONBLOCK_CLOEXEC, 0x80800
.equ O_WRONLY_NONBLOCK_CLOEXEC, 0x80801
.equ S_IFMT, 0xf000
.equ S_IFIFO, 0x1000
.equ S_IFIFO_0600, 0x1180
.equ S_IFIFO_0640, 0x11a0

.section .rodata
.Lhex:
  .ascii "0123456789abcdef"
.Ldata_directory:
  .asciz "/mnt/data"
.Lpayload:
  .ascii "fifo"
.Lsuccess:
  .ascii "I386_NODE_ATTRIBUTES_OK\n"
.Lsuccess_end:

.section .data
.Lnode_name:
  .ascii "fex-node-attrs-"
.Lpid_digits:
  .ascii "00000000"
  .byte 0
.Ldirectory_fd:
  .long -1
.Lread_fd:
  .long -1
.Lwrite_fd:
  .long -1
.Lcreated:
  .long 0
.Lexit_code:
  .long 0
.Luid:
  .long 0
.Lgid:
  .long 0

.section .bss
.balign 8
.Lstat64:
  .zero 96
.Lreadback:
  .zero 4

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
  leal .Lpid_digits+7, %edi
  movl $8, %ecx
.Lformat_pid:
  movl %ebx, %eax
  andl $0xf, %eax
  movzbl .Lhex(,%eax,1), %edx
  movb %dl, (%edi)
  shrl $4, %ebx
  decl %edi
  loop .Lformat_pid

  movl $SYS_openat, %eax          # Open the private writable ext4 test directory.
  movl $AT_FDCWD, %ebx
  movl $.Ldata_directory, %ecx
  movl $O_DIRECTORY_CLOEXEC, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_open_directory
  movl %eax, .Ldirectory_fd

  movl $SYS_mknodat, %eax         # mknodat(dirfd, name, S_IFIFO|0600, 0)
  movl .Ldirectory_fd, %ebx
  movl $.Lnode_name, %ecx
  movl $S_IFIFO_0600, %edx
  xorl %esi, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_mknodat
  movl $1, .Lcreated

  movl $SYS_fchmodat, %eax        # Legacy fchmodat has exactly 3 arguments.
  movl .Ldirectory_fd, %ebx
  movl $.Lnode_name, %ecx
  movl $0640, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_fchmodat

  movl $SYS_openat, %eax          # Open both FIFO ends without blocking.
  movl .Ldirectory_fd, %ebx
  movl $.Lnode_name, %ecx
  movl $O_NONBLOCK_CLOEXEC, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_open_reader
  movl %eax, .Lread_fd
  movl $SYS_openat, %eax
  movl .Ldirectory_fd, %ebx
  movl $.Lnode_name, %ecx
  movl $O_WRONLY_NONBLOCK_CLOEXEC, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_open_writer
  movl %eax, .Lwrite_fd

  # fstat64 reads the mode back through the x32 owned-structure adapter.
  movl $SYS_fstat64, %eax
  movl .Lread_fd, %ebx
  movl $.Lstat64, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_fstat_mode
  movl .Lstat64+16, %eax
  andl $S_IFMT, %eax
  cmpl $S_IFIFO, %eax
  jne .Lfail_fifo_type
  movl .Lstat64+16, %eax
  andl $0777, %eax
  cmpl $0640, %eax
  jne .Lfail_fifo_mode

  movl $SYS_getuid32, %eax
  int $0x80
  testl %eax, %eax
  js .Lfail_getuid
  movl %eax, .Luid
  movl $SYS_getgid32, %eax
  int $0x80
  testl %eax, %eax
  js .Lfail_getgid
  movl %eax, .Lgid

  movl $SYS_fchownat, %eax        # Same current uid/gid; flags is argument five.
  movl .Ldirectory_fd, %ebx
  movl $.Lnode_name, %ecx
  movl .Luid, %edx
  movl .Lgid, %esi
  xorl %edi, %edi
  int $0x80
  testl %eax, %eax
  js .Lfail_fchownat

  movl $SYS_fstat64, %eax
  movl .Lread_fd, %ebx
  movl $.Lstat64, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_fstat_owner
  movl .Lstat64+24, %eax
  cmpl .Luid, %eax
  jne .Lfail_uid
  movl .Lstat64+28, %eax
  cmpl .Lgid, %eax
  jne .Lfail_gid

  movl $SYS_write, %eax
  movl .Lwrite_fd, %ebx
  movl $.Lpayload, %ecx
  movl $4, %edx
  int $0x80
  cmpl $4, %eax
  jne .Lfail_fifo_write
  movl $SYS_read, %eax
  movl .Lread_fd, %ebx
  movl $.Lreadback, %ecx
  movl $4, %edx
  int $0x80
  cmpl $4, %eax
  jne .Lfail_fifo_read
  cmpl $0x6f666966, .Lreadback   # "fifo"
  jne .Lfail_fifo_contents

  movl $SYS_close, %eax
  movl .Lread_fd, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_close_reader
  movl $-1, .Lread_fd
  movl $SYS_close, %eax
  movl .Lwrite_fd, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_close_writer
  movl $-1, .Lwrite_fd
  movl $SYS_unlinkat, %eax
  movl .Ldirectory_fd, %ebx
  movl $.Lnode_name, %ecx
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_unlink
  movl $0, .Lcreated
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

.Lfail_pid:              movl $31, %ebx; jmp .Lfailure
.Lfail_open_directory:   movl $32, %ebx; jmp .Lfailure
.Lfail_mknodat:          movl $33, %ebx; jmp .Lfailure
.Lfail_fchmodat:         movl $34, %ebx; jmp .Lfailure
.Lfail_open_reader:      movl $35, %ebx; jmp .Lfailure
.Lfail_open_writer:      movl $36, %ebx; jmp .Lfailure
.Lfail_fstat_mode:       movl $37, %ebx; jmp .Lfailure
.Lfail_fifo_type:        movl $38, %ebx; jmp .Lfailure
.Lfail_fifo_mode:        movl $39, %ebx; jmp .Lfailure
.Lfail_getuid:           movl $40, %ebx; jmp .Lfailure
.Lfail_getgid:           movl $41, %ebx; jmp .Lfailure
.Lfail_fchownat:         movl $42, %ebx; jmp .Lfailure
.Lfail_fstat_owner:      movl $43, %ebx; jmp .Lfailure
.Lfail_uid:              movl $44, %ebx; jmp .Lfailure
.Lfail_gid:              movl $45, %ebx; jmp .Lfailure
.Lfail_fifo_write:       movl $46, %ebx; jmp .Lfailure
.Lfail_fifo_read:        movl $47, %ebx; jmp .Lfailure
.Lfail_fifo_contents:    movl $48, %ebx; jmp .Lfailure
.Lfail_close_reader:     movl $49, %ebx; jmp .Lfailure
.Lfail_close_writer:     movl $50, %ebx; jmp .Lfailure
.Lfail_unlink:           movl $51, %ebx; jmp .Lfailure
.Lfail_close_directory:  movl $52, %ebx; jmp .Lfailure
.Lfail_marker:           movl $53, %ebx
.Lfailure:
  movl %ebx, .Lexit_code
  movl .Lread_fd, %ebx
  cmpl $-1, %ebx
  je .Lcleanup_writer
  movl $SYS_close, %eax
  int $0x80
.Lcleanup_writer:
  movl .Lwrite_fd, %ebx
  cmpl $-1, %ebx
  je .Lcleanup_node
  movl $SYS_close, %eax
  int $0x80
.Lcleanup_node:
  cmpl $0, .Lcreated
  je .Lcleanup_directory
  movl .Ldirectory_fd, %ebx
  cmpl $-1, %ebx
  je .Lcleanup_directory
  movl $SYS_unlinkat, %eax
  movl $.Lnode_name, %ecx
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
