# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-convert-daz.S -o /tmp/elf-scalar-convert-daz && /tmp/elf-scalar-convert-daz
.text
.global _start

.macro CHECK_FLAGS expected
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro CHECK_CVTSS32 mode, source, expected, flags
  ldmxcsr \mode(%rip)
  movss \source(%rip), %xmm0
  cvtss2si %xmm0, %eax
  cmpl $\expected, %eax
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
  cmpl $\expected, %eax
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

.macro CHECK_CVTTSS64 mode, source, expected, flags
  ldmxcsr \mode(%rip)
  movss \source(%rip), %xmm0
  cvttss2si %xmm0, %rax
  movabsq $\expected, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_CVTTSD32 mode, source, expected, flags
  ldmxcsr \mode(%rip)
  movsd \source(%rip), %xmm0
  cvttsd2si %xmm0, %eax
  cmpl $\expected, %eax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

_start:
  # Without DAZ, subnormal inputs set PE only. CVT obeys MXCSR.RC; CVTT always
  # truncates to signed zero for these inputs. No conversion sets DE here.
  CHECK_CVTSS32 mxcsr_nearest, f32_pos_tiny, 0, 0x20
  CHECK_CVTSS32 mxcsr_down, f32_pos_tiny, 0, 0x20
  CHECK_CVTSS32 mxcsr_up, f32_pos_tiny, 1, 0x20
  CHECK_CVTSS32 mxcsr_zero, f32_pos_tiny, 0, 0x20
  CHECK_CVTSS32 mxcsr_nearest, f32_neg_tiny, 0, 0x20
  CHECK_CVTSS32 mxcsr_down, f32_neg_tiny, -1, 0x20
  CHECK_CVTSS32 mxcsr_up, f32_neg_tiny, 0, 0x20
  CHECK_CVTSS32 mxcsr_zero, f32_neg_tiny, 0, 0x20

  CHECK_CVTSD64 mxcsr_nearest, f64_pos_tiny, 0, 0x20
  CHECK_CVTSD64 mxcsr_down, f64_pos_tiny, 0, 0x20
  CHECK_CVTSD64 mxcsr_up, f64_pos_tiny, 1, 0x20
  CHECK_CVTSD64 mxcsr_zero, f64_pos_tiny, 0, 0x20
  CHECK_CVTSD64 mxcsr_nearest, f64_neg_tiny, 0, 0x20
  CHECK_CVTSD64 mxcsr_down, f64_neg_tiny, -1, 0x20
  CHECK_CVTSD64 mxcsr_up, f64_neg_tiny, 0, 0x20
  CHECK_CVTSD64 mxcsr_zero, f64_neg_tiny, 0, 0x20

  CHECK_CVTTSS64 mxcsr_nearest, f32_pos_tiny, 0, 0x20
  CHECK_CVTTSS64 mxcsr_down, f32_neg_tiny, 0, 0x20
  CHECK_CVTTSS64 mxcsr_up, f32_pos_tiny, 0, 0x20
  CHECK_CVTTSS64 mxcsr_zero, f32_neg_tiny, 0, 0x20
  CHECK_CVTTSD32 mxcsr_nearest, f64_pos_tiny, 0, 0x20
  CHECK_CVTTSD32 mxcsr_down, f64_neg_tiny, 0, 0x20
  CHECK_CVTTSD32 mxcsr_up, f64_pos_tiny, 0, 0x20
  CHECK_CVTTSD32 mxcsr_zero, f64_neg_tiny, 0, 0x20

  # DAZ converts either signed subnormal to signed zero before all four
  # instruction forms. Existing sticky IE remains set when already present.
  CHECK_CVTSS32 mxcsr_daz_nearest, f32_pos_tiny, 0, 0
  CHECK_CVTSS32 mxcsr_daz_down, f32_neg_tiny, 0, 0
  CHECK_CVTSS32 mxcsr_daz_up, f32_pos_tiny, 0, 0
  CHECK_CVTSS32 mxcsr_daz_zero, f32_neg_tiny, 0, 0
  CHECK_CVTSD64 mxcsr_daz_nearest, f64_neg_tiny, 0, 0
  CHECK_CVTSD64 mxcsr_daz_down, f64_pos_tiny, 0, 0
  CHECK_CVTSD64 mxcsr_daz_up, f64_neg_tiny, 0, 0
  CHECK_CVTSD64 mxcsr_daz_zero, f64_pos_tiny, 0, 0
  CHECK_CVTTSS64 mxcsr_daz_nearest, f32_neg_tiny, 0, 0
  CHECK_CVTTSS64 mxcsr_daz_down, f32_pos_tiny, 0, 0
  CHECK_CVTTSS64 mxcsr_daz_up, f32_neg_tiny, 0, 0
  CHECK_CVTTSS64 mxcsr_daz_zero, f32_pos_tiny, 0, 0
  CHECK_CVTTSD32 mxcsr_daz_nearest, f64_pos_tiny, 0, 0
  CHECK_CVTTSD32 mxcsr_daz_down, f64_neg_tiny, 0, 0
  CHECK_CVTTSD32 mxcsr_daz_up, f64_pos_tiny, 0, 0
  CHECK_CVTTSD32 mxcsr_daz_zero, f64_neg_tiny, 0, 0
  CHECK_CVTSS32 mxcsr_daz_sticky_ie, f32_pos_tiny, 0, 1

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 4
f32_pos_tiny:
  .long 0x00000001
f32_neg_tiny:
  .long 0x80000001

.balign 8
f64_pos_tiny:
  .quad 0x0000000000000001
f64_neg_tiny:
  .quad 0x8000000000000001

.balign 4
mxcsr_nearest:
  .long 0x00001f80
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80
mxcsr_zero:
  .long 0x00007f80
mxcsr_daz_nearest:
  .long 0x00001fc0
mxcsr_daz_down:
  .long 0x00003fc0
mxcsr_daz_up:
  .long 0x00005fc0
mxcsr_daz_zero:
  .long 0x00007fc0
mxcsr_daz_sticky_ie:
  .long 0x00001fc1
mxcsr_result:
  .long 0

.section .note.GNU-stack,"",@progbits
