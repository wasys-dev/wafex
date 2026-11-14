# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-software-mappings.S -o /tmp/elf-software-mappings && /tmp/elf-software-mappings
.global _start
.type _start,@function

.section .text
_start:
  # Reserve two pages well above the linear-memory range, using the standard
  # Linux MAP_FIXED_NOREPLACE contract.
  mov $9, %eax                   # __NR_mmap
  movabs $0x400000000000, %rdi
  mov $8192, %esi
  mov $3, %edx                   # PROT_READ | PROT_WRITE
  mov $0x100022, %r10d           # MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d                  # offset = 0
  syscall
  movabs $0x400000000000, %r12
  cmp %r12, %rax
  jne fail_initial_mapping

  # Store distinct words in both pages and verify the original backing.
  movabs $0x1122334455667788, %rax
  mov %rax, (%r12)
  lea 4096(%r12), %r13
  movabs $0x8877665544332211, %rax
  mov %rax, (%r13)
  mov (%r12), %rax
  movabs $0x1122334455667788, %r14
  cmp %r14, %rax
  jne fail_first_page_value
  mov (%r13), %rax
  movabs $0x8877665544332211, %r14
  cmp %r14, %rax
  jne fail_second_page_value

  # An overlapping no-replace mapping must fail without changing either page.
  mov $9, %eax
  lea 4096(%r12), %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-17, %rax                # -EEXIST
  jne fail_overlap_noreplace

  # Make page one read-only; both existing values must remain readable.
  mov $10, %eax                  # __NR_mprotect
  mov %r12, %rdi
  mov $4096, %esi
  mov $1, %edx                   # PROT_READ
  syscall
  test %rax, %rax
  jne fail_mprotect
  mov (%r12), %rax
  movabs $0x1122334455667788, %r14
  cmp %r14, %rax
  jne fail_readonly_page_value
  mov (%r13), %rax
  movabs $0x8877665544332211, %r14
  cmp %r14, %rax
  jne fail_readonly_second_value

  # Removing only the first page must preserve the neighboring page's data.
  mov $11, %eax                  # __NR_munmap
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_unmap_first_page
  mov (%r13), %rax
  movabs $0x8877665544332211, %r14
  cmp %r14, %rax
  jne fail_second_after_unmap

  # MAP_FIXED creates a fresh anonymous backing for page one, zero-filled,
  # while leaving page two at its existing address and with its old contents.
  mov $9, %eax                   # __NR_mmap
  mov %r12, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x32, %r10d               # MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  cmp %r12, %rax
  jne fail_fixed_remap
  cmpq $0, (%r12)
  jne fail_remap_not_zero
  mov (%r13), %rax
  movabs $0x8877665544332211, %r14
  cmp %r14, %rax
  jne fail_second_after_remap

  mov $11, %eax                  # __NR_munmap both pages
  mov %r12, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_final_unmap

  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_initial_mapping:       mov $21, %edi; jmp .Lfail
fail_first_page_value:      mov $22, %edi; jmp .Lfail
fail_second_page_value:     mov $23, %edi; jmp .Lfail
fail_overlap_noreplace:     mov $24, %edi; jmp .Lfail
fail_mprotect:              mov $25, %edi; jmp .Lfail
fail_readonly_page_value:   mov $26, %edi; jmp .Lfail
fail_readonly_second_value: mov $27, %edi; jmp .Lfail
fail_unmap_first_page:      mov $28, %edi; jmp .Lfail
fail_second_after_unmap:    mov $29, %edi; jmp .Lfail
fail_fixed_remap:           mov $30, %edi; jmp .Lfail
fail_remap_not_zero:        mov $31, %edi; jmp .Lfail
fail_second_after_remap:    mov $32, %edi; jmp .Lfail
fail_final_unmap:           mov $33, %edi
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
  .ascii "SOFTWARE_MAPPINGS_OK\n"
success_message_end:
failure_message:
  .ascii "SOFTWARE_MAPPINGS_FAIL\n"
failure_message_end:

.section .note.GNU-stack,"",@progbits
