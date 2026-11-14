// SPDX-License-Identifier: MIT
// Build and run on x86-64:
// clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-resource-queries.S \
//   -o /tmp/elf-resource-queries && /tmp/elf-resource-queries

.equ SYS_write, 1
.equ SYS_getrusage, 98
.equ SYS_getrlimit, 97
.equ SYS_prlimit64, 302
.equ SYS_exit, 60
.equ RLIMIT_NOFILE, 7
.equ RUSAGE_SELF, 0
.equ EFAULT, 14

.section .rodata
.Lsuccess:
  .ascii "RESOURCE_QUERY_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  # Read the current nofile limit with the legacy x86-64 getrlimit syscall.
  mov $SYS_getrlimit, %eax
  mov $RLIMIT_NOFILE, %edi
  lea .Lgetrlimit(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_getrlimit
  mov .Lgetrlimit(%rip), %rax
  cmp .Lgetrlimit+8(%rip), %rax
  ja .Lfail_invalid_limits

  # prlimit64 query-only uses pid 0 and a null new_limit pointer.
  mov $SYS_prlimit64, %eax
  xor %edi, %edi
  mov $RLIMIT_NOFILE, %esi
  xor %edx, %edx
  lea .Lprlimit(%rip), %r10
  syscall
  test %rax, %rax
  jne .Lfail_prlimit
  mov .Lgetrlimit(%rip), %rax
  cmp .Lprlimit(%rip), %rax
  jne .Lfail_prlimit_values
  mov .Lgetrlimit+8(%rip), %rax
  cmp .Lprlimit+8(%rip), %rax
  jne .Lfail_prlimit_values

  # Query self usage; verify timeval fields are normalized and nonnegative.
  mov $SYS_getrusage, %eax
  mov $RUSAGE_SELF, %edi
  lea .Lrusage(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_getrusage
  cmpq $0, .Lrusage+0(%rip)
  jl .Lfail_rusage_time
  cmpq $1000000, .Lrusage+8(%rip)
  jae .Lfail_rusage_time
  cmpq $0, .Lrusage+16(%rip)
  jl .Lfail_rusage_time
  cmpq $1000000, .Lrusage+24(%rip)
  jae .Lfail_rusage_time

  # All three output operations must report EFAULT for an unmapped address.
  mov $SYS_getrlimit, %eax
  mov $RLIMIT_NOFILE, %edi
  movabs $0xfffffffffffff000, %rsi
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_getrlimit

  mov $SYS_prlimit64, %eax
  xor %edi, %edi
  mov $RLIMIT_NOFILE, %esi
  xor %edx, %edx
  movabs $0xfffffffffffff000, %r10
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_prlimit

  mov $SYS_getrusage, %eax
  mov $RUSAGE_SELF, %edi
  movabs $0xfffffffffffff000, %rsi
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_getrusage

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

.Lfail_getrlimit:       mov $1, %edi; jmp .Lexit_fail
.Lfail_invalid_limits:  mov $2, %edi; jmp .Lexit_fail
.Lfail_prlimit:         mov $3, %edi; jmp .Lexit_fail
.Lfail_prlimit_values:  mov $4, %edi; jmp .Lexit_fail
.Lfail_getrusage:       mov $5, %edi; jmp .Lexit_fail
.Lfail_rusage_time:     mov $6, %edi; jmp .Lexit_fail
.Lfail_bad_getrlimit:   mov $8, %edi; jmp .Lexit_fail
.Lfail_bad_prlimit:     mov $9, %edi; jmp .Lexit_fail
.Lfail_bad_getrusage:   mov $10, %edi; jmp .Lexit_fail
.Lfail_write:           mov $11, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .bss
.balign 16
.Lgetrlimit:
  .zero 16
.Lprlimit:
  .zero 16
.Lrusage:
  .zero 144

.section .note.GNU-stack,"",@progbits
