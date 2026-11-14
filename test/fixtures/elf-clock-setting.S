# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-clock-setting.S -o /tmp/elf-clock-setting
# The default mode only issues invalid or read-only clock operations. Pass
# "set" only inside an isolated Linux/Wasm VM to exercise and restore changes.
.section .text
.global _start
.type _start,@function
_start:
  mov (%rsp), %rax
  cmp $2, %rax
  jb .Lsafe
  mov 16(%rsp), %rsi
  lea set_mode(%rip), %rdi
  mov $4, %ecx
  repe cmpsb
  je .Lset_mode
  jmp .Lsafe

.Lsafe:
  # Read the realtime clock without changing it.
  mov $228, %eax                 # __NR_clock_gettime
  xor %edi, %edi                 # CLOCK_REALTIME
  lea before_ts(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_clock_read
  mov before_ts+8(%rip), %rax
  test %rax, %rax
  js fail_clock_read
  cmp $1000000000, %rax
  jae fail_clock_read

  # Invalid clock ID wins over the bad pointer.
  mov $227, %eax                 # __NR_clock_settime
  mov $0x7fffffff, %edi
  mov $-1, %rsi
  syscall
  cmp $-22, %rax
  jne fail_invalid_clock

  # CLOCK_MONOTONIC is valid but cannot be set.
  mov $227, %eax
  mov $1, %edi                   # CLOCK_MONOTONIC
  lea valid_ts(%rip), %rsi
  syscall
  cmp $-22, %rax
  jne fail_monotonic

  # A malformed realtime value is rejected before permission checks.
  mov $227, %eax
  xor %edi, %edi
  lea invalid_ts(%rip), %rsi
  syscall
  cmp $-22, %rax
  jne fail_invalid_timespec

  # settimeofday validates tv_usec before reading tz or checking permission.
  mov $164, %eax                 # __NR_settimeofday
  lea invalid_tv(%rip), %rdi
  lea invalid_tz(%rip), %rsi
  syscall
  cmp $-22, %rax
  jne fail_invalid_timeval

  # With no timeval, an out-of-range timezone returns EPERM without
  # CAP_SYS_TIME or EINVAL after the permission check; neither changes time.
  mov $164, %eax
  xor %edi, %edi
  lea invalid_tz(%rip), %rsi
  syscall
  cmp $-1, %rax
  je .Lsafe_null
  cmp $-22, %rax
  jne fail_invalid_timezone
.Lsafe_null:
  # Both null pointers are left for the kernel to interpret. This is either a
  # no-op success for a privileged caller or EPERM for an unprivileged one.
  mov $164, %eax
  xor %edi, %edi
  xor %esi, %esi
  syscall
  test %rax, %rax
  jz .Lsafe_verify
  cmp $-1, %rax
  jne fail_null_timeofday
.Lsafe_verify:
  mov $96, %eax                  # __NR_gettimeofday
  lea after_tv(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_clock_read
  mov after_tv+8(%rip), %rax
  test %rax, %rax
  js fail_clock_read
  cmp $1000000, %rax
  jae fail_clock_read

  mov $safe_message_end-safe_message, %edx
  lea safe_message(%rip), %rsi
  jmp .Lsuccess

.Lset_mode:
  # Save, adjust, verify and restore CLOCK_REALTIME.
  mov $228, %eax
  xor %edi, %edi
  lea old_ts(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_set_clock_read
  mov old_ts(%rip), %rax
  add $60, %rax
  jc fail_set_clock_range
  mov %rax, target_ts(%rip)
  mov old_ts+8(%rip), %rax
  mov %rax, target_ts+8(%rip)

  mov $227, %eax
  xor %edi, %edi
  lea target_ts(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_set_clock
  movl $1, clock_changed(%rip)

  mov $228, %eax
  xor %edi, %edi
  lea after_ts(%rip), %rsi
  syscall
  test %rax, %rax
  js .Lrecover_clock_read
  mov after_ts(%rip), %rax
  cmp target_ts(%rip), %rax
  jb .Lrecover_clock_verify

  mov $227, %eax
  xor %edi, %edi
  lea old_ts(%rip), %rsi
  syscall
  test %rax, %rax
  js .Lrecover_clock_restore
  movl $0, clock_changed(%rip)

  # Exercise settimeofday as a separate successful path, then restore it.
  mov $96, %eax
  lea old_tv(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_set_timeofday_read
  mov old_tv(%rip), %rax
  add $60, %rax
  jc fail_set_timeofday_range
  mov %rax, target_tv(%rip)
  mov old_tv+8(%rip), %rax
  mov %rax, target_tv+8(%rip)

  mov $164, %eax
  lea target_tv(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_set_timeofday
  movl $1, timeofday_changed(%rip)

  mov $96, %eax
  lea after_tv(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js .Lrecover_timeofday_read
  mov after_tv(%rip), %rax
  cmp target_tv(%rip), %rax
  jb .Lrecover_timeofday_verify

  mov $164, %eax
  lea old_tv(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js .Lrecover_timeofday_restore
  movl $0, timeofday_changed(%rip)

  mov $set_message_end-set_message, %edx
  lea set_message(%rip), %rsi
  jmp .Lsuccess

.Lrecover_clock_read:       mov $51, %r12d; jmp .Lrecover
.Lrecover_clock_verify:    mov $52, %r12d; jmp .Lrecover
.Lrecover_clock_restore:   mov $53, %r12d; jmp .Lrecover
.Lrecover_timeofday_read:  mov $54, %r12d; jmp .Lrecover
.Lrecover_timeofday_verify: mov $55, %r12d; jmp .Lrecover
.Lrecover_timeofday_restore: mov $56, %r12d; jmp .Lrecover
.Lrecover:
  # Restore whichever clock changes were already applied before reporting.
  cmpl $0, timeofday_changed(%rip)
  je .Lrecover_realtime
  mov $164, %eax
  lea old_tv(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js .Lrestore_failed
  movl $0, timeofday_changed(%rip)
.Lrecover_realtime:
  cmpl $0, clock_changed(%rip)
  je .Lfail_code
  mov $227, %eax
  xor %edi, %edi
  lea old_ts(%rip), %rsi
  syscall
  test %rax, %rax
  js .Lrestore_failed
  movl $0, clock_changed(%rip)
  jmp .Lfail_code
.Lrestore_failed:
  mov $90, %r12d
.Lfail_code:
  mov %r12d, %edi
  jmp .Lfail

.Lsuccess:
  mov $1, %eax
  mov $1, %edi
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

fail_clock_read:             mov $21, %edi; jmp .Lfail
fail_invalid_clock:          mov $22, %edi; jmp .Lfail
fail_monotonic:              mov $23, %edi; jmp .Lfail
fail_invalid_timespec:       mov $24, %edi; jmp .Lfail
fail_invalid_timeval:        mov $25, %edi; jmp .Lfail
fail_invalid_timezone:       mov $26, %edi; jmp .Lfail
fail_null_timeofday:         mov $27, %edi; jmp .Lfail
fail_set_clock_read:         mov $31, %edi; jmp .Lfail
fail_set_clock_range:        mov $32, %edi; jmp .Lfail
fail_set_clock:              mov $33, %edi; jmp .Lfail
fail_set_timeofday_read:     mov $34, %edi; jmp .Lfail
fail_set_timeofday_range:    mov $35, %edi; jmp .Lfail
fail_set_timeofday:          mov $36, %edi; jmp .Lfail
.Lfail:
  mov %edi, %r12d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r12d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
set_mode:
  .asciz "set"
safe_message:
  .ascii "CLOCK_SETTING_SAFE_OK\n"
safe_message_end:
set_message:
  .ascii "CLOCK_SETTING_SET_OK\n"
set_message_end:
failure_message:
  .ascii "CLOCK_SETTING_FAIL\n"
failure_message_end:

.section .data
.align 8
invalid_ts:        .quad 0, 1000000000
valid_ts:          .quad 1, 0
invalid_tv:        .quad 0, 1000000
invalid_tz:        .long 901, 0

.section .bss
.align 8
before_ts:         .skip 16
after_ts:          .skip 16
old_ts:            .skip 16
target_ts:         .skip 16
old_tv:            .skip 16
target_tv:         .skip 16
after_tv:          .skip 16
clock_changed:     .long 0
timeofday_changed: .long 0
