// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-fsxattr.S -o /tmp/elf-fsxattr
// Run only under the private Linux launcher with --data-ext4. This uses a
// disposable file on that ext4 image and restores its original xflags.

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_ioctl, 16
.equ SYS_openat, 257
.equ SYS_unlink, 87
.equ SYS_exit, 60
.equ AT_FDCWD, -100
.equ O_RDWR, 2
.equ O_CREAT, 0x40
.equ O_TRUNC, 0x200
.equ O_CLOEXEC, 0x80000
.equ FS_IOC_FSGETXATTR, 0x801C581F
.equ FS_IOC_FSSETXATTR, 0x401C5820
.equ FS_XFLAG_NODUMP, 0x00000080
.equ EFAULT, 14
.equ EBADF, 9

.section .rodata
.Lpath:
  .asciz "/mnt/data/fex-fsxattr-probe"
.Lsuccess:
  .ascii "FSXATTR_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  mov $-1, %r12                    # FD
  xor %r13d, %r13d                 # file created/opened by this fixture
  xor %r15d, %r15d                 # original fsxattr captured

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  mov $(O_RDWR|O_CREAT|O_TRUNC|O_CLOEXEC), %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %rax, %r12
  movl $1, %r13d

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_FSGETXATTR, %esi
  lea .Loriginal(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get
  movl $1, %r15d
  cmpq $0, .Loriginal+20(%rip)
  jne .Lfail_original_padding

  lea .Loriginal(%rip), %rsi
  lea .Ldesired(%rip), %rdi
  mov $28, %ecx
  cld
  rep movsb
  xorl $FS_XFLAG_NODUMP, .Ldesired(%rip)

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_FSSETXATTR, %esi
  lea .Ldesired(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_set

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_FSGETXATTR, %esi
  lea .Lobserved(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_changed
  mov .Ldesired(%rip), %eax
  and $FS_XFLAG_NODUMP, %eax
  mov .Lobserved(%rip), %ecx
  and $FS_XFLAG_NODUMP, %ecx
  cmp %eax, %ecx
  jne .Lfail_flag_not_changed
  cmpq $0, .Lobserved+20(%rip)
  jne .Lfail_output_padding

  # Failed input copy must still let the kernel perform FD checks first.
  mov $SYS_ioctl, %eax
  mov $-1, %edi
  mov $FS_IOC_FSSETXATTR, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EBADF, %rax
  jne .Lfail_bad_fd_order

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_FSSETXATTR, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_input

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_FSGETXATTR, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_output

  # Restore the initial fsxattr, then compare all 28 bytes including padding.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_FSSETXATTR, %esi
  lea .Loriginal(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_restore
  xor %r15d, %r15d

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_FSGETXATTR, %esi
  lea .Lobserved(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_get_restored
  lea .Loriginal(%rip), %rsi
  lea .Lobserved(%rip), %rdi
  mov $28, %ecx
  cld
  repe cmpsb
  jne .Lfail_not_restored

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

.Lfail_open:               mov $1, %ebx; jmp .Lcleanup
.Lfail_get:                mov $2, %ebx; jmp .Lcleanup
.Lfail_original_padding:   mov $3, %ebx; jmp .Lcleanup
.Lfail_set:                mov $4, %ebx; jmp .Lcleanup
.Lfail_get_changed:        mov $5, %ebx; jmp .Lcleanup
.Lfail_flag_not_changed:   mov $6, %ebx; jmp .Lcleanup
.Lfail_output_padding:     mov $7, %ebx; jmp .Lcleanup
.Lfail_bad_fd_order:       mov $8, %ebx; jmp .Lcleanup
.Lfail_bad_input:          mov $9, %ebx; jmp .Lcleanup
.Lfail_bad_output:         mov $10, %ebx; jmp .Lcleanup
.Lfail_restore:             mov $11, %ebx; jmp .Lcleanup
.Lfail_get_restored:       mov $12, %ebx; jmp .Lcleanup
.Lfail_not_restored:       mov $13, %ebx; jmp .Lcleanup
.Lfail_close:              mov $14, %ebx; jmp .Lcleanup
.Lfail_unlink:             mov $15, %ebx; jmp .Lcleanup
.Lfail_write:              mov $16, %ebx
.Lcleanup:
  test %r15d, %r15d
  jz .Lcleanup_close
  cmp $-1, %r12
  je .Lcleanup_close
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_FSSETXATTR, %esi
  lea .Loriginal(%rip), %rdx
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
.Loriginal: .zero 28
.Ldesired:  .zero 28
.Lobserved: .zero 28
