# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-growdown.S -o /tmp/elf-growdown && /tmp/elf-growdown
.global _start
.type _start,@function

.section .text
_start:
  # Create a fixed private anonymous grow-down VMA.
  mov $9, %eax                   # __NR_mmap
  movabs $0x500000000000, %rdi
  mov $8192, %esi
  mov $3, %edx                   # PROT_READ | PROT_WRITE
  mov $0x100122, %r10d           # MAP_FIXED_NOREPLACE | MAP_GROWSDOWN | MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $0x500000000000, %r12
  cmp %r12, %rax
  jne fail_mapping

  movabs $0x1122334455667788, %rax
  mov %rax, (%r12)
  lea 4096(%r12), %r13
  movabs $0x8877665544332211, %rax
  mov %rax, (%r13)

  # Fault one page below the current VMA. The runtime must extend its lower
  # bound before retrying this same store.
  lea -4096(%r12), %r14
  movabs $0xfeedfacecafebeef, %rax
  mov %rax, (%r14)
  mov (%r14), %rax
  movabs $0xfeedfacecafebeef, %r15
  cmp %r15, %rax
  jne fail_growth_value
  mov (%r12), %rax
  movabs $0x1122334455667788, %r15
  cmp %r15, %rax
  jne fail_original_value
  mov (%r13), %rax
  movabs $0x8877665544332211, %r15
  cmp %r15, %rax
  jne fail_upper_value

  mov $11, %eax                  # __NR_munmap
  mov %r14, %rdi
  mov $12288, %esi
  syscall
  test %rax, %rax
  jne fail_unmap

  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_mapping:       mov $21, %edi; jmp .Lfail
fail_growth_value:  mov $22, %edi; jmp .Lfail
fail_original_value: mov $23, %edi; jmp .Lfail
fail_upper_value:   mov $24, %edi; jmp .Lfail
fail_unmap:         mov $25, %edi
.Lfail:
  mov %edi, %r15d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r15d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
success_message:
  .ascii "GROW_DOWN_OK\n"
success_message_end:
failure_message:
  .ascii "GROW_DOWN_FAIL\n"
failure_message_end:

.section .note.GNU-stack,"",@progbits
