// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-file-block-info.S -o /tmp/elf-file-block-info
// Run only under the private Linux launcher with --data-ext4.

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_ioctl, 16
.equ SYS_fsync, 74
.equ SYS_openat, 257
.equ SYS_unlink, 87
.equ SYS_exit, 60
.equ AT_FDCWD, -100
.equ O_RDWR, 2
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ FIBMAP, 0x00000001
.equ FIGETBSZ, 0x00000002
.equ EINVAL, 22
.equ EFAULT, 14
.equ EBADF, 9
.equ PAYLOAD_SIZE, 4096

.section .rodata
.Lpath:
  .asciz "/mnt/data/fex-file-block-info-probe"
.Lpayload:
  .fill PAYLOAD_SIZE, 1, 0x5A
.Lsuccess:
  .ascii "FILE_BLOCK_INFO_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  mov $-1, %r12                    # FD
  xor %r13d, %r13d                 # file-created flag

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  mov $(O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC), %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %rax, %r12
  movl $1, %r13d

  # Allocate a real ext4 data block before asking FIBMAP to translate it.
  mov $SYS_write, %eax
  mov %r12d, %edi
  lea .Lpayload(%rip), %rsi
  mov $PAYLOAD_SIZE, %edx
  syscall
  cmp $PAYLOAD_SIZE, %rax
  jne .Lfail_write
  mov $SYS_fsync, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  js .Lfail_fsync

  movl $0xDEADBEEF, .Lblock_size(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FIGETBSZ, %esi
  lea .Lblock_size(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_figetbsz
  mov .Lblock_size(%rip), %eax
  test %eax, %eax
  jle .Lfail_block_size
  lea -1(%rax), %ecx
  test %eax, %ecx
  jne .Lfail_block_size

  # FIBMAP takes and returns one signed 32-bit logical/physical block index.
  movl $0, .Lblock_index(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FIBMAP, %esi
  lea .Lblock_index(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_fibmap
  cmpl $0, .Lblock_index(%rip)
  jle .Lfail_fibmap_output

  # A negative index is rejected before the kernel writes an output value.
  movl $-1, .Lblock_index(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FIBMAP, %esi
  lea .Lblock_index(%rip), %rdx
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_negative_index
  cmpl $-1, .Lblock_index(%rip)
  jne .Lfail_negative_copyback

  # The fd check precedes either ioctl's user-pointer access.
  mov $SYS_ioctl, %eax
  mov $-1, %edi
  mov $FIBMAP, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EBADF, %rax
  jne .Lfail_fibmap_bad_fd
  mov $SYS_ioctl, %eax
  mov $-1, %edi
  mov $FIGETBSZ, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EBADF, %rax
  jne .Lfail_figetbsz_bad_fd

  # With a valid descriptor, guest pointer faults follow the kernel checks.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FIBMAP, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_fibmap_bad_pointer
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FIGETBSZ, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_figetbsz_bad_pointer

  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  mov $-1, %r12
  test %rax, %rax
  js .Lfail_close
  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
  test %rax, %rax
  js .Lfail_unlink
  xor %r13d, %r13d

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_stdout
  xor %edi, %edi
  jmp .Lexit

.Lfail_open:                 mov $1, %ebx; jmp .Lcleanup
.Lfail_write:                mov $2, %ebx; jmp .Lcleanup
.Lfail_fsync:                mov $3, %ebx; jmp .Lcleanup
.Lfail_figetbsz:             mov $4, %ebx; jmp .Lcleanup
.Lfail_block_size:           mov $5, %ebx; jmp .Lcleanup
.Lfail_fibmap:               mov $6, %ebx; jmp .Lcleanup
.Lfail_fibmap_output:        mov $7, %ebx; jmp .Lcleanup
.Lfail_negative_index:       mov $8, %ebx; jmp .Lcleanup
.Lfail_negative_copyback:    mov $9, %ebx; jmp .Lcleanup
.Lfail_fibmap_bad_fd:        mov $10, %ebx; jmp .Lcleanup
.Lfail_figetbsz_bad_fd:      mov $11, %ebx; jmp .Lcleanup
.Lfail_fibmap_bad_pointer:   mov $12, %ebx; jmp .Lcleanup
.Lfail_figetbsz_bad_pointer: mov $13, %ebx; jmp .Lcleanup
.Lfail_close:                mov $14, %ebx; jmp .Lcleanup
.Lfail_unlink:               mov $15, %ebx; jmp .Lcleanup
.Lfail_stdout:               mov $16, %ebx
.Lcleanup:
  cmp $-1, %r12
  je .Lcleanup_unlink
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
.Lcleanup_unlink:
  test %r13d, %r13d
  jz .Lexit_fail
  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
.Lexit_fail:
  mov %ebx, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.section .bss
.balign 4
.Lblock_index: .long 0
.Lblock_size:  .long 0
