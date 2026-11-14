# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-identity.S -o /tmp/elf-identity && /tmp/elf-identity
.section .text
.global _start
.type _start,@function
_start:
  # getresuid returns real/effective/saved IDs in this order.
  mov $118, %eax                 # __NR_getresuid
  lea uid_values(%rip), %rdi
  lea uid_values+4(%rip), %rsi
  lea uid_values+8(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_uid_success

  mov $102, %eax                 # __NR_getuid
  syscall
  cmp uid_values(%rip), %eax
  jne fail_uid_real
  mov $107, %eax                 # __NR_geteuid
  syscall
  cmp uid_values+4(%rip), %eax
  jne fail_uid_effective

  # Repeated reads establish the saved-ID result and check stability.
  mov $118, %eax
  lea uid_repeat(%rip), %rdi
  lea uid_repeat+4(%rip), %rsi
  lea uid_repeat+8(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_uid_repeat
  mov $3, %ecx
  lea uid_values(%rip), %rsi
  lea uid_repeat(%rip), %rdi
  cld
  repe cmpsl
  jne fail_uid_values

  # Aliased output pointers are written in ruid/euid/suid order.
  lea uid_alias(%rip), %rdi
  mov %rdi, %rsi
  mov %rdi, %rdx
  mov $118, %eax
  syscall
  test %rax, %rax
  js fail_uid_alias_call
  mov uid_alias(%rip), %eax
  cmp uid_values+8(%rip), %eax
  jne fail_uid_alias_value

  # A fault on the second pointer preserves the first write and prevents the
  # third write, just as the kernel's ordered put_user calls do.
  movl $0x1234abcd, uid_partial_second+4(%rip)
  mov $118, %eax
  lea uid_partial_second(%rip), %rdi
  mov $-1, %rsi                 # UINT64_MAX
  lea uid_partial_second+4(%rip), %rdx
  syscall
  cmp $-14, %rax                # -EFAULT
  jne fail_uid_second_fault
  mov uid_partial_second(%rip), %eax
  cmp uid_values(%rip), %eax
  jne fail_uid_second_first
  cmpl $0x1234abcd, uid_partial_second+4(%rip)
  jne fail_uid_second_third

  # A null output pointer is not treated as an optional result.
  movl $0x76543210, uid_partial_null+4(%rip)
  mov $118, %eax
  lea uid_partial_null(%rip), %rdi
  xor %esi, %esi
  lea uid_partial_null+4(%rip), %rdx
  syscall
  cmp $-14, %rax
  jne fail_uid_null
  mov uid_partial_null(%rip), %eax
  cmp uid_values(%rip), %eax
  jne fail_uid_null_first
  cmpl $0x76543210, uid_partial_null+4(%rip)
  jne fail_uid_null_third

  # getresgid has the same result ordering and alias behavior.
  mov $120, %eax                 # __NR_getresgid
  lea gid_values(%rip), %rdi
  lea gid_values+4(%rip), %rsi
  lea gid_values+8(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_gid_success
  mov $104, %eax                 # __NR_getgid
  syscall
  cmp gid_values(%rip), %eax
  jne fail_gid_real
  mov $108, %eax                 # __NR_getegid
  syscall
  cmp gid_values+4(%rip), %eax
  jne fail_gid_effective
  lea gid_alias(%rip), %rdi
  mov %rdi, %rsi
  mov %rdi, %rdx
  mov $120, %eax
  syscall
  test %rax, %rax
  js fail_gid_alias_call
  mov gid_alias(%rip), %eax
  cmp gid_values+8(%rip), %eax
  jne fail_gid_alias_value

  # A third-output fault retains the first two output writes.
  mov $120, %eax
  lea gid_partial(%rip), %rdi
  lea gid_partial+4(%rip), %rsi
  mov $-1, %rdx                 # UINT64_MAX
  syscall
  cmp $-14, %rax
  jne fail_gid_third_fault
  mov gid_partial(%rip), %eax
  cmp gid_values(%rip), %eax
  jne fail_gid_first_partial
  mov gid_partial+4(%rip), %eax
  cmp gid_values+4(%rip), %eax
  jne fail_gid_second_partial

  mov $1, %eax                  # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                 # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_uid_success:       mov $21, %edi; jmp .Lfail
fail_uid_real:          mov $22, %edi; jmp .Lfail
fail_uid_effective:     mov $23, %edi; jmp .Lfail
fail_uid_repeat:        mov $24, %edi; jmp .Lfail
fail_uid_values:        mov $25, %edi; jmp .Lfail
fail_uid_alias_call:    mov $26, %edi; jmp .Lfail
fail_uid_alias_value:   mov $27, %edi; jmp .Lfail
fail_uid_second_fault:  mov $28, %edi; jmp .Lfail
fail_uid_second_first:  mov $29, %edi; jmp .Lfail
fail_uid_second_third:  mov $30, %edi; jmp .Lfail
fail_uid_null:          mov $31, %edi; jmp .Lfail
fail_uid_null_first:    mov $32, %edi; jmp .Lfail
fail_uid_null_third:    mov $33, %edi; jmp .Lfail
fail_gid_success:       mov $34, %edi; jmp .Lfail
fail_gid_real:          mov $35, %edi; jmp .Lfail
fail_gid_effective:     mov $36, %edi; jmp .Lfail
fail_gid_alias_call:    mov $37, %edi; jmp .Lfail
fail_gid_alias_value:   mov $38, %edi; jmp .Lfail
fail_gid_third_fault:   mov $39, %edi; jmp .Lfail
fail_gid_first_partial: mov $40, %edi; jmp .Lfail
fail_gid_second_partial: mov $41, %edi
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
success_message:
  .ascii "IDENTITY_OK\n"
success_message_end:
failure_message:
  .ascii "IDENTITY_FAIL\n"
failure_message_end:

.section .bss
.align 8
uid_values:          .skip 12
uid_repeat:          .skip 12
uid_alias:           .skip 4
uid_partial_second:  .skip 8
uid_partial_null:    .skip 8
gid_values:          .skip 12
gid_alias:           .skip 4
gid_partial:         .skip 8
