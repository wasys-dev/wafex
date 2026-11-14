// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-sysinfo.S -o /tmp/elf-i386-sysinfo
// Run only inside the isolated FEX VM.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_sysinfo, 116

.section .rodata
.Lsuccess:
  .ascii "I386_SYSINFO_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .text
.globl _start
.type _start,@function
_start:
  # x86 compat sysinfo is a 64-byte record with 32-bit memory values.
  mov $SYS_sysinfo, %eax
  lea info, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_sysinfo

  # Verify basic output without assuming the host's physical memory size.
  cmpl $0, info+16
  je .Lfail_totalram
  cmpl $0, info+52
  je .Lfail_mem_unit

  # Compat sysinfo zeroes the explicit pad and reserved tail.
  cmpw $0, info+42
  jne .Lfail_padding
  cmpl $0, info+56
  jne .Lfail_padding
  cmpl $0, info+60
  jne .Lfail_padding
  cmpl $0x13579bdf, guard
  jne .Lfail_guard

  # A numerically invalid x86 pointer must return EFAULT, not be dereferenced
  # as a host pointer by the Wasm syscall adapter.
  mov $SYS_sysinfo, %eax
  mov $-1, %ebx
  int $0x80
  cmp $-14, %eax
  jne .Lfail_bad_pointer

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

.Lfail_sysinfo:
  mov $1, %ebx
  jmp .Lexit_failure
.Lfail_totalram:
  mov $2, %ebx
  jmp .Lexit_failure
.Lfail_mem_unit:
  mov $3, %ebx
  jmp .Lexit_failure
.Lfail_padding:
  mov $4, %ebx
  jmp .Lexit_failure
.Lfail_guard:
  mov $5, %ebx
  jmp .Lexit_failure
.Lfail_bad_pointer:
  mov $6, %ebx
  jmp .Lexit_failure
.Lfail_write:
  mov $7, %ebx
.Lexit_failure:
  mov $SYS_exit, %eax
  int $0x80

.section .bss
.balign 4
info:
  .zero 64

.section .data
.balign 4
guard:
  .long 0x13579bdf
