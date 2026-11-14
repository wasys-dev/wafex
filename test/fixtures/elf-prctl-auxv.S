// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-prctl-auxv.S \
//   -o /tmp/elf-prctl-auxv

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_open, 2
.equ SYS_close, 3
.equ SYS_prctl, 157
.equ SYS_exit, 60
.equ PR_GET_AUXV, 0x41555856
.equ EFAULT, 14
.equ EINVAL, 22

.section .rodata
.Lauxv_path:
  .asciz "/proc/self/auxv"
.Lsuccess:
  .ascii "PR_GET_AUXV_COPY_OK\n"
.Lsuccess_end:
.Lunsupported:
  .ascii "PR_GET_AUXV_UNSUPPORTED\n"
.Lunsupported_end:

.section .bss
.balign 16
.Lproc_auxv:
  .skip 4096
.Lprctl_auxv:
  .skip 4096
.Lshort_auxv:
  .skip 16

.section .text
.global _start
.type _start,@function
_start:
  // Compare the full PR_GET_AUXV result with the same process's procfs auxv.
  mov $SYS_open, %eax
  lea .Lauxv_path(%rip), %rdi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %r12d

  mov $SYS_read, %eax
  mov %r12d, %edi
  lea .Lproc_auxv(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  jle .Lfail_read
  mov %rax, %r13

  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_prctl, %eax
  mov $PR_GET_AUXV, %edi
  lea .Lprctl_auxv(%rip), %rsi
  mov $4096, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  cmp $-EINVAL, %rax
  je .Lhost_unsupported
  cmp %r13, %rax
  jb .Lfail_full_size
  mov %rax, %r14

  // Linux PR_GET_AUXV may report the padded saved_auxv array length, while
  // procfs stops after AT_NULL. The procfs bytes must be an exact prefix and
  // any remaining saved_auxv bytes must be zero.
  cld
  lea .Lproc_auxv(%rip), %rsi
  lea .Lprctl_auxv(%rip), %rdi
  mov %r13, %rcx
  repe cmpsb
  jne .Lfail_full_bytes
  xor %eax, %eax
  lea .Lprctl_auxv(%rip), %rdi
  add %r13, %rdi
  mov %r14, %rcx
  sub %r13, %rcx
  repe scasb
  jne .Lfail_full_bytes

  // A shorter buffer still reports the complete auxv size and copies exactly
  // the requested prefix.
  mov $SYS_prctl, %eax
  mov $PR_GET_AUXV, %edi
  lea .Lshort_auxv(%rip), %rsi
  mov $16, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  cmp %r14, %rax
  jne .Lfail_short_size
  cld
  lea .Lproc_auxv(%rip), %rsi
  lea .Lshort_auxv(%rip), %rdi
  mov $16, %ecx
  repe cmpsb
  jne .Lfail_short_bytes

  // A zero-byte request must not inspect its invalid destination.
  mov $SYS_prctl, %eax
  mov $PR_GET_AUXV, %edi
  movabs $-1, %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  cmp %r14, %rax
  jne .Lfail_zero_size

  // The fourth and fifth prctl arguments are reserved and must stay zero.
  mov $SYS_prctl, %eax
  mov $PR_GET_AUXV, %edi
  lea .Lshort_auxv(%rip), %rsi
  xor %edx, %edx
  mov $1, %r10d
  xor %r8d, %r8d
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_arg4

  mov $SYS_prctl, %eax
  mov $PR_GET_AUXV, %edi
  lea .Lshort_auxv(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  mov $1, %r8d
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_arg5

  // A nonempty copy to an out-of-range guest address must report EFAULT.
  mov $SYS_prctl, %eax
  mov $PR_GET_AUXV, %edi
  movabs $0xfffffffffffff000, %rsi
  mov $16, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_target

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

.Lhost_unsupported:
  // Some older host kernels do not implement this prctl yet. This is a
  // development-host limitation, not a passing adapter result.
  mov $SYS_write, %eax
  mov $2, %edi
  lea .Lunsupported(%rip), %rsi
  mov $(.Lunsupported_end-.Lunsupported), %edx
  syscall
  mov $SYS_exit, %eax
  mov $77, %edi
  syscall
  ud2

.Lfail_open:        mov $1, %edi; jmp .Lexit_fail
.Lfail_read:        mov $2, %edi; jmp .Lexit_fail
.Lfail_close:       mov $3, %edi; jmp .Lexit_fail
.Lfail_full_size:   mov $4, %edi; jmp .Lexit_fail
.Lfail_full_bytes:  mov $5, %edi; jmp .Lexit_fail
.Lfail_short_size:  mov $6, %edi; jmp .Lexit_fail
.Lfail_short_bytes: mov $7, %edi; jmp .Lexit_fail
.Lfail_zero_size:   mov $8, %edi; jmp .Lexit_fail
.Lfail_arg4:        mov $9, %edi; jmp .Lexit_fail
.Lfail_arg5:        mov $10, %edi; jmp .Lexit_fail
.Lfail_bad_target:  mov $11, %edi; jmp .Lexit_fail
.Lfail_write:       mov $12, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
