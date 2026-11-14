# SPDX-License-Identifier: MIT
.global _start
.section .text
_start:
  # sysinfo(struct sysinfo *): x86-64 syscall 99.
  mov $99, %eax
  lea system_info(%rip), %rdi
  syscall
  test %rax, %rax
  jnz fail_sysinfo

  # x86-64 sysinfo wire offsets: totalram=32, procs=80, mem_unit=104.
  cmpq $0, system_info+32(%rip)
  je fail_sysinfo_fields
  cmpw $0, system_info+80(%rip)
  je fail_sysinfo_fields
  cmpl $0, system_info+104(%rip)
  je fail_sysinfo_fields

  # times(NULL) is allowed; compare its tick count with the next snapshot
  # using unsigned ordering so the fixture does not classify clock_t < 0 as
  # a generic error.
  mov $100, %eax
  xor %edi, %edi
  syscall
  mov %rax, %r12

  # times(struct tms *) writes four 64-bit fields at offsets 0, 8, 16, 24.
  movabs $0xaaaaaaaaaaaaaaaa, %rcx
  mov %rcx, times_buffer(%rip)
  mov %rcx, times_buffer+8(%rip)
  mov %rcx, times_buffer+16(%rip)
  mov %rcx, times_buffer+24(%rip)
  mov $100, %eax
  lea times_buffer(%rip), %rdi
  syscall
  cmp %r12, %rax
  jb fail_times_order
  movabs $0xaaaaaaaaaaaaaaaa, %rcx
  cmp %rcx, times_buffer(%rip)
  je fail_times_copy

  mov $1, %eax
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

fail_sysinfo:        mov $21, %edi; jmp .Lfail
fail_sysinfo_fields: mov $22, %edi; jmp .Lfail
fail_times_order:    mov $23, %edi; jmp .Lfail
fail_times_copy:     mov $24, %edi
.Lfail:
  mov %edi, %r13d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r13d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
success_message:
  .ascii "SYSTEM_INFO_OK\n"
success_message_end:
failure_message:
  .ascii "SYSTEM_INFO_FAIL\n"
failure_message_end:

.section .bss
.balign 8
system_info: .zero 112
times_buffer: .zero 32

.section .note.GNU-stack,"",@progbits
