// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-uname.S -o /tmp/elf-uname
.global _start
.type _start,@function

.section .bss
.balign 16
uts_buffer:
  .zero 512

.section .rodata
pass_token:
  .ascii "UNAME_COPY_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // uname must copy a complete utsname into guest memory and report success.
  lea uts_buffer(%rip), %rdi
  mov $63, %eax
  syscall
  test %rax, %rax
  jne .Lfail_uname

  lea uts_buffer(%rip), %rbx
  cmpl $0x756e694c, 0(%rbx)       // "Linux"
  jne .Lfail_sysname
  cmpl $0x5f363878, 260(%rbx)    // "x86_"
  jne .Lfail_machine
  cmpw $0x3436, 264(%rbx)        // "64"
  jne .Lfail_machine
  cmpb $0, 266(%rbx)
  jne .Lfail_machine

  // An unmapped guest pointer must return -EFAULT rather than trap natively.
  mov $1, %edi
  mov $63, %eax
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_pointer

  mov $1, %eax
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %eax
  jne .Lfail_write

  mov $60, %eax
  mov $7, %edi
  syscall

.Lfail_uname:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_sysname:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_machine:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_bad_pointer:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $5, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
