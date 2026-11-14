# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-madvise-dontneed.S -o /tmp/elf-madvise-dontneed && /tmp/elf-madvise-dontneed
.global _start
.type _start,@function

.section .text
_start:
  # Two adjacent anonymous pages start as one VMA.
  mov $9, %eax                   # __NR_mmap
  movabs $0x400000000000, %rdi
  mov $8192, %esi
  mov $3, %edx                   # PROT_READ | PROT_WRITE
  mov $0x100022, %r10d           # MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $0x400000000000, %r12
  cmp %r12, %rax
  jne fail_initial_mapping
  lea 4096(%r12), %r13

  movabs $0x1122334455667788, %rax
  mov %rax, (%r12)
  movabs $0x8877665544332211, %rax
  mov %rax, (%r13)

  # DONTNEED clears only the requested page; the neighboring backing survives.
  mov $28, %eax                  # __NR_madvise
  mov %r12, %rdi
  mov $4096, %esi
  mov $4, %edx                   # MADV_DONTNEED
  syscall
  test %rax, %rax
  jne fail_single_page_advice
  cmpq $0, (%r12)
  jne fail_single_page_not_zero
  movabs $0x8877665544332211, %rax
  cmp %rax, (%r13)
  jne fail_neighbor_changed

  # Split the mapping into two VMAs with different permissions, then advise
  # both pages in one call. Contents must reset while protections stay usable.
  mov $10, %eax                  # __NR_mprotect
  mov %r13, %rdi
  mov $4096, %esi
  mov $1, %edx                   # PROT_READ
  syscall
  test %rax, %rax
  jne fail_split_protection

  mov $28, %eax
  mov %r12, %rdi
  mov $8192, %esi
  mov $4, %edx
  syscall
  test %rax, %rax
  jne fail_cross_vma_advice
  cmpq $0, (%r12)
  jne fail_first_cross_vma_not_zero
  cmpq $0, (%r13)
  jne fail_second_cross_vma_not_zero

  # The hint operations are successful range-validated no-ops for this
  # eager anonymous mapping backend.
  mov $28, %eax
  mov %r12, %rdi
  mov $8192, %esi
  xor %edx, %edx                 # MADV_NORMAL
  syscall
  test %rax, %rax
  jne fail_normal_hint
  mov $28, %eax
  mov %r12, %rdi
  mov $8192, %esi
  mov $1, %edx                   # MADV_RANDOM
  syscall
  test %rax, %rax
  jne fail_random_hint
  mov $28, %eax
  mov %r12, %rdi
  mov $8192, %esi
  mov $2, %edx                   # MADV_SEQUENTIAL
  syscall
  test %rax, %rax
  jne fail_sequential_hint
  mov $28, %eax
  mov %r12, %rdi
  mov $8192, %esi
  mov $3, %edx                   # MADV_WILLNEED
  syscall
  test %rax, %rax
  jne fail_willneed_hint

  # DONTNEED through a hole still processes later VMAs and reports ENOMEM.
  mov $10, %eax
  mov %r13, %rdi
  mov $4096, %esi
  mov $3, %edx                   # restore PROT_READ | PROT_WRITE
  syscall
  test %rax, %rax
  jne fail_restore_protection

  mov $9, %eax
  movabs $0x400000010000, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $0x400000010000, %r14
  cmp %r14, %rax
  jne fail_hole_first_mapping
  movabs $0xaabbccddeeff0011, %rax
  mov %rax, (%r14)

  mov $9, %eax
  lea 8192(%r14), %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  lea 8192(%r14), %r15
  cmp %r15, %rax
  jne fail_hole_later_mapping
  movabs $0x123456789abcdef0, %rax
  mov %rax, (%r15)

  mov $28, %eax
  mov %r14, %rdi
  mov $12288, %esi
  mov $4, %edx
  syscall
  cmp $-12, %rax               # -ENOMEM for the unmapped middle page
  jne fail_hole_partial_result
  cmpq $0, (%r14)
  jne fail_hole_first_not_zero
  cmpq $0, (%r15)
  jne fail_hole_later_not_zero

  # An invalid unaligned start is rejected before changing the mapping.
  mov $28, %eax
  lea 1(%r14), %rdi
  mov $4096, %esi
  mov $4, %edx
  syscall
  cmp $-22, %rax               # -EINVAL
  jne fail_unaligned_start

  mov $11, %eax                 # __NR_munmap
  mov %r12, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_unmap_primary
  mov $11, %eax
  mov %r14, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_unmap_hole_first
  mov $11, %eax
  mov %r15, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_unmap_hole_last

  mov $1, %eax
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

fail_initial_mapping:           mov $21, %edi; jmp .Lfail
fail_single_page_advice:        mov $22, %edi; jmp .Lfail
fail_single_page_not_zero:      mov $23, %edi; jmp .Lfail
fail_neighbor_changed:          mov $24, %edi; jmp .Lfail
fail_split_protection:          mov $25, %edi; jmp .Lfail
fail_cross_vma_advice:          mov $26, %edi; jmp .Lfail
fail_first_cross_vma_not_zero:  mov $27, %edi; jmp .Lfail
fail_second_cross_vma_not_zero: mov $28, %edi; jmp .Lfail
fail_normal_hint:               mov $29, %edi; jmp .Lfail
fail_random_hint:               mov $30, %edi; jmp .Lfail
fail_sequential_hint:           mov $31, %edi; jmp .Lfail
fail_willneed_hint:             mov $32, %edi; jmp .Lfail
fail_restore_protection:        mov $33, %edi; jmp .Lfail
fail_hole_first_mapping:        mov $34, %edi; jmp .Lfail
fail_hole_later_mapping:        mov $35, %edi; jmp .Lfail
fail_hole_partial_result:       mov $36, %edi; jmp .Lfail
fail_hole_first_not_zero:       mov $37, %edi; jmp .Lfail
fail_hole_later_not_zero:       mov $38, %edi; jmp .Lfail
fail_unaligned_start:           mov $39, %edi; jmp .Lfail
fail_unmap_primary:             mov $40, %edi; jmp .Lfail
fail_unmap_hole_first:          mov $41, %edi; jmp .Lfail
fail_unmap_hole_last:           mov $42, %edi
.Lfail:
  mov %edi, %r11d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r11d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
success_message:
  .ascii "MADVISE_DONTNEED_OK\n"
success_message_end:
failure_message:
  .ascii "MADVISE_DONTNEED_FAIL\n"
failure_message_end:

.section .note.GNU-stack,"",@progbits
