# SPDX-License-Identifier: MIT
# Exercises capget/capset using the i386 syscall ABI and 32-bit guest pointers.
# Build with: clang-18 -m32 -nostdlib -static -Wl,-m,elf_i386 -Wl,-e,_start \
#   test/fixtures/elf-x32-capabilities.S -o /tmp/elf-x32-capabilities

.section .text
.global _start
.type _start,@function
_start:
  # A bad 32-bit header address must be treated as a guest pointer and fault.
  mov $184, %eax                    # i386 __NR_capget
  mov $-1, %ebx
  xor %ecx, %ecx
  int $0x80
  cmp $-14, %eax                    # EFAULT
  jne fail_bad_header

  # A known version with NULL data succeeds without reading header.pid.
  movl $-1, header_v3+4
  mov $184, %eax
  mov $header_v3, %ebx
  xor %ecx, %ecx
  int $0x80
  test %eax, %eax
  jne fail_null_query

  # Version 3 uses two 12-byte records; the adjacent canary stays intact.
  movl $0, header_v3+4
  mov $184, %eax
  mov $header_v3, %ebx
  mov $caps_v3, %ecx
  int $0x80
  test %eax, %eax
  jne fail_v3
  cmpl $0xa5a5a5a5, caps_v3+24
  jne fail_v3_width

  # Unknown capget version with NULL data updates the version and succeeds.
  mov $184, %eax
  mov $header_unknown_get_query, %ebx
  xor %ecx, %ecx
  int $0x80
  test %eax, %eax
  jne fail_unknown_query
  cmpl $0x20080522, header_unknown_get_query
  jne fail_version_update

  # For non-NULL data, version update precedes EINVAL and no bad data access.
  mov $184, %eax
  mov $header_unknown_get_data, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-22, %eax                    # EINVAL
  jne fail_unknown_get
  cmpl $0x20080522, header_unknown_get_data
  jne fail_version_update

  # Negative PID is rejected before accessing the invalid capability output.
  mov $184, %eax
  mov $header_negative_pid, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-22, %eax
  jne fail_negative_pid

  # A valid self query reaches copyout and rejects an invalid guest pointer.
  mov $184, %eax
  mov $header_v3, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-14, %eax
  jne fail_bad_output

  # Unknown capset version updates the guest header before EINVAL.
  mov $185, %eax                    # i386 __NR_capset
  mov $header_unknown_set, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-22, %eax
  jne fail_unknown_set
  cmpl $0x20080522, header_unknown_set
  jne fail_version_update

  # A non-current PID is rejected before reading its invalid data pointer.
  mov $20, %eax                     # i386 __NR_getpid
  int $0x80
  inc %eax
  mov %eax, header_bad_pid+4
  mov $185, %eax
  mov $header_bad_pid, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-1, %eax                     # EPERM
  jne fail_pid_permission

  # For PID 0, capset copies the data after validating the header.
  mov $185, %eax
  mov $header_v3, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-14, %eax
  jne fail_bad_input

  # Setting the exact current capability values returned above is a no-op.
  mov $185, %eax
  mov $header_v3, %ebx
  mov $caps_v3, %ecx
  int $0x80
  test %eax, %eax
  jne fail_capset

  mov $4, %eax                      # write success token
  mov $1, %ebx
  mov $success_token, %ecx
  mov $(success_token_end-success_token), %edx
  int $0x80
  cmp $(success_token_end-success_token), %eax
  jne fail_token
  mov $1, %eax                      # exit(7)
  mov $7, %ebx
  int $0x80

fail_bad_header:       mov $31, %ebx; jmp fail
fail_null_query:       mov $32, %ebx; jmp fail
fail_v3:               mov $33, %ebx; jmp fail
fail_v3_width:         mov $34, %ebx; jmp fail
fail_unknown_query:    mov $35, %ebx; jmp fail
fail_unknown_get:      mov $36, %ebx; jmp fail
fail_version_update:   mov $37, %ebx; jmp fail
fail_negative_pid:     mov $38, %ebx; jmp fail
fail_bad_output:       mov $39, %ebx; jmp fail
fail_unknown_set:      mov $40, %ebx; jmp fail
fail_pid_permission:   mov $41, %ebx; jmp fail
fail_bad_input:        mov $42, %ebx; jmp fail
fail_capset:           mov $43, %ebx; jmp fail
fail_token:            mov $44, %ebx
fail:
  mov $1, %eax
  int $0x80
.size _start, .-_start

.section .rodata
success_token:
  .ascii "X32_CAPABILITIES_OK\n"
success_token_end:

.section .data
.balign 4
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
header_bad_pid:
  .long 0x20080522
  .long 0
caps_v3:
  .fill 28, 1, 0xa5

.section .note.GNU-stack,"",@progbits
