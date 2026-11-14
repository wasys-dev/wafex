# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-mremap-owned.S -o /tmp/elf-mremap-owned && /tmp/elf-mremap-owned
.global _start
.type _start,@function

.set BASE, 0x400000000000
.set MOVE_SOURCE, BASE + 0x10000
.set FIXED_SOURCE, BASE + 0x20000
.set FIXED_DEST, BASE + 0x30000

.section .text
_start:
  # In-place expansion, shrink, and re-expansion preserve the old page and
  # provide a zero-filled new tail.
  mov $9, %eax
  movabs $BASE, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d          # MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $BASE, %r12
  cmp %r12, %rax
  jne fail_initial_mapping
  movabs $0x1122334455667788, %rax
  mov %rax, (%r12)

  mov $25, %eax                  # __NR_mremap
  mov %r12, %rdi
  mov $4096, %esi
  mov $8192, %edx
  xor %r10d, %r10d               # in place only
  xor %r8d, %r8d
  syscall
  cmp %r12, %rax
  jne fail_in_place_grow
  movabs $0x1122334455667788, %r14
  cmp %r14, (%r12)
  jne fail_grow_source_data
  cmpq $0, 4096(%r12)
  jne fail_grow_tail_zero

  movabs $0x8877665544332211, %rax
  mov %rax, 4096(%r12)
  mov $25, %eax
  mov %r12, %rdi
  mov $8192, %esi
  mov $4096, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  cmp %r12, %rax
  jne fail_in_place_shrink
  movabs $0x1122334455667788, %r14
  cmp %r14, (%r12)
  jne fail_shrink_source_data

  mov $25, %eax
  mov %r12, %rdi
  mov $4096, %esi
  mov $8192, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  cmp %r12, %rax
  jne fail_regrow
  movabs $0x1122334455667788, %r14
  cmp %r14, (%r12)
  jne fail_regrow_source_data
  cmpq $0, 4096(%r12)
  jne fail_regrow_tail_zero

  mov $11, %eax                  # __NR_munmap
  mov %r12, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_first_cleanup

  # A blocker immediately following the source forces MAYMOVE. The source
  # bytes follow the new guest address, the new tail is zero, and the blocker
  # stays intact. The old address must then be available to NOREPLACE.
  mov $9, %eax
  movabs $MOVE_SOURCE, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $MOVE_SOURCE, %r12
  cmp %r12, %rax
  jne fail_move_source_map
  movabs $0x13579bdf2468ace0, %rax
  mov %rax, (%r12)

  mov $9, %eax
  lea 4096(%r12), %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  lea 4096(%r12), %r13
  cmp %r13, %rax
  jne fail_move_blocker_map
  movabs $0xfedcba9876543210, %rax
  mov %rax, (%r13)

  mov $25, %eax
  mov %r12, %rdi
  mov $4096, %esi
  mov $8192, %edx
  mov $1, %r10d                  # MREMAP_MAYMOVE
  xor %r8d, %r8d
  syscall
  cmp $-4095, %rax
  jae fail_maymove
  cmp %r12, %rax
  je fail_maymove_not_moved
  mov %rax, %r14
  movabs $0x13579bdf2468ace0, %r15
  cmp %r15, (%r14)
  jne fail_maymove_data
  cmpq $0, 4096(%r14)
  jne fail_maymove_tail
  movabs $0xfedcba9876543210, %r15
  cmp %r15, (%r13)
  jne fail_blocker_data

  mov $9, %eax
  mov %r12, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  cmp %r12, %rax
  jne fail_old_address_reuse
  cmpq $0, (%r12)
  jne fail_old_address_not_zero

  mov $11, %eax
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_reuse_cleanup
  mov $11, %eax
  mov %r14, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_moved_cleanup
  mov $11, %eax
  mov %r13, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_blocker_cleanup

  # FIXED replaces a separate two-page destination with the source page and
  # a zero tail. The old source address can be mapped again afterward.
  mov $9, %eax
  movabs $FIXED_SOURCE, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $FIXED_SOURCE, %r12
  cmp %r12, %rax
  jne fail_fixed_source_map
  movabs $0x0123456789abcdef, %rax
  mov %rax, (%r12)

  mov $9, %eax
  movabs $FIXED_DEST, %rdi
  mov $8192, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $FIXED_DEST, %r13
  cmp %r13, %rax
  jne fail_fixed_dest_map
  movabs $0x5555555555555555, %rax
  mov %rax, (%r13)
  movabs $0xaaaaaaaaaaaaaaaa, %rax
  mov %rax, 4096(%r13)

  mov $25, %eax
  mov %r12, %rdi
  mov $4096, %esi
  mov $8192, %edx
  mov $3, %r10d                  # MREMAP_MAYMOVE | MREMAP_FIXED
  mov %r13, %r8
  syscall
  cmp %r13, %rax
  jne fail_fixed_mremap
  movabs $0x0123456789abcdef, %r15
  cmp %r15, (%r13)
  jne fail_fixed_source_data
  cmpq $0, 4096(%r13)
  jne fail_fixed_tail

  mov $9, %eax
  mov %r12, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  cmp %r12, %rax
  jne fail_fixed_old_address_reuse
  cmpq $0, (%r12)
  jne fail_fixed_old_address_not_zero

  mov $11, %eax
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_fixed_reuse_cleanup
  mov $11, %eax
  mov %r13, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_fixed_dest_cleanup

  mov $1, %eax
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

fail_initial_mapping:             mov $21, %edi; jmp .Lfail
fail_in_place_grow:               mov $22, %edi; jmp .Lfail
fail_grow_source_data:            mov $23, %edi; jmp .Lfail
fail_grow_tail_zero:              mov $24, %edi; jmp .Lfail
fail_in_place_shrink:             mov $25, %edi; jmp .Lfail
fail_shrink_source_data:          mov $26, %edi; jmp .Lfail
fail_regrow:                      mov $27, %edi; jmp .Lfail
fail_regrow_source_data:          mov $28, %edi; jmp .Lfail
fail_regrow_tail_zero:            mov $29, %edi; jmp .Lfail
fail_first_cleanup:               mov $30, %edi; jmp .Lfail
fail_move_source_map:             mov $31, %edi; jmp .Lfail
fail_move_blocker_map:            mov $32, %edi; jmp .Lfail
fail_maymove:                     mov $33, %edi; jmp .Lfail
fail_maymove_not_moved:           mov $34, %edi; jmp .Lfail
fail_maymove_data:                mov $35, %edi; jmp .Lfail
fail_maymove_tail:                mov $36, %edi; jmp .Lfail
fail_blocker_data:               mov $37, %edi; jmp .Lfail
fail_old_address_reuse:           mov $38, %edi; jmp .Lfail
fail_old_address_not_zero:        mov $39, %edi; jmp .Lfail
fail_reuse_cleanup:               mov $40, %edi; jmp .Lfail
fail_moved_cleanup:               mov $41, %edi; jmp .Lfail
fail_blocker_cleanup:             mov $42, %edi; jmp .Lfail
fail_fixed_source_map:            mov $43, %edi; jmp .Lfail
fail_fixed_dest_map:              mov $44, %edi; jmp .Lfail
fail_fixed_mremap:                mov $45, %edi; jmp .Lfail
fail_fixed_source_data:           mov $46, %edi; jmp .Lfail
fail_fixed_tail:                  mov $47, %edi; jmp .Lfail
fail_fixed_old_address_reuse:     mov $48, %edi; jmp .Lfail
fail_fixed_old_address_not_zero:  mov $49, %edi; jmp .Lfail
fail_fixed_reuse_cleanup:         mov $50, %edi; jmp .Lfail
fail_fixed_dest_cleanup:          mov $51, %edi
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
  .ascii "MREMAP_OWNED_OK\n"
success_message_end:
failure_message:
  .ascii "MREMAP_OWNED_FAIL\n"
failure_message_end:

.section .note.GNU-stack,"",@progbits
