// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-fslabel.S -o /tmp/elf-fslabel
// Run only under the private Linux launcher with --data-ext4. The filesystem
// label is restored before the fixture exits.

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_mmap, 9
.equ SYS_mprotect, 10
.equ SYS_munmap, 11
.equ SYS_ioctl, 16
.equ SYS_openat, 257
.equ SYS_unlink, 87
.equ SYS_exit, 60
.equ AT_FDCWD, -100
.equ O_RDWR, 2
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ PROT_NONE, 0
.equ PROT_READ_WRITE, 3
.equ MAP_PRIVATE_ANONYMOUS, 0x22
.equ FS_IOC_GETFSLABEL, 0x81009431
.equ FS_IOC_SETFSLABEL, 0x41009432
.equ FSLABEL_MAX, 256
.equ EXT4_LABEL_BYTES, 17
.equ EINVAL, 22
.equ EFAULT, 14
.equ EBADF, 9

.section .rodata
.Lpath:
  .asciz "/mnt/data/fex-fslabel-probe"
.Lnew_label:
  .ascii "FEX-WASM\0"
.Lsuccess:
  .ascii "FSLABEL_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  mov $-1, %r12                    # FD
  xor %r13d, %r13d                 # file-created flag
  xor %r14d, %r14d                 # two-page mapping base
  movl $0, .Loriginal_saved(%rip)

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

  # Put the 17-byte ext4 label output at the end of a guest page. The next
  # page is inaccessible, so a 256-byte copy would fail.
  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov $8192, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_PRIVATE_ANONYMOUS, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_mmap
  mov %rax, %r14

  mov $SYS_mprotect, %eax
  lea 4096(%r14), %rdi
  mov $4096, %esi
  mov $PROT_NONE, %edx
  syscall
  test %rax, %rax
  js .Lfail_mprotect
  lea (4096-EXT4_LABEL_BYTES)(%r14), %r15

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFSLABEL, %esi
  mov %r15, %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_boundary
  lea .Loriginal(%rip), %rdi
  mov %r15, %rsi
  mov $EXT4_LABEL_BYTES, %ecx
  cld
  rep movsb
  movl $1, .Loriginal_saved(%rip)

  # Verify GET writes exactly 17 bytes and leaves the caller's tail alone.
  lea .Lobserved(%rip), %rdi
  mov $0xA5, %al
  mov $FSLABEL_MAX, %ecx
  cld
  rep stosb
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFSLABEL, %esi
  lea .Lobserved(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_canary
  lea .Lobserved+EXT4_LABEL_BYTES(%rip), %rdi
  mov $0xA5, %al
  mov $(FSLABEL_MAX-EXT4_LABEL_BYTES), %ecx
  cld
  repe scasb
  jne .Lfail_get_tail

  # SET at the same page boundary proves the adapter reads only ext4's
  # 17-byte input structure. The following page remains inaccessible.
  mov %r15, %rdi
  xor %eax, %eax
  mov $EXT4_LABEL_BYTES, %ecx
  cld
  rep stosb
  mov %r15, %rdi
  lea .Lnew_label(%rip), %rsi
  mov $9, %ecx
  rep movsb
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFSLABEL, %esi
  mov %r15, %rdx
  syscall
  test %rax, %rax
  js .Lfail_set_boundary

  # The successful GET keeps its output canary too.
  lea .Lobserved(%rip), %rdi
  mov $0xA5, %al
  mov $FSLABEL_MAX, %ecx
  rep stosb
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFSLABEL, %esi
  lea .Lobserved(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_changed
  lea .Lnew_label(%rip), %rsi
  lea .Lobserved(%rip), %rdi
  mov $9, %ecx
  cld
  repe cmpsb
  jne .Lfail_label_mismatch
  lea .Lobserved+EXT4_LABEL_BYTES(%rip), %rdi
  mov $0xA5, %al
  mov $(FSLABEL_MAX-EXT4_LABEL_BYTES), %ecx
  cld
  repe scasb
  jne .Lfail_changed_tail

  # A non-NUL first 17 bytes is rejected by ext4 as EINVAL.
  mov %r15, %rdi
  mov $0x58, %al
  mov $EXT4_LABEL_BYTES, %ecx
  cld
  rep stosb
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFSLABEL, %esi
  mov %r15, %rdx
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_label_length

  # The fd error precedes the invalid pointer, then a valid fd reports EFAULT.
  mov $SYS_ioctl, %eax
  mov $-1, %edi
  mov $FS_IOC_SETFSLABEL, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EBADF, %rax
  jne .Lfail_bad_fd_order

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFSLABEL, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_input

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFSLABEL, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_output

  # Restore the filesystem's original label before testing the restored GET.
  mov %r15, %rdi
  lea .Loriginal(%rip), %rsi
  mov $EXT4_LABEL_BYTES, %ecx
  cld
  rep movsb
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFSLABEL, %esi
  mov %r15, %rdx
  syscall
  test %rax, %rax
  js .Lfail_restore

  lea .Lobserved(%rip), %rdi
  mov $0xA5, %al
  mov $FSLABEL_MAX, %ecx
  rep stosb
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFSLABEL, %esi
  lea .Lobserved(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_restored
  lea .Loriginal(%rip), %rsi
  lea .Lobserved(%rip), %rdi
  mov $EXT4_LABEL_BYTES, %ecx
  cld
  repe cmpsb
  jne .Lfail_not_restored
  lea .Lobserved+EXT4_LABEL_BYTES(%rip), %rdi
  mov $0xA5, %al
  mov $(FSLABEL_MAX-EXT4_LABEL_BYTES), %ecx
  cld
  repe scasb
  jne .Lfail_restored_tail
  movl $0, .Loriginal_saved(%rip)

  mov $SYS_munmap, %eax
  mov %r14, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  js .Lfail_munmap
  xor %r14d, %r14d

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
  jne .Lfail_write
  xor %edi, %edi
  jmp .Lexit

.Lfail_open:             mov $1, %ebx; jmp .Lcleanup
.Lfail_mmap:             mov $2, %ebx; jmp .Lcleanup
.Lfail_mprotect:         mov $3, %ebx; jmp .Lcleanup
.Lfail_get_boundary:     mov $4, %ebx; jmp .Lcleanup
.Lfail_get_canary:       mov $5, %ebx; jmp .Lcleanup
.Lfail_get_tail:         mov $6, %ebx; jmp .Lcleanup
.Lfail_set_boundary:     mov $7, %ebx; jmp .Lcleanup
.Lfail_get_changed:      mov $8, %ebx; jmp .Lcleanup
.Lfail_label_mismatch:   mov $9, %ebx; jmp .Lcleanup
.Lfail_changed_tail:     mov $10, %ebx; jmp .Lcleanup
.Lfail_label_length:     mov $11, %ebx; jmp .Lcleanup
.Lfail_bad_fd_order:     mov $12, %ebx; jmp .Lcleanup
.Lfail_bad_input:        mov $13, %ebx; jmp .Lcleanup
.Lfail_bad_output:       mov $14, %ebx; jmp .Lcleanup
.Lfail_restore:          mov $15, %ebx; jmp .Lcleanup
.Lfail_get_restored:     mov $16, %ebx; jmp .Lcleanup
.Lfail_not_restored:     mov $17, %ebx; jmp .Lcleanup
.Lfail_restored_tail:    mov $18, %ebx; jmp .Lcleanup
.Lfail_munmap:           mov $19, %ebx; jmp .Lcleanup
.Lfail_close:            mov $20, %ebx; jmp .Lcleanup
.Lfail_unlink:           mov $21, %ebx; jmp .Lcleanup
.Lfail_write:            mov $22, %ebx
.Lcleanup:
  cmpl $0, .Loriginal_saved(%rip)
  je .Lcleanup_mapping
  test %r14, %r14
  jz .Lcleanup_mapping
  cmp $-1, %r12
  je .Lcleanup_mapping
  mov %r15, %rdi
  lea .Loriginal(%rip), %rsi
  mov $EXT4_LABEL_BYTES, %ecx
  cld
  rep movsb
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFSLABEL, %esi
  mov %r15, %rdx
  syscall
.Lcleanup_mapping:
  test %r14, %r14
  jz .Lcleanup_close
  mov $SYS_munmap, %eax
  mov %r14, %rdi
  mov $8192, %esi
  syscall
.Lcleanup_close:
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
.balign 8
.Loriginal_saved: .long 0
.Loriginal:  .zero EXT4_LABEL_BYTES
.Lobserved:  .zero FSLABEL_MAX
