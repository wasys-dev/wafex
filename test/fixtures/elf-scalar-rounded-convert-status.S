# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-rounded-convert-status.S -o /tmp/elf-scalar-rounded-convert-status && /tmp/elf-scalar-rounded-convert-status
.text
.global _start

.macro CHECK_FLAGS expected
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x21, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro CHECK_CVTSS32 mode, source, expected, flags
  ldmxcsr \mode(%rip)
  movss \source(%rip), %xmm0
  cvtss2si %xmm0, %eax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_CVTSS64 mode, source, expected, flags
  ldmxcsr \mode(%rip)
  movss \source(%rip), %xmm0
  cvtss2si %xmm0, %rax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_CVTSD32 mode, source, expected, flags
  ldmxcsr \mode(%rip)
  movsd \source(%rip), %xmm0
  cvtsd2si %xmm0, %eax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_CVTSD64 mode, source, expected, flags
  ldmxcsr \mode(%rip)
  movsd \source(%rip), %xmm0
  cvtsd2si %xmm0, %rax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

_start:
  # CVTSS2SI / CVTSD2SI use MXCSR.RC and set PE when rounding changes input.
  CHECK_CVTSS32 mxcsr_nearest, f32_pos_175, 0x0000000000000002, 0x20
  CHECK_CVTSS32 mxcsr_down, f32_pos_175, 0x0000000000000001, 0x20
  CHECK_CVTSS32 mxcsr_up, f32_pos_175, 0x0000000000000002, 0x20
  CHECK_CVTSS32 mxcsr_zero, f32_pos_175, 0x0000000000000001, 0x20
  CHECK_CVTSS64 mxcsr_nearest, f32_pos_175, 0x0000000000000002, 0x20
  CHECK_CVTSS64 mxcsr_down, f32_pos_175, 0x0000000000000001, 0x20
  CHECK_CVTSS64 mxcsr_up, f32_pos_175, 0x0000000000000002, 0x20
  CHECK_CVTSS64 mxcsr_zero, f32_pos_175, 0x0000000000000001, 0x20
  CHECK_CVTSD32 mxcsr_nearest, f64_pos_175, 0x0000000000000002, 0x20
  CHECK_CVTSD32 mxcsr_down, f64_pos_175, 0x0000000000000001, 0x20
  CHECK_CVTSD32 mxcsr_up, f64_pos_175, 0x0000000000000002, 0x20
  CHECK_CVTSD32 mxcsr_zero, f64_pos_175, 0x0000000000000001, 0x20
  CHECK_CVTSD64 mxcsr_nearest, f64_pos_175, 0x0000000000000002, 0x20
  CHECK_CVTSD64 mxcsr_down, f64_pos_175, 0x0000000000000001, 0x20
  CHECK_CVTSD64 mxcsr_up, f64_pos_175, 0x0000000000000002, 0x20
  CHECK_CVTSD64 mxcsr_zero, f64_pos_175, 0x0000000000000001, 0x20

  # Negative directed rounding and nearest-even tie behavior.
  CHECK_CVTSS32 mxcsr_nearest, f32_neg_175, 0x00000000fffffffe, 0x20
  CHECK_CVTSS32 mxcsr_down, f32_neg_175, 0x00000000fffffffe, 0x20
  CHECK_CVTSS32 mxcsr_up, f32_neg_175, 0x00000000ffffffff, 0x20
  CHECK_CVTSS32 mxcsr_zero, f32_neg_175, 0x00000000ffffffff, 0x20
  CHECK_CVTSD64 mxcsr_nearest, f64_pos_25, 0x0000000000000002, 0x20
  CHECK_CVTSD64 mxcsr_up, f64_pos_25, 0x0000000000000003, 0x20

  # Range is checked after rounding. Upward positive and downward negative
  # rounding cross the i32 boundary and set IE alone, while other modes remain valid.
  CHECK_CVTSD32 mxcsr_nearest, f64_i32max_quarter, 0x000000007fffffff, 0x20
  CHECK_CVTSD32 mxcsr_down, f64_i32max_quarter, 0x000000007fffffff, 0x20
  CHECK_CVTSD32 mxcsr_up, f64_i32max_quarter, 0x0000000080000000, 0x01
  CHECK_CVTSD32 mxcsr_zero, f64_i32max_quarter, 0x000000007fffffff, 0x20
  CHECK_CVTSD32 mxcsr_nearest, f64_i32min_quarter, 0x0000000080000000, 0x20
  CHECK_CVTSD32 mxcsr_down, f64_i32min_quarter, 0x0000000080000000, 0x01
  CHECK_CVTSD32 mxcsr_up, f64_i32min_quarter, 0x0000000080000000, 0x20
  CHECK_CVTSD32 mxcsr_zero, f64_i32min_quarter, 0x0000000080000000, 0x20

  # Exact signed boundaries and the valid value immediately below +2^63.
  CHECK_CVTSD32 mxcsr_nearest, f64_i32max_exact, 0x000000007fffffff, 0
  CHECK_CVTSD32 mxcsr_nearest, f64_i32min_exact, 0x0000000080000000, 0
  CHECK_CVTSD64 mxcsr_nearest, f64_i64_min, 0x8000000000000000, 0
  CHECK_CVTSD64 mxcsr_nearest, f64_i64_max_valid, 0x7ffffffffffffc00, 0
  CHECK_CVTSD64 mxcsr_nearest, f64_i64_max_exclusive, 0x8000000000000000, 0x01

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
f32_pos_175:
  .long 0x3fe00000
f32_neg_175:
  .long 0xbfe00000

.balign 8
f64_pos_175:
  .quad 0x3ffc000000000000
f64_pos_25:
  .quad 0x4004000000000000
f64_i32max_quarter:
  .quad 0x41dfffffffd00000 # 2147483647.25
f64_i32min_quarter:
  .quad 0xc1e0000000080000 # -2147483648.25
f64_i32max_exact:
  .quad 0x41dfffffffc00000 # 2147483647
f64_i32min_exact:
  .quad 0xc1e0000000000000 # -2147483648
f64_i64_min:
  .quad 0xc3e0000000000000 # -2^63
f64_i64_max_valid:
  .quad 0x43dfffffffffffff # 2^63-1024
f64_i64_max_exclusive:
  .quad 0x43e0000000000000 # +2^63

.balign 4
mxcsr_nearest:
  .long 0x00001f80
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80
mxcsr_zero:
  .long 0x00007f80
mxcsr_result:
  .long 0

.section .note.GNU-stack,"",@progbits
