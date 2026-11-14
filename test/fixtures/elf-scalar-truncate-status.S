# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-truncate-status.S -o /tmp/elf-scalar-truncate-status && /tmp/elf-scalar-truncate-status
.text
.global _start

.macro CHECK_FLAGS expected
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x21, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro CHECK_CVTTSS32 source, expected, flags
  ldmxcsr mxcsr_clean(%rip)
  movss \source(%rip), %xmm0
  cvttss2si %xmm0, %eax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_CVTTSS64 source, expected, flags
  ldmxcsr mxcsr_clean(%rip)
  movss \source(%rip), %xmm0
  cvttss2si %xmm0, %rax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_CVTTSD32 source, expected, flags
  ldmxcsr mxcsr_clean(%rip)
  movsd \source(%rip), %xmm0
  cvttsd2si %xmm0, %eax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_CVTTSD64 source, expected, flags
  ldmxcsr mxcsr_clean(%rip)
  movsd \source(%rip), %xmm0
  cvttsd2si %xmm0, %rax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

_start:
  # Valid fractional values truncate and set only sticky PE.
  CHECK_CVTTSS32 f32_fraction_pos, 0x0000000000000001, 0x20
  CHECK_CVTTSS32 f32_fraction_neg, 0x00000000ffffffff, 0x20
  CHECK_CVTTSD32 f64_fraction_pos, 0x0000000000000001, 0x20
  CHECK_CVTTSS64 f32_fraction_pos, 0x0000000000000001, 0x20
  CHECK_CVTTSD64 f64_fraction_neg, 0xfffffffffffffffe, 0x20

  # Integral values truncate exactly and set neither IE nor PE.
  CHECK_CVTTSS32 f32_exact_neg2, 0x00000000fffffffe, 0
  CHECK_CVTTSD32 f64_exact_i32max, 0x000000007fffffff, 0
  CHECK_CVTTSD64 f64_i64_min, 0x8000000000000000, 0
  CHECK_CVTTSD64 f64_i64_max_valid, 0x7ffffffffffffc00, 0
  CHECK_CVTTSS64 f32_i64_min, 0x8000000000000000, 0

  # Invalid NaN, infinity, and out-of-range conversions return indefinite,
  # set IE, and do not add PE.
  CHECK_CVTTSS32 f32_qnan, 0x0000000080000000, 1
  CHECK_CVTTSS32 f32_i32_max_exclusive, 0x0000000080000000, 1
  CHECK_CVTTSD32 f64_qnan, 0x0000000080000000, 1
  CHECK_CVTTSD64 f64_positive_inf, 0x8000000000000000, 1
  CHECK_CVTTSD64 f64_i64_max_exclusive, 0x8000000000000000, 1
  CHECK_CVTTSS64 f32_i64_max_exclusive, 0x8000000000000000, 1

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
f32_fraction_pos:
  .long 0x3fe00000 # 1.75
f32_fraction_neg:
  .long 0xbfe00000 # -1.75
f32_exact_neg2:
  .long 0xc0000000
f32_qnan:
  .long 0x7fc12345
f32_i32_max_exclusive:
  .long 0x4f000000 # +2^31
f32_i64_max_exclusive:
  .long 0x5f000000 # +2^63
f32_i64_min:
  .long 0xdf000000 # -2^63

.balign 8
f64_fraction_pos:
  .quad 0x3ffc000000000000 # 1.75
f64_fraction_neg:
  .quad 0xc006000000000000 # -2.75
f64_exact_i32max:
  .quad 0x41dfffffffc00000
f64_qnan:
  .quad 0x7ff8123456789abc
f64_positive_inf:
  .quad 0x7ff0000000000000
f64_i64_min:
  .quad 0xc3e0000000000000 # -2^63
f64_i64_max_valid:
  .quad 0x43dfffffffffffff # 2^63-1024
f64_i64_max_exclusive:
  .quad 0x43e0000000000000 # +2^63

.balign 4
mxcsr_clean:
  .long 0x00001f80
mxcsr_result:
  .long 0

.section .note.GNU-stack,"",@progbits
