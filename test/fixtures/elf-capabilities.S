// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-capabilities.S -o /tmp/elf-capabilities
.global _start
.type _start,@function

.section .data
.balign 8
header_v1:
  .long 0x19980330
  .long 0
header_v2:
  .long 0x20071026
  .long 0
header_v3:
  .long 0x20080522
  .long 0
header_unknown_get_query:
  .long 0x12345678
  .long -1
header_unknown_get_data:
  .long 0x87654321
  .long -1
header_negative_pid:
  .long 0x20080522
  .long -1
header_unknown_set:
  .long 0xabcdef01
  .long -1
header_bad_data_pid:
  .long 0x20080522
  .long 0
caps_v1:
  .fill 24, 1, 0xa5
caps_v2:
  .fill 24, 1, 0xa5
caps_v3:
  .fill 24, 1, 0xa5

.section .rodata
pass_token:
  .ascii "LINUX_CAPABILITIES_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // Bad header faults before any data handling.
  movabs $-1, %rdi
  xor %esi, %esi
  mov $125, %eax               // __NR_capget
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_header

  // Querying with NULL data returns success for a known version without
  // reading header.pid.
  lea header_v3(%rip), %rdi
  xor %esi, %esi
  mov $125, %eax
  syscall
  test %rax, %rax
  jne .Lfail_null_query

  // Exercise all three supported versions. Version 1 copies one 12-byte
  // data record; the trailing bytes must remain untouched.
  lea header_v1(%rip), %rdi
  lea caps_v1(%rip), %rsi
  mov $125, %eax
  syscall
  test %rax, %rax
  jne .Lfail_v1
  cmpb $0xa5, caps_v1+12(%rip)
  jne .Lfail_v1_size
  cmpb $0xa5, caps_v1+23(%rip)
  jne .Lfail_v1_size

  lea header_v2(%rip), %rdi
  lea caps_v2(%rip), %rsi
  mov $125, %eax
  syscall
  test %rax, %rax
  jne .Lfail_v2

  lea header_v3(%rip), %rdi
  lea caps_v3(%rip), %rsi
  mov $125, %eax
  syscall
  test %rax, %rax
  jne .Lfail_v3

  // Unknown capget version with NULL data updates version and returns 0.
  lea header_unknown_get_query(%rip), %rdi
  xor %esi, %esi
  mov $125, %eax
  syscall
  test %rax, %rax
  jne .Lfail_unknown_query
  cmpl $0x20080522, header_unknown_get_query(%rip)
  jne .Lfail_version_update

  // For a non-NULL data pointer, the same version update is followed by
  // -EINVAL without touching the data pointer.
  lea header_unknown_get_data(%rip), %rdi
  movabs $-1, %rsi
  mov $125, %eax
  syscall
  cmp $-22, %rax
  jne .Lfail_unknown_get
  cmpl $0x20080522, header_unknown_get_data(%rip)
  jne .Lfail_version_update

  // capget rejects a negative PID before touching its output data pointer.
  lea header_negative_pid(%rip), %rdi
  movabs $-1, %rsi
  mov $125, %eax
  syscall
  cmp $-22, %rax
  jne .Lfail_negative_pid

  // A valid current-process query reports a bad output pointer as EFAULT.
  lea header_v3(%rip), %rdi
  movabs $-1, %rsi
  mov $125, %eax
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_output

  // Unknown capset version updates the guest header before returning EINVAL,
  // without consulting the invalid data pointer.
  lea header_unknown_set(%rip), %rdi
  movabs $-1, %rsi
  mov $126, %eax               // __NR_capset
  syscall
  cmp $-22, %rax
  jne .Lfail_unknown_set
  cmpl $0x20080522, header_unknown_set(%rip)
  jne .Lfail_version_update

  // A non-current PID is rejected before the invalid data pointer is read.
  mov $39, %eax                // __NR_getpid
  syscall
  add $1, %eax
  mov %eax, header_bad_data_pid+4(%rip)
  lea header_bad_data_pid(%rip), %rdi
  movabs $-1, %rsi
  mov $126, %eax
  syscall
  cmp $-1, %rax                // -EPERM
  jne .Lfail_pid_permission

  // With PID 0 (self), data is copied in after header validation.
  movl $0, header_v3+4(%rip)
  lea header_v3(%rip), %rdi
  movabs $-1, %rsi
  mov $126, %eax
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_input

  // Setting the exact current v3 capabilities returned above is a no-op.
  lea header_v3(%rip), %rdi
  lea caps_v3(%rip), %rsi
  mov $126, %eax
  syscall
  test %rax, %rax
  jne .Lfail_capset

  mov $1, %eax
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %rax
  jne .Lfail_write

  mov $60, %eax
  mov $7, %edi
  syscall

.Lfail_bad_header:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_null_query:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_v1:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_v1_size:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_v2:
  mov $5, %edi
  jmp .Lexit_failure
.Lfail_v3:
  mov $6, %edi
  jmp .Lexit_failure
.Lfail_unknown_query:
  mov $7, %edi
  jmp .Lexit_failure
.Lfail_unknown_get:
  mov $8, %edi
  jmp .Lexit_failure
.Lfail_version_update:
  mov $9, %edi
  jmp .Lexit_failure
.Lfail_negative_pid:
  mov $10, %edi
  jmp .Lexit_failure
.Lfail_bad_output:
  mov $11, %edi
  jmp .Lexit_failure
.Lfail_unknown_set:
  mov $12, %edi
  jmp .Lexit_failure
.Lfail_pid_permission:
  mov $13, %edi
  jmp .Lexit_failure
.Lfail_bad_input:
  mov $14, %edi
  jmp .Lexit_failure
.Lfail_capset:
  mov $15, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $16, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
