# SPDX-License-Identifier: MIT
# Build and use as a native x86 oracle:
#   cc -mavx2 -nostdlib -static -no-pie -Wl,--build-id=none \
#     test/fixtures/elf-avx2-variable-shift.S -o /tmp/elf-avx2-variable-shift
#   /tmp/elf-avx2-variable-shift
# The same ELF can be passed to test/run-elf.mjs with WasmIRProbe.

.global _start
.type _start,@function

.section .rodata
.p2align 5
data_d:
  .long 0x80000001, 0x7fffffff, 0x12345678, 0xffffffff
  .long 0x00000001, 0x87654321, 0x40000000, 0xdeadbeef
counts_d:
  .long 0, 1, 31, 32
  .long 0xffffffff, 16, 33, 2
dleft_expected:
  .long 0x80000001, 0xfffffffe, 0x00000000, 0x00000000
  .long 0x00000000, 0x43210000, 0x00000000, 0x7ab6fbbc
dright_expected:
  .long 0x80000001, 0x3fffffff, 0x00000000, 0x00000000
  .long 0x00000000, 0x00008765, 0x00000000, 0x37ab6fbb
darith_expected:
  .long 0x80000001, 0x3fffffff, 0x00000000, 0xffffffff
  .long 0x00000000, 0xffff8765, 0x00000000, 0xf7ab6fbb

.p2align 5
data_q:
  .quad 0x8000000000000001, 0x7fffffffffffffff
  .quad 0x0123456789abcdef, 0xfedcba9876543210
counts_q:
  .quad 0, 1, 63, 64
qleft_expected:
  .quad 0x8000000000000001, 0xfffffffffffffffe
  .quad 0x8000000000000000, 0x0000000000000000
qright_expected:
  .quad 0x8000000000000001, 0x3fffffffffffffff
  .quad 0x0000000000000000, 0x0000000000000000

success: .ascii "X86_AVX2_VARIABLE_SHIFT_OK\n"
.set success_len, .-success

.section .bss
.p2align 5
result: .zero 32

.section .text
.macro check_ymm reg,expected,failure
  vmovdqu \reg, result(%rip)
  .irp offset,0,8,16,24
  movq result+\offset(%rip), %rax
  cmpq \expected+\offset(%rip), %rax
  jne \failure
  .endr
.endm

_start:
  vmovdqu data_d(%rip), %ymm0
  vmovdqu counts_d(%rip), %ymm2
  vpsllvd %ymm2, %ymm0, %ymm0
  check_ymm %ymm0,dleft_expected,.Lfail_left_d

  vmovdqu data_d(%rip), %ymm0
  vpsrlvd %ymm2, %ymm0, %ymm1
  check_ymm %ymm1,dright_expected,.Lfail_right_d

  vmovdqu data_d(%rip), %ymm0
  vpsravd %ymm2, %ymm0, %ymm2
  check_ymm %ymm2,darith_expected,.Lfail_arith_d

  vmovdqu data_q(%rip), %ymm4
  vmovdqu counts_q(%rip), %ymm5
  vpsllvq %ymm5, %ymm4, %ymm4
  check_ymm %ymm4,qleft_expected,.Lfail_left_q

  vmovdqu data_q(%rip), %ymm4
  vpsrlvq %ymm5, %ymm4, %ymm5
  check_ymm %ymm5,qright_expected,.Lfail_right_q

  mov $1, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_len, %edx
  syscall
  mov $4, %edi
  cmp $success_len, %rax
  jne .Lexit
  xor %edi, %edi
  jmp .Lexit
.Lfail_left_d:
  mov $1, %edi
  jmp .Lexit
.Lfail_right_d:
  mov $2, %edi
  jmp .Lexit
.Lfail_arith_d:
  mov $3, %edi
  jmp .Lexit
.Lfail_left_q:
  mov $4, %edi
  jmp .Lexit
.Lfail_right_q:
  mov $5, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
