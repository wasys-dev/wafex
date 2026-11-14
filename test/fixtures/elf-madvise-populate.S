# SPDX-License-Identifier: MIT
# Build and run natively for the reference behavior; the software-mapping
# backend target run is performed by the parent task.
#   gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#     test/fixtures/elf-madvise-populate.S -o /tmp/elf-madvise-populate
#   /tmp/elf-madvise-populate
.global _start
.type _start,@function

.section .text
_start:
  # An anonymous writable range already has eager backing in the Wasm
  # address-space model. Both populate modes must succeed without changing it.
  mov $9, %eax                   # __NR_mmap
  xor %edi, %edi
  mov $8192, %esi
  mov $3, %edx                   # PROT_READ | PROT_WRITE
  mov $0x22, %r10d               # MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js fail_anon_map
  mov %rax, %r12
  movabs $0x1122334455667788, %rax
  mov %rax, (%r12)

  mov $28, %eax                  # __NR_madvise
  mov %r12, %rdi
  mov $8192, %esi
  mov $22, %edx                  # MADV_POPULATE_READ
  syscall
  test %rax, %rax
  jne fail_anon_populate_read
  movabs $0x1122334455667788, %rax
  cmp %rax, (%r12)
  jne fail_anon_read_data

  mov $28, %eax
  mov %r12, %rdi
  mov $8192, %esi
  mov $23, %edx                  # MADV_POPULATE_WRITE
  syscall
  test %rax, %rax
  jne fail_anon_populate_write
  movabs $0x1122334455667788, %rax
  cmp %rax, (%r12)
  jne fail_anon_write_data

  mov $11, %eax                  # __NR_munmap
  mov %r12, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_anon_unmap

  # A read-only VMA is incompatible with POPULATE_WRITE (EINVAL).
  mov $9, %eax
  xor %edi, %edi
  mov $4096, %esi
  mov $1, %edx                   # PROT_READ
  mov $0x22, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js fail_readonly_map
  mov %rax, %r13
  mov $28, %eax
  mov %r13, %rdi
  mov $4096, %esi
  mov $22, %edx                  # MADV_POPULATE_READ
  syscall
  test %rax, %rax
  jne fail_readonly_populate_read
  mov $28, %eax
  mov %r13, %rdi
  mov $4096, %esi
  mov $23, %edx                  # MADV_POPULATE_WRITE
  syscall
  cmp $-22, %rax                 # -EINVAL
  jne fail_readonly_populate
  mov $11, %eax
  mov %r13, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_readonly_unmap

  # A two-page request that crosses a hole returns ENOMEM.
  mov $9, %eax
  xor %edi, %edi
  mov $8192, %esi
  mov $3, %edx
  mov $0x22, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js fail_hole_map
  mov %rax, %r14
  mov $11, %eax
  lea 4096(%r14), %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_hole_unmap_second
  mov $28, %eax
  mov %r14, %rdi
  mov $8192, %esi
  mov $22, %edx
  syscall
  cmp $-12, %rax                 # -ENOMEM
  jne fail_hole_populate
  mov $11, %eax
  mov %r14, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_hole_unmap_first

  # A private file mapping remains populated after the original fd closes.
  mov $319, %eax                 # __NR_memfd_create
  lea memfd_name(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_file_create
  mov %eax, %r13d
  mov $77, %eax                  # __NR_ftruncate
  mov %r13, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_file_truncate
  mov $18, %eax                  # __NR_pwrite64
  mov %r13, %rdi
  lea file_word(%rip), %rsi
  mov $8, %edx
  xor %r10d, %r10d
  syscall
  cmp $8, %rax
  jne fail_file_write
  mov $9, %eax
  xor %edi, %edi
  mov $8192, %esi
  mov $3, %edx
  mov $2, %r10d                  # MAP_PRIVATE
  mov %r13, %r8
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js fail_file_map
  mov %rax, %r15
  mov $3, %eax                   # __NR_close
  mov %r13, %rdi
  syscall
  test %rax, %rax
  jne fail_file_close
  mov $28, %eax
  mov %r15, %rdi
  mov $8192, %esi
  mov $22, %edx
  syscall
  test %rax, %rax
  jne fail_file_populate_read
  mov $28, %eax
  mov %r15, %rdi
  mov $8192, %esi
  mov $23, %edx
  syscall
  test %rax, %rax
  jne fail_file_populate_write
  mov file_word(%rip), %rax
  cmp %rax, (%r15)
  jne fail_file_data
  mov $11, %eax
  mov %r15, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_file_unmap

  # The file's partial-EOF page is a SIGBUS-style backing fault (EFAULT).
  mov $319, %eax
  lea bus_name(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_bus_create
  mov %eax, %r13d
  mov $77, %eax
  mov %r13, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_bus_truncate
  mov $9, %eax
  xor %edi, %edi
  mov $8192, %esi
  mov $1, %edx                   # PROT_READ
  mov $2, %r10d                  # MAP_PRIVATE
  mov %r13, %r8
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js fail_bus_map
  mov %rax, %rbx
  mov $3, %eax
  mov %r13, %rdi
  syscall
  test %rax, %rax
  jne fail_bus_close
  mov $28, %eax
  mov %rbx, %rdi
  mov $8192, %esi
  mov $22, %edx
  syscall
  cmp $-14, %rax                 # -EFAULT
  jne fail_bus_populate
  mov $11, %eax
  mov %rbx, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_bus_unmap

  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  xor %edi, %edi
  syscall
  ud2

fail_anon_map:             mov $21, %edi; jmp .Lfail
fail_anon_populate_read:   mov $22, %edi; jmp .Lfail
fail_anon_read_data:       mov $23, %edi; jmp .Lfail
fail_anon_populate_write:  mov $24, %edi; jmp .Lfail
fail_anon_write_data:      mov $25, %edi; jmp .Lfail
fail_anon_unmap:           mov $26, %edi; jmp .Lfail
fail_readonly_map:         mov $27, %edi; jmp .Lfail
fail_readonly_populate_read: mov $28, %edi; jmp .Lfail
fail_readonly_populate:    mov $29, %edi; jmp .Lfail
fail_readonly_unmap:       mov $30, %edi; jmp .Lfail
fail_hole_map:             mov $31, %edi; jmp .Lfail
fail_hole_unmap_second:    mov $32, %edi; jmp .Lfail
fail_hole_populate:        mov $33, %edi; jmp .Lfail
fail_hole_unmap_first:     mov $34, %edi; jmp .Lfail
fail_file_create:          mov $35, %edi; jmp .Lfail
fail_file_truncate:        mov $36, %edi; jmp .Lfail
fail_file_write:           mov $37, %edi; jmp .Lfail
fail_file_map:             mov $38, %edi; jmp .Lfail
fail_file_close:           mov $39, %edi; jmp .Lfail
fail_file_populate_read:   mov $40, %edi; jmp .Lfail
fail_file_populate_write:  mov $41, %edi; jmp .Lfail
fail_file_data:            mov $42, %edi; jmp .Lfail
fail_file_unmap:           mov $43, %edi; jmp .Lfail
fail_bus_create:           mov $44, %edi; jmp .Lfail
fail_bus_truncate:         mov $45, %edi; jmp .Lfail
fail_bus_map:              mov $46, %edi; jmp .Lfail
fail_bus_close:            mov $47, %edi; jmp .Lfail
fail_bus_populate:         mov $48, %edi; jmp .Lfail
fail_bus_unmap:            mov $49, %edi
.Lfail:
  mov %edi, %r12d
  mov $60, %eax
  mov %r12d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
memfd_name:
  .asciz "madvise-populate-file"
bus_name:
  .asciz "madvise-populate-bus"
file_word:
  .quad 0x8877665544332211
success_message:
  .ascii "MADVISE_POPULATE_OK\n"
success_message_end:
