// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-resource.S -o /tmp/elf-i386-resource
// Run only inside the isolated FEX VM.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_setrlimit, 75
.equ SYS_getrlimit, 76
.equ SYS_getrusage, 77
.equ SYS_ugetrlimit, 191
.equ RLIMIT_NOFILE, 7
.equ RUSAGE_SELF, 0

.section .rodata
.Lsuccess:
  .ascii "I386_RESOURCE_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .text
.globl _start
.type _start,@function
_start:
  # getrlimit is the old signed-32 ABI; ugetrlimit is the modern compat ABI.
  mov $SYS_getrlimit, %eax
  mov $RLIMIT_NOFILE, %ebx
  lea old_limit, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_getrlimit

  mov $SYS_ugetrlimit, %eax
  mov $RLIMIT_NOFILE, %ebx
  lea modern_limit, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_ugetrlimit

  # old_getrlimit saturates at 0x7fffffff, while ugetrlimit saturates at
  # 0xffffffff. Verify both current and maximum values.
  mov modern_limit, %eax
  cmp $0x7fffffff, %eax
  ja .Lcheck_old_cur_clamped
  cmp old_limit, %eax
  jne .Lfail_old_cur
  jmp .Lcheck_old_max
.Lcheck_old_cur_clamped:
  cmpl $0x7fffffff, old_limit
  jne .Lfail_old_cur
.Lcheck_old_max:
  mov modern_limit+4, %eax
  cmp $0x7fffffff, %eax
  ja .Lcheck_old_max_clamped
  cmp old_limit+4, %eax
  jne .Lfail_old_max
  jmp .Llimits_checked
.Lcheck_old_max_clamped:
  cmpl $0x7fffffff, old_limit+4
  jne .Lfail_old_max
.Llimits_checked:

  # Invalid resource is checked before getrlimit copyout, while setrlimit
  # copies its input before resource validation.
  mov $SYS_getrlimit, %eax
  mov $-1, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-22, %eax
  jne .Lfail_getrlimit_order

  mov $SYS_ugetrlimit, %eax
  mov $-1, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-22, %eax
  jne .Lfail_ugetrlimit_order

  mov $SYS_setrlimit, %eax
  mov $-1, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-14, %eax
  jne .Lfail_setrlimit_order

  # Exercise a reversible soft-limit update only when the x32 hard limit is
  # exactly representable; the hard limit is never raised or changed.
  cmpl $-1, modern_limit+4
  je .Lskip_setrlimit
  movl $0, new_limit
  mov modern_limit+4, %eax
  mov %eax, new_limit+4
  mov $SYS_setrlimit, %eax
  mov $RLIMIT_NOFILE, %ebx
  lea new_limit, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_setrlimit

  mov $SYS_ugetrlimit, %eax
  mov $RLIMIT_NOFILE, %ebx
  lea after_limit, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_setrlimit_query
  cmpl $0, after_limit
  jne .Lfail_setrlimit_query
  mov after_limit+4, %eax
  cmp modern_limit+4, %eax
  jne .Lfail_setrlimit_query

  # Restore the original soft limit before continuing. The hard limit remains
  # the exact original guest value in both calls.
  mov modern_limit, %eax
  mov %eax, new_limit
  mov modern_limit+4, %eax
  mov %eax, new_limit+4
  mov $SYS_setrlimit, %eax
  mov $RLIMIT_NOFILE, %ebx
  lea new_limit, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_restore_rlimit
.Lskip_setrlimit:

  # getrusage emits the fixed 72-byte compat record with two timeval32 values
  # followed by fourteen signed 32-bit counters.
  mov $SYS_getrusage, %eax
  mov $RUSAGE_SELF, %ebx
  lea usage, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_getrusage
  cmpl $0, usage+4
  jl .Lfail_timeval
  cmpl $999999, usage+4
  ja .Lfail_timeval
  cmpl $0, usage+12
  jl .Lfail_timeval
  cmpl $999999, usage+12
  ja .Lfail_timeval

  # Invalid who wins over an invalid output pointer in the compat syscall.
  mov $SYS_getrusage, %eax
  mov $3, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-22, %eax
  jne .Lfail_getrusage_order

  mov $SYS_getrusage, %eax
  mov $RUSAGE_SELF, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-14, %eax
  jne .Lfail_getrusage_bad_pointer

  mov $SYS_write, %eax
  mov $1, %ebx
  lea .Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail_write

  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80

.Lfail_getrlimit:
  mov $1, %ebx
  jmp .Lexit_failure
.Lfail_ugetrlimit:
  mov $2, %ebx
  jmp .Lexit_failure
.Lfail_old_cur:
  mov $3, %ebx
  jmp .Lexit_failure
.Lfail_old_max:
  mov $4, %ebx
  jmp .Lexit_failure
.Lfail_getrlimit_order:
  mov $5, %ebx
  jmp .Lexit_failure
.Lfail_ugetrlimit_order:
  mov $6, %ebx
  jmp .Lexit_failure
.Lfail_setrlimit_order:
  mov $7, %ebx
  jmp .Lexit_failure
.Lfail_setrlimit:
  mov $8, %ebx
  jmp .Lexit_failure
.Lfail_setrlimit_query:
  mov $9, %ebx
  jmp .Lexit_failure
.Lfail_restore_rlimit:
  mov $10, %ebx
  jmp .Lexit_failure
.Lfail_getrusage:
  mov $11, %ebx
  jmp .Lexit_failure
.Lfail_timeval:
  mov $12, %ebx
  jmp .Lexit_failure
.Lfail_getrusage_order:
  mov $13, %ebx
  jmp .Lexit_failure
.Lfail_getrusage_bad_pointer:
  mov $14, %ebx
  jmp .Lexit_failure
.Lfail_write:
  mov $15, %ebx
.Lexit_failure:
  mov $SYS_exit, %eax
  int $0x80

.section .bss
.balign 4
old_limit:
  .zero 8
modern_limit:
  .zero 8
new_limit:
  .zero 8
after_limit:
  .zero 8
usage:
  .zero 72
