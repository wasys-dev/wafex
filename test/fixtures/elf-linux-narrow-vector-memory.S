# SPDX-License-Identifier: MIT
# Build with: cc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-linux-narrow-vector-memory.S -o /tmp/elf-linux-narrow-vector-memory

.equ SYS_write, 1
.equ SYS_mmap, 9
.equ SYS_mprotect, 10
.equ SYS_munmap, 11
.equ SYS_exit, 60
.equ PAGE_SIZE, 4096
.equ MAP_SIZE, 8192
.equ TEST_LOOPS, 1024

.section .text
.global _start
.type _start, @function
_start:
  cld
  # Map two pages RW, then make the second page inaccessible. All narrow
  # memory operands below end exactly at the first page boundary.
  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov $MAP_SIZE, %esi
  mov $3, %edx                    # PROT_READ | PROT_WRITE
  mov $0x22, %r10d                # MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_mmap
  mov %rax, mapping(%rip)
  mov %rax, %rbx
  lea PAGE_SIZE(%rax), %r12       # end of readable / writable page

  mov $SYS_mprotect, %eax
  lea PAGE_SIZE(%rbx), %rdi
  mov $PAGE_SIZE, %esi
  xor %edx, %edx                  # PROT_NONE
  syscall
  test %rax, %rax
  js .Lfail_mprotect

  # MOVD load from the final four readable bytes. Seed every XMM lane with
  # ones first so the test verifies that the load clears all upper lanes.
  lea -16(%r12), %rdi
  mov $16, %ecx
  mov $0xa5, %al
  rep stosb
  movl $0x78563412, -4(%r12)
  lea -4(%r12), %rdi
  mov $TEST_LOOPS, %r14d
.Lmovd_load_loop:
  pcmpeqb %xmm0, %xmm0
  movd (%rdi), %xmm0
  movdqu %xmm0, vector_snapshot(%rip)
  cmpl $0x78563412, vector_snapshot(%rip)
  jne .Lfail_movd_load_value
  cmpq $0, vector_snapshot+4(%rip)
  jne .Lfail_movd_load_upper
  cmpl $0, vector_snapshot+12(%rip)
  jne .Lfail_movd_load_upper
  dec %r14d
  jnz .Lmovd_load_loop

  # MOVQ load from the final eight readable bytes, with the same upper-lane
  # zeroing check and a nontrivial 64-bit value.
  movabs $0x1122334455667788, %rax
  mov %rax, -8(%r12)
  lea -8(%r12), %rdi
  mov $TEST_LOOPS, %r14d
.Lmovq_load_loop:
  pcmpeqb %xmm0, %xmm0
  movq (%rdi), %xmm0
  movdqu %xmm0, vector_snapshot(%rip)
  cmp %rax, vector_snapshot(%rip)
  jne .Lfail_movq_load_value
  cmpq $0, vector_snapshot+8(%rip)
  jne .Lfail_movq_load_upper
  dec %r14d
  jnz .Lmovq_load_loop

  # MOVD store at the boundary. The inaccessible page catches an over-wide
  # access; the preceding twelve bytes must remain as the sentinel.
  lea -16(%r12), %rdi
  mov $16, %ecx
  mov $0xa5, %al
  rep stosb
  pcmpeqb %xmm0, %xmm0
  lea -4(%r12), %rdi
  mov $TEST_LOOPS, %r14d
.Lmovd_store_loop:
  movd %xmm0, (%rdi)
  dec %r14d
  jnz .Lmovd_store_loop
  lea -16(%r12), %rsi
  mov $12, %ecx
.Lmovd_check_before:
  cmpb $0xa5, (%rsi)
  jne .Lfail_movd_store_neighbor
  inc %rsi
  loop .Lmovd_check_before
  cmpl $-1, -4(%r12)
  jne .Lfail_movd_store_value

  # MOVQ store at the boundary. Check its eight-byte value and the eight
  # bytes immediately before it after repeated execution.
  lea -16(%r12), %rdi
  mov $16, %ecx
  mov $0xa5, %al
  rep stosb
  lea -8(%r12), %rdi
  mov $TEST_LOOPS, %r14d
.Lmovq_store_loop:
  movq %xmm0, (%rdi)
  dec %r14d
  jnz .Lmovq_store_loop
  lea -16(%r12), %rsi
  mov $8, %ecx
.Lmovq_check_before:
  cmpb $0xa5, (%rsi)
  jne .Lfail_movq_store_neighbor
  inc %rsi
  loop .Lmovq_check_before
  cmpq $-1, -8(%r12)
  jne .Lfail_movq_store_value

  mov $SYS_munmap, %eax
  mov %rbx, %rdi
  mov $MAP_SIZE, %esi
  syscall
  test %rax, %rax
  js .Lfail_munmap
  movq $0, mapping(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  cmp $(success_token_end-success_token), %rax
  jne .Lfail_write

  mov $SYS_exit, %eax
  mov $7, %edi
  syscall

.Lfail_mmap:                 mov $11, %edi; jmp .Lcleanup
.Lfail_mprotect:             mov $12, %edi; jmp .Lcleanup
.Lfail_movd_load_value:       mov $13, %edi; jmp .Lcleanup
.Lfail_movd_load_upper:       mov $14, %edi; jmp .Lcleanup
.Lfail_movq_load_value:       mov $15, %edi; jmp .Lcleanup
.Lfail_movq_load_upper:       mov $16, %edi; jmp .Lcleanup
.Lfail_movd_store_neighbor:   mov $17, %edi; jmp .Lcleanup
.Lfail_movd_store_value:      mov $18, %edi; jmp .Lcleanup
.Lfail_movq_store_neighbor:   mov $19, %edi; jmp .Lcleanup
.Lfail_movq_store_value:      mov $20, %edi; jmp .Lcleanup
.Lfail_munmap:                mov $21, %edi; jmp .Lcleanup
.Lfail_write:                 mov $22, %edi
.Lcleanup:
  mov %edi, exit_code(%rip)
  mov mapping(%rip), %rdi
  test %rdi, %rdi
  jz .Lexit_failure
  mov $SYS_munmap, %eax
  mov $MAP_SIZE, %esi
  syscall
.Lexit_failure:
  mov exit_code(%rip), %edi
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .rodata
success_token:
  .ascii "FEX_WASM_NARROW_VECTOR_OK\n"
success_token_end:

.section .bss
.balign 16
vector_snapshot:
  .zero 16

.section .data
.balign 8
mapping:   .quad 0
exit_code: .long 0

.section .note.GNU-stack,"",@progbits
