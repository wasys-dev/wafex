// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-access-paths.S \
//   -o /tmp/elf-access-paths && /tmp/elf-access-paths

.equ SYS_write, 1
.equ SYS_access, 21
.equ SYS_faccessat, 269
.equ SYS_faccessat2, 439
.equ AT_FDCWD, -100
.equ EFAULT, 14
.equ EINVAL, 22
.equ F_OK, 0

.section .rodata
.Lself_exe:
  .asciz "/proc/self/exe"
.Lsuccess:
  .ascii "ACCESS_PATH_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  // All three calls resolve through the current executable path and exercise
  // the FileManager access policy with a guest pathname.
  mov $SYS_access, %eax
  lea .Lself_exe(%rip), %rdi
  mov $F_OK, %esi
  syscall
  test %rax, %rax
  jne .Lfail_access

  mov $SYS_faccessat, %eax
  mov $AT_FDCWD, %edi
  lea .Lself_exe(%rip), %rsi
  mov $F_OK, %edx
  syscall
  test %rax, %rax
  jne .Lfail_faccessat

  mov $SYS_faccessat2, %eax
  mov $AT_FDCWD, %edi
  lea .Lself_exe(%rip), %rsi
  mov $F_OK, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_faccessat2

  // Invalid access mode and flags retain the host Linux errno behavior.
  mov $SYS_access, %eax
  lea .Lself_exe(%rip), %rdi
  mov $8, %esi
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_mode

  mov $SYS_faccessat2, %eax
  mov $AT_FDCWD, %edi
  lea .Lself_exe(%rip), %rsi
  mov $F_OK, %edx
  mov $0x80000000, %r10d
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_flags

  // This pointer is beyond the guest linear-memory range, unlike address 1,
  // whose mapping status can vary during early VMA integration.
  mov $SYS_access, %eax
  movabs $0xfffffffffffff000, %rdi
  xor %esi, %esi
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_path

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

.Lfail_access:     mov $1, %edi; jmp .Lexit_fail
.Lfail_faccessat:  mov $2, %edi; jmp .Lexit_fail
.Lfail_faccessat2: mov $3, %edi; jmp .Lexit_fail
.Lfail_mode:       mov $4, %edi; jmp .Lexit_fail
.Lfail_flags:      mov $5, %edi; jmp .Lexit_fail
.Lfail_bad_path:   mov $6, %edi; jmp .Lexit_fail
.Lfail_write:      mov $7, %edi
.Lexit_fail:
  mov $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
