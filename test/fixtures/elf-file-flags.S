// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-file-flags.S -o /tmp/elf-file-flags
// Run only under the private Linux launcher with --data-ext4. The fixture
// mutates flags only on its own file in the disposable ext4 data disk.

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
.equ FS_IOC_GETFLAGS, 0x80086601
.equ FS_IOC_SETFLAGS, 0x40086602
.equ FS_IOC_GETVERSION, 0x80087601
.equ FS_NOATIME_FL, 0x00000080
.equ EFAULT, 14
.equ EBADF, 9

.section .rodata
.Lpath:
  .asciz "/mnt/data/fex-file-flags-probe"
.Lsuccess:
  .ascii "FILE_FLAGS_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  mov $-1, %r12                    # FD
  xor %r14d, %r14d                 # original flags
  xor %r15d, %r15d                 # original flags captured

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  mov $(O_RDWR|O_CREAT|O_TRUNC|O_CLOEXEC), %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %rax, %r12

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFLAGS, %esi
  lea .Lflags_original(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_getflags
  mov .Lflags_original(%rip), %r14d
  movl $1, %r15d

  # A second read checks the ext4 inode generation is returned as a stable
  # 32-bit value through the command whose _IOC size encodes sizeof(long).
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETVERSION, %esi
  lea .Lversion_first(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_getversion_first
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETVERSION, %esi
  lea .Lversion_second(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_getversion_second
  mov .Lversion_first(%rip), %eax
  cmp %eax, .Lversion_second(%rip)
  jne .Lfail_version_changed

  mov %r14d, %eax
  xor $FS_NOATIME_FL, %eax
  mov %eax, .Lflags_desired(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFLAGS, %esi
  lea .Lflags_desired(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_setflags

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFLAGS, %esi
  lea .Lflags_observed(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_getflags_changed
  mov .Lflags_desired(%rip), %eax
  and $FS_NOATIME_FL, %eax
  mov .Lflags_observed(%rip), %ecx
  and $FS_NOATIME_FL, %ecx
  cmp %eax, %ecx
  jne .Lfail_flag_not_changed

  # Preserve the kernel's FD-before-user-copy ordering and the guest output
  # boundary for both input and output pointer requests.
  mov $SYS_ioctl, %eax
  mov $-1, %edi
  mov $FS_IOC_SETFLAGS, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EBADF, %rax
  jne .Lfail_bad_fd_order

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFLAGS, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_set_pointer

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFLAGS, %esi
  movabs $-1, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_get_pointer

  # Restore the exact original value before the fixture removes its file.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFLAGS, %esi
  lea .Lflags_original(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_restore
  xor %r15d, %r15d

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_GETFLAGS, %esi
  lea .Lflags_observed(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_getflags_restored
  mov .Lflags_original(%rip), %eax
  cmp %eax, .Lflags_observed(%rip)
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

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write
  xor %edi, %edi
  jmp .Lexit

.Lfail_open:                 mov $1, %ebx; jmp .Lcleanup
.Lfail_getflags:             mov $2, %ebx; jmp .Lcleanup
.Lfail_getversion_first:     mov $3, %ebx; jmp .Lcleanup
.Lfail_getversion_second:    mov $4, %ebx; jmp .Lcleanup
.Lfail_version_changed:      mov $5, %ebx; jmp .Lcleanup
.Lfail_setflags:             mov $6, %ebx; jmp .Lcleanup
.Lfail_getflags_changed:     mov $7, %ebx; jmp .Lcleanup
.Lfail_flag_not_changed:     mov $8, %ebx; jmp .Lcleanup
.Lfail_bad_fd_order:         mov $9, %ebx; jmp .Lcleanup
.Lfail_bad_set_pointer:      mov $10, %ebx; jmp .Lcleanup
.Lfail_bad_get_pointer:      mov $11, %ebx; jmp .Lcleanup
.Lfail_restore:              mov $12, %ebx; jmp .Lcleanup
.Lfail_getflags_restored:    mov $13, %ebx; jmp .Lcleanup
.Lfail_not_restored:         mov $14, %ebx; jmp .Lcleanup
.Lfail_close:                mov $15, %ebx; jmp .Lcleanup
.Lfail_unlink:               mov $16, %ebx; jmp .Lcleanup
.Lfail_write:                mov $17, %ebx
.Lcleanup:
  test %r15d, %r15d
  jz .Lcleanup_close
  cmp $-1, %r12
  je .Lcleanup_close
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FS_IOC_SETFLAGS, %esi
  lea .Lflags_original(%rip), %rdx
  syscall
.Lcleanup_close:
  cmp $-1, %r12
  je .Lcleanup_unlink
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
.Lcleanup_unlink:
  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
  mov %ebx, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.section .bss
.balign 4
.Lflags_original: .zero 4
.Lflags_desired:  .zero 4
.Lflags_observed: .zero 4
.Lversion_first:  .zero 4
.Lversion_second: .zero 4
