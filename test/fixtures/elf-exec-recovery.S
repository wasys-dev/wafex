# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-exec-recovery.S \
#   -o /tmp/elf-exec-recovery && /tmp/elf-exec-recovery

.equ SYS_write, 1
.equ SYS_execve, 59
.equ SYS_exit, 60
.equ ENOENT, 2
.equ EFAULT, 14

.section .rodata
.LmissingPath:
  .asciz "/__fex_exec_snapshot_missing_4f13a9"
.LselfPath:
  .asciz "/proc/self/exe"
.Larg0:
  .asciz "missing"
.Larg1:
  .asciz "snapshot"
.Lenv0:
  .asciz "FEX_EXEC_SNAPSHOT=1"
.Lsuccess:
  .ascii "EXEC_RECOVERY_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  sub $48, %rsp
  lea .Larg0(%rip), %rax
  mov %rax, 0(%rsp)
  lea .Larg1(%rip), %rax
  mov %rax, 8(%rsp)
  movq $0, 16(%rsp)
  lea .Lenv0(%rip), %rax
  mov %rax, 24(%rsp)
  movq $0, 32(%rsp)

  # A valid guest snapshot for a nonexistent path must return ENOENT and
  # leave the caller able to continue.
  mov $SYS_execve, %eax
  lea .LmissingPath(%rip), %rdi
  mov %rsp, %rsi
  lea 24(%rsp), %rdx
  syscall
  cmp $-ENOENT, %rax
  jne .Lfail_missing

  # A NULL pathname is EFAULT even though argv/envp are valid.
  mov $SYS_execve, %eax
  xor %edi, %edi
  mov %rsp, %rsi
  lea 24(%rsp), %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_null_path

  # A bad argv pointer is rejected while snapshotting, before ExecveHandler.
  mov $SYS_execve, %eax
  lea .LselfPath(%rip), %rdi
  movabs $0xfffffffffffff000, %rsi
  lea 24(%rsp), %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_argv

  # A bad envp pointer must behave the same way.
  mov $SYS_execve, %eax
  lea .LselfPath(%rip), %rdi
  mov %rsp, %rsi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_envp

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write

  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_missing:   mov $1, %edi; jmp .Lexit_fail
.Lfail_null_path: mov $2, %edi; jmp .Lexit_fail
.Lfail_bad_argv:  mov $3, %edi; jmp .Lexit_fail
.Lfail_bad_envp:  mov $4, %edi; jmp .Lexit_fail
.Lfail_write:     mov $5, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
