# SPDX-License-Identifier: MIT
# Build only; run under the software-mapping backend, not on the host:
#   gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#     test/fixtures/elf-madvise-private-file.S -o /tmp/elf-madvise-private-file
.global _start
.type _start,@function

.section .text
_start:
  # Keep a second descriptor to verify the file after the mapping's original
  # descriptor is closed. The mapping must retain its own stable file source.
  mov $319, %eax                 # __NR_memfd_create
  lea memfd_name(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_memfd_create
  mov %rax, %r12

  mov $32, %eax                  # __NR_dup
  mov %r12, %rdi
  syscall
  test %rax, %rax
  js fail_dup
  mov %rax, %r13

  mov $1, %eax                   # __NR_write initial file contents
  mov %r12, %rdi
  lea initial_word(%rip), %rsi
  mov $8, %edx
  syscall
  cmp $8, %rax
  jne fail_initial_write

  # A private guest mapping starts from the file's original eight bytes.
  mov $9, %eax                   # __NR_mmap
  movabs $0x400000030000, %rdi
  mov $4096, %esi
  mov $3, %edx                   # PROT_READ | PROT_WRITE
  mov $0x100002, %r10d           # MAP_FIXED_NOREPLACE | MAP_PRIVATE
  mov %r12, %r8
  xor %r9d, %r9d
  syscall
  movabs $0x400000030000, %r14
  cmp %r14, %rax
  jne fail_private_mapping

  # Dirty the private page, close its original descriptor, then discard it.
  movabs $0x8877665544332211, %rax
  mov %rax, (%r14)
  mov $3, %eax                   # __NR_close
  mov %r12, %rdi
  syscall
  test %rax, %rax
  jne fail_close_original

  mov $28, %eax                  # __NR_madvise
  mov %r14, %rdi
  mov $4096, %esi
  mov $4, %edx                   # MADV_DONTNEED
  syscall
  test %rax, %rax
  jne fail_file_advice
  mov initial_word(%rip), %rax
  cmp %rax, (%r14)
  jne fail_private_contents

  # The file itself must still contain the original value.
  mov $17, %eax                  # __NR_pread64
  mov %r13, %rdi
  lea file_contents(%rip), %rsi
  mov $8, %edx
  xor %r10d, %r10d
  syscall
  cmp $8, %rax
  jne fail_file_read
  mov initial_word(%rip), %rax
  cmp %rax, file_contents(%rip)
  jne fail_file_changed

  mov $3, %eax                   # __NR_close observer descriptor
  mov %r13, %rdi
  syscall
  test %rax, %rax
  jne fail_close_observer
  mov $11, %eax                  # __NR_munmap
  mov %r14, %rdi
  mov $4096, %esi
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

fail_memfd_create:       mov $21, %edi; jmp .Lfail
fail_dup:                mov $22, %edi; jmp .Lfail
fail_initial_write:     mov $23, %edi; jmp .Lfail
fail_private_mapping:   mov $24, %edi; jmp .Lfail
fail_close_original:    mov $25, %edi; jmp .Lfail
fail_file_advice:       mov $26, %edi; jmp .Lfail
fail_private_contents:  mov $27, %edi; jmp .Lfail
fail_file_read:         mov $28, %edi; jmp .Lfail
fail_file_changed:      mov $29, %edi; jmp .Lfail
fail_close_observer:    mov $30, %edi; jmp .Lfail
fail_unmap:             mov $31, %edi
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
memfd_name:
  .asciz "madvise-private-file"
initial_word:
  .quad 0x1122334455667788
success_message:
  .ascii "MADVISE_PRIVATE_FILE_OK\n"
success_message_end:
failure_message:
  .ascii "MADVISE_PRIVATE_FILE_FAIL\n"
failure_message_end:

.section .bss
.align 8
file_contents:
  .zero 8
