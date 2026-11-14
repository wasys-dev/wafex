// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-legacy-mount.S -o /tmp/elf-legacy-mount
.global _start
.type _start,@function

.section .data
.balign 4
directory_created:
  .long 0
mount_created:
  .long 0

.section .rodata
mount_directory:
  .asciz "/tmp/fex-legacy-mount-test"
missing_directory:
  .asciz "/tmp/fex-legacy-mount-definitely-missing"
mount_source:
  .asciz "tmpfs"
filesystem_type:
  .asciz "tmpfs"
mount_options:
  .asciz "size=64k"
success_token:
  .ascii "LEGACY_MOUNT_OK\n"
.set success_token_len, .-success_token

.section .text
_start:
  cld

  // Create a private mountpoint in the test rootfs.
  mov $83, %eax                  // __NR_mkdir
  lea mount_directory(%rip), %rdi
  mov $0700, %esi
  syscall
  test %rax, %rax
  jne .Lfail_mkdir
  movl $1, directory_created(%rip)

  // umount2 validates flags before reading the target pointer.
  mov $166, %eax                 // __NR_umount2
  movabs $-1, %rdi
  mov $0x40000000, %esi
  syscall
  cmp $-22, %rax                 // -EINVAL
  jne .Lfail_umount_order

  // chroot copies/looks up its path before checking capability.
  mov $161, %eax                 // __NR_chroot
  movabs $-1, %rdi
  syscall
  cmp $-14, %rax                 // -EFAULT
  jne .Lfail_chroot_fault

  // pivot_root resolves new_root before looking at put_old.
  mov $155, %eax                 // __NR_pivot_root
  lea missing_directory(%rip), %rdi
  movabs $-1, %rsi
  syscall
  cmp $-2, %rax                  // -ENOENT wins over bad put_old
  jne .Lfail_pivot_newroot_order

  mov $155, %eax
  lea mount_directory(%rip), %rdi
  movabs $-1, %rsi
  syscall
  cmp $-14, %rax                 // new_root exists; now put_old faults
  jne .Lfail_pivot_putold_fault

  // mount copies opaque data before resolving its target path.
  mov $165, %eax                 // __NR_mount
  lea mount_source(%rip), %rdi
  lea missing_directory(%rip), %rsi
  lea filesystem_type(%rip), %rdx
  xor %r10d, %r10d
  movabs $-1, %r8
  syscall
  cmp $-14, %rax                 // -EFAULT from copy_mount_options
  jne .Lfail_mount_data_order

  // Real mount/unmount acceptance runs only in the isolated VM.
  mov $165, %eax
  lea mount_source(%rip), %rdi
  lea mount_directory(%rip), %rsi
  lea filesystem_type(%rip), %rdx
  mov $6, %r10d                  // MS_NOSUID | MS_NODEV
  lea mount_options(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_mount
  movl $1, mount_created(%rip)

  mov $166, %eax
  lea mount_directory(%rip), %rdi
  mov $2, %esi                   // MNT_DETACH
  syscall
  test %rax, %rax
  jne .Lfail_umount
  movl $0, mount_created(%rip)

  mov $84, %eax                  // __NR_rmdir
  lea mount_directory(%rip), %rdi
  syscall
  test %rax, %rax
  jne .Lfail_rmdir
  movl $0, directory_created(%rip)

  mov $1, %eax                   // __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  syscall
  cmp $success_token_len, %rax
  jne .Lfail_write

  mov $60, %eax                  // __NR_exit
  mov $7, %edi
  syscall

.Lfail_mkdir:
  mov $1, %ebx
  jmp .Lcleanup
.Lfail_umount_order:
  mov $2, %ebx
  jmp .Lcleanup
.Lfail_chroot_fault:
  mov $3, %ebx
  jmp .Lcleanup
.Lfail_pivot_newroot_order:
  mov $4, %ebx
  jmp .Lcleanup
.Lfail_pivot_putold_fault:
  mov $5, %ebx
  jmp .Lcleanup
.Lfail_mount_data_order:
  mov $6, %ebx
  jmp .Lcleanup
.Lfail_mount:
  mov $7, %ebx
  jmp .Lcleanup
.Lfail_umount:
  mov $8, %ebx
  jmp .Lcleanup
.Lfail_rmdir:
  mov $9, %ebx
  jmp .Lcleanup
.Lfail_write:
  mov $10, %ebx
.Lcleanup:
  cmpl $0, mount_created(%rip)
  je .Lcleanup_directory
  mov $166, %eax
  lea mount_directory(%rip), %rdi
  mov $2, %esi
  syscall
.Lcleanup_directory:
  cmpl $0, directory_created(%rip)
  je .Lexit_failure
  mov $84, %eax
  lea mount_directory(%rip), %rdi
  syscall
.Lexit_failure:
  mov %ebx, %edi
  mov $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
