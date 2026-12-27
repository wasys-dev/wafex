# SPDX-License-Identifier: MIT
# Baseline x86-64 oracle for VerifiedSpan2 stale MRU delta aliasing across
# distinct base registers sharing WriteDeltaLocal or BucketDeltaLocal.
# Build and run:
#   gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#     test/fixtures/elf-native-verified-span-delta-alias.S -o verified-span-test && \
#     ./verified-span-test
.global _start
.text

_start:
  lea page_a(%rip), %r8
  lea page_b(%rip), %r9
  lea page_c(%rip), %r10
  lea page_d(%rip), %r11

  # Case 1: Three distinct bases executing mixed RW spans on separate 4 KiB
  # pages (Low=0, High=16). Under Wasm64 MRU lowering, distinct bases share
  # WriteDeltaLocal; refreshing it for %r9 must not promote %r8's stale proof
  # into VerifiedSpan2 for subsequent %r8 accesses.
  addq $0x11, 0(%r8)
  addq $0x01, 8(%r8)
  addq $0x22, 0(%r9)
  addq $0x02, 8(%r9)
  addq $0x33, 0(%r10)
  addq $0x03, 8(%r10)

  # Re-access earlier bases (%r8, %r9, %r10) in the same block.
  addq $0x44, 0(%r8)
  movq 8(%r8), %rax
  addq $0x55, 0(%r9)
  movq 8(%r9), %rbx
  addq $0x66, 0(%r10)
  movq 8(%r10), %rcx

  # Verify exact RW results across all three pages.
  movabs $0x1000000000000055, %rdx
  cmpq %rdx, 0(%r8)
  jne .Lfail
  cmpq $0x10001, %rax
  jne .Lfail

  movabs $0x2000000000000077, %rdx
  cmpq %rdx, 0(%r9)
  jne .Lfail
  cmpq $0x20002, %rbx
  jne .Lfail

  movabs $0x3000000000000099, %rdx
  cmpq %rdx, 0(%r10)
  jne .Lfail
  cmpq $0x30003, %rcx
  jne .Lfail

  # Case 2: Four distinct bases with S.Low=0 executing read spans on separate
  # 4 KiB pages (all hash to bucket 0 under HasMultiPageBucketMru).
  movq 0(%r8), %r12
  movq 8(%r8), %r13
  movq 0(%r9), %r14
  movq 8(%r9), %r15
  movq 0(%r11), %rax
  movq 8(%r11), %rbx
  movq 0(%r8), %rcx
  movq 0(%r9), %rdx

  cmpq %r12, %rcx
  jne .Lfail
  cmpq %r14, %rdx
  jne .Lfail
  movabs $0x4000000000000000, %rsi
  cmpq %rsi, %rax
  jne .Lfail
  cmpq $0x40004, %rbx
  jne .Lfail
  cmpq $0x10001, %r13
  jne .Lfail
  cmpq $0x20002, %r15
  jne .Lfail

  # Case 3: Pure-store invalidation followed by mixed RW on the same page.
  movq $0x55aa, 0(%r11)
  movq $0x77bb, 8(%r11)
  addq $0x1111, 0(%r11)
  cmpq $0x66bb, 0(%r11)
  jne .Lfail
  cmpq $0x77bb, 8(%r11)
  jne .Lfail

  mov $1, %edi
  lea .Lok(%rip), %rsi
  mov $17, %edx
  mov $1, %eax
  syscall
  cmp $17, %rax
  jne .Lfail
  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.section .rodata
.balign 16
.Lok:
  .ascii "VERIFIED_SPAN_OK\n"

.data
.balign 4096
page_a:
  .quad 0x1000000000000000
  .quad 0x10000
.balign 4096
page_b:
  .quad 0x2000000000000000
  .quad 0x20000
.balign 4096
page_c:
  .quad 0x3000000000000000
  .quad 0x30000
.balign 4096
page_d:
  .quad 0x4000000000000000
  .quad 0x40004
