# SPDX-License-Identifier: MIT
# Build with:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-rootfs-raw-mutations.S \
#   -o /tmp/elf-rootfs-raw-mutations
#
# Run only under FEX with a nonempty RootFS and host cwd '/'. Stage a regular
# RootFS file at /tmp/fex-raw-attr-target (mode 0644, uid/gid different from
# the guest process) and RootFS FIFOs at
# /tmp/fex-raw-mknodat-target and /tmp/fex-raw-mknod-target. Keep those three
# host paths absent before the run. The fixture creates the host attr file by
# its relative pathname, then opens the absolute pathname to retain the
# RootFS sentinel FD. It checks that absolute fchmodat/fchownat/fchmodat2
# changed the host file only. Absolute mknodat must create a host FIFO despite
# the RootFS collision; mknod must use FileManager's RootFS attempt and host
# fallback. Host-created files are removed before exit; RootFS sentinels stay.

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_fstat, 5
.equ SYS_getuid, 102
.equ SYS_getgid, 104
.equ SYS_mknod, 133
.equ SYS_exit, 60
.equ SYS_openat, 257
.equ SYS_mknodat, 259
.equ SYS_fchownat, 260
.equ SYS_unlinkat, 263
.equ SYS_fchmodat, 268
.equ SYS_fchmodat2, 452
.equ AT_FDCWD, -100
.equ O_CREAT_EXCL_RDWR, 0xC2
.equ O_RDONLY_CLOEXEC_NONBLOCK, 0x80800
.equ S_IFIFO_0600, 0x1180
.equ S_IFMT, 0xF000
.equ S_IFREG, 0x8000
.equ S_IFIFO, 0x1000

.section .rodata
.Lattr_relative:
  .asciz "tmp/fex-raw-attr-target"
.Lattr_absolute:
  .asciz "/tmp/fex-raw-attr-target"
.Lmknodat_relative:
  .asciz "tmp/fex-raw-mknodat-target"
.Lmknodat_absolute:
  .asciz "/tmp/fex-raw-mknodat-target"
.Lmknod_relative:
  .asciz "tmp/fex-raw-mknod-target"
.Lmknod_absolute:
  .asciz "/tmp/fex-raw-mknod-target"
.Lsuccess:
  .ascii "ROOTFS_RAW_MUTATIONS_OK\n"
.Lsuccess_end:

.section .bss
.balign 8
.Lhost_stat:
  .zero 144
.Lrootfs_stat:
  .zero 144
.Lhost_fd:
  .zero 4
.Lrootfs_fd:
  .zero 4
.Lfifo_fd:
  .zero 4
.Luid:
  .zero 4
.Lgid:
  .zero 4
.Lrootfs_mode:
  .zero 4
.Lrootfs_uid:
  .zero 4
.Lrootfs_gid:
  .zero 4

.section .text
.global _start
.type _start,@function
_start:
  mov $SYS_getuid, %eax
  syscall
  test %rax, %rax
  js .Lfail_identity
  mov %eax, .Luid(%rip)
  mov $SYS_getgid, %eax
  syscall
  test %rax, %rax
  js .Lfail_identity
  mov %eax, .Lgid(%rip)

  # Host cwd is '/', so this relative open creates the native host file.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lattr_relative(%rip), %rsi
  mov $O_CREAT_EXCL_RDWR, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_host_create
  mov %eax, .Lhost_fd(%rip)

  # The absolute open is FileManager-mediated and therefore obtains the
  # distinct RootFS sentinel for comparison.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lattr_absolute(%rip), %rsi
  mov $0x80000, %edx              # O_CLOEXEC
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_rootfs_open
  mov %eax, .Lrootfs_fd(%rip)
  mov $SYS_fstat, %eax
  mov .Lrootfs_fd(%rip), %edi
  lea .Lrootfs_stat(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_rootfs_stat
  mov .Lrootfs_stat+24(%rip), %eax
  and $S_IFMT, %eax
  cmp $S_IFREG, %eax
  jne .Lfail_rootfs_type
  mov .Lrootfs_stat+24(%rip), %eax
  and $0777, %eax
  cmp $0644, %eax
  jne .Lfail_rootfs_mode
  mov %eax, .Lrootfs_mode(%rip)
  mov .Lrootfs_stat+28(%rip), %eax
  cmp .Luid(%rip), %eax
  je .Lfail_rootfs_identity
  mov %eax, .Lrootfs_uid(%rip)
  mov .Lrootfs_stat+32(%rip), %eax
  cmp .Lgid(%rip), %eax
  je .Lfail_rootfs_identity
  mov %eax, .Lrootfs_gid(%rip)

  # Raw pathname syscalls must change the host relative-file object.
  mov $SYS_fchmodat, %eax
  mov $AT_FDCWD, %edi
  lea .Lattr_absolute(%rip), %rsi
  mov $0640, %edx
  syscall
  test %rax, %rax
  jne .Lfail_fchmodat

  mov $SYS_fchownat, %eax
  mov $AT_FDCWD, %edi
  lea .Lattr_absolute(%rip), %rsi
  mov .Luid(%rip), %edx
  mov .Lgid(%rip), %r10d
  xor %r8d, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_fchownat

  mov $SYS_fchmodat2, %eax
  mov $AT_FDCWD, %edi
  lea .Lattr_absolute(%rip), %rsi
  mov $0602, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_fchmodat2

  mov $SYS_fstat, %eax
  mov .Lhost_fd(%rip), %edi
  lea .Lhost_stat(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_host_stat
  mov .Lhost_stat+24(%rip), %eax
  and $0777, %eax
  cmp $0602, %eax
  jne .Lfail_host_mode
  mov .Lhost_stat+28(%rip), %eax
  cmp .Luid(%rip), %eax
  jne .Lfail_host_uid
  mov .Lhost_stat+32(%rip), %eax
  cmp .Lgid(%rip), %eax
  jne .Lfail_host_gid

  # The RootFS sentinel must remain untouched by all three raw operations.
  mov $SYS_fstat, %eax
  mov .Lrootfs_fd(%rip), %edi
  lea .Lrootfs_stat(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_rootfs_stat
  mov .Lrootfs_stat+24(%rip), %eax
  and $0777, %eax
  cmp .Lrootfs_mode(%rip), %eax
  jne .Lfail_rootfs_changed
  mov .Lrootfs_stat+28(%rip), %eax
  cmp .Lrootfs_uid(%rip), %eax
  jne .Lfail_rootfs_changed
  mov .Lrootfs_stat+32(%rip), %eax
  cmp .Lrootfs_gid(%rip), %eax
  jne .Lfail_rootfs_changed

  # mknodat is raw: create a host FIFO even though RootFS has that pathname.
  mov $SYS_mknodat, %eax
  mov $AT_FDCWD, %edi
  lea .Lmknodat_absolute(%rip), %rsi
  mov $S_IFIFO_0600, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_mknodat
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lmknodat_relative(%rip), %rsi
  mov $O_RDONLY_CLOEXEC_NONBLOCK, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_mknodat_host
  mov %eax, .Lfifo_fd(%rip)
  mov $SYS_fstat, %eax
  mov .Lfifo_fd(%rip), %edi
  lea .Lhost_stat(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_mknodat_host
  mov .Lhost_stat+24(%rip), %eax
  and $S_IFMT, %eax
  cmp $S_IFIFO, %eax
  jne .Lfail_mknodat_host
  mov $SYS_close, %eax
  mov .Lfifo_fd(%rip), %edi
  syscall

  # mknod follows FileManager.Mknod: try RootFS, then its native fallback.
  mov $SYS_mknod, %eax
  lea .Lmknod_absolute(%rip), %rdi
  mov $S_IFIFO_0600, %esi
  xor %edx, %edx                 # Linux new_encode_dev(0, 0)
  syscall
  test %rax, %rax
  jne .Lfail_mknod
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lmknod_relative(%rip), %rsi
  mov $O_RDONLY_CLOEXEC_NONBLOCK, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_mknod_host
  mov %eax, .Lfifo_fd(%rip)
  mov $SYS_fstat, %eax
  mov .Lfifo_fd(%rip), %edi
  lea .Lhost_stat(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_mknod_host
  mov .Lhost_stat+24(%rip), %eax
  and $S_IFMT, %eax
  cmp $S_IFIFO, %eax
  jne .Lfail_mknod_host
  mov $SYS_close, %eax
  mov .Lfifo_fd(%rip), %edi
  syscall

  mov $SYS_close, %eax
  mov .Lrootfs_fd(%rip), %edi
  syscall
  mov $SYS_close, %eax
  mov .Lhost_fd(%rip), %edi
  syscall
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lattr_relative(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_cleanup
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lmknodat_relative(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_cleanup
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lmknod_relative(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_cleanup

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_identity:         mov $1, %edi; jmp .Lexit_failure
.Lfail_host_create:      mov $2, %edi; jmp .Lexit_failure
.Lfail_rootfs_open:      mov $3, %edi; jmp .Lexit_failure
.Lfail_rootfs_stat:      mov $4, %edi; jmp .Lexit_failure
.Lfail_rootfs_type:      mov $5, %edi; jmp .Lexit_failure
.Lfail_rootfs_mode:      mov $6, %edi; jmp .Lexit_failure
.Lfail_rootfs_identity:  mov $20, %edi; jmp .Lexit_failure
.Lfail_fchmodat:         mov $7, %edi; jmp .Lexit_failure
.Lfail_fchownat:         mov $8, %edi; jmp .Lexit_failure
.Lfail_fchmodat2:        mov $9, %edi; jmp .Lexit_failure
.Lfail_host_stat:        mov $10, %edi; jmp .Lexit_failure
.Lfail_host_mode:        mov $11, %edi; jmp .Lexit_failure
.Lfail_host_uid:         mov $12, %edi; jmp .Lexit_failure
.Lfail_host_gid:         mov $13, %edi; jmp .Lexit_failure
.Lfail_rootfs_changed:   mov $14, %edi; jmp .Lexit_failure
.Lfail_mknodat:          mov $15, %edi; jmp .Lexit_failure
.Lfail_mknodat_host:     mov $16, %edi; jmp .Lexit_failure
.Lfail_mknod:            mov $17, %edi; jmp .Lexit_failure
.Lfail_mknod_host:       mov $18, %edi; jmp .Lexit_failure
.Lfail_write:            mov $19, %edi
.Lfail_cleanup:          mov $21, %edi
.Lexit_failure:
  mov $SYS_exit, %eax
  syscall
  ud2
