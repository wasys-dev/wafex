# SPDX-License-Identifier: MIT
# Prefetch instructions are hints only. This fixture checks that Wasm lowering
# preserves ordinary memory data and does not fault on an unmapped address.
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-prefetch-hints.S -o /tmp/elf-prefetch-hints && /tmp/elf-prefetch-hints
.section .text
.global _start
.type _start,@function
_start:
  lea data_value(%rip), %rax
  prefetchnta (%rax)
  prefetcht0 (%rax)
  prefetcht1 (%rax)
  prefetcht2 (%rax)

  movabs $0x0123456789abcdef, %rbx
  mov %rbx, (%rax)
  mov (%rax), %rcx
  cmp %rbx, %rcx
  jne fail_data

  # This is canonical on x86-64 but intentionally unmapped by the fixture.
  movabs $0x0000700000000000, %rax
  prefetchnta (%rax)
  prefetcht0 (%rax)
  prefetcht1 (%rax)
  prefetcht2 (%rax)

  mov $1, %eax                       # write success token
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  cmp $(success_token_end-success_token), %rax
  jne fail_token
  mov $60, %eax
  mov $7, %edi
  syscall

fail_data:  mov $31, %edi; jmp fail
fail_token: mov $32, %edi
fail:
  mov $60, %eax
  syscall

.section .rodata
success_token:
  .ascii "PREFETCH_HINTS_OK\n"
success_token_end:

.section .data
.align 8
data_value:
  .quad 0
