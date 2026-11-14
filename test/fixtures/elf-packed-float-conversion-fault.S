# SPDX-License-Identifier: MIT
# Exercise unmasked SIMD conversion exceptions. The default tests CVTPD2PS
# invalid; set TEST_WIDEN=1 to test CVTPS2PD invalid. For narrow conversions,
# TEST_KIND selects invalid (0), denormal (1), overflow (2), underflow (3), or
# precision (4), exact tiny underflow (5), cross-lane IE/DE (6), or
# cross-lane overflow/precision (7). Widening also supports denormal (1).
# Native runs are expected to terminate with SIGFPE at the conversion.
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-packed-float-conversion-fault.S \
#   -o /tmp/elf-packed-float-conversion-fault

#ifndef TEST_WIDEN
#define TEST_WIDEN 0
#endif
#ifndef TEST_KIND
#define TEST_KIND 0
#endif

#if TEST_WIDEN
  #if TEST_KIND == 0
    #define TEST_MXCSR 0x00001f00
    #define INPUT32_LANE0 0x7f812345
  #elif TEST_KIND == 1
    #define TEST_MXCSR 0x00001e80
    #define INPUT32_LANE0 0x00000001
  #else
    #error "CVTPS2PD only raises invalid or denormal operand for these inputs"
  #endif
#else
  #if TEST_KIND == 0
    #define TEST_MXCSR 0x00001f00
    #define INPUT64_LANE0 0x7ff0123456789abc
  #elif TEST_KIND == 1
    #define TEST_MXCSR 0x00001e80
    #define INPUT64_LANE0 0x0000000000000001
  #elif TEST_KIND == 2
    #define TEST_MXCSR 0x00001b80
    #define INPUT64_LANE0 0x47f0000000000000
  #elif TEST_KIND == 3
    #define TEST_MXCSR 0x00001780
    #define INPUT64_LANE0 0x36a8000000000000
  #elif TEST_KIND == 4
    #define TEST_MXCSR 0x00000f80
    #define INPUT64_LANE0 0x3ff0000010000000
  #elif TEST_KIND == 5
    #define TEST_MXCSR 0x00001780
    #define INPUT64_LANE0 0x3800000000000000
  #elif TEST_KIND == 6
    #define TEST_MXCSR 0x00001f00
    #define INPUT64_LANE0 0x7ff0123456789abc
    #define INPUT64_LANE1 0x0000000000000001
  #elif TEST_KIND == 7
    #define TEST_MXCSR 0x00001b80
    #define INPUT64_LANE0 0x47f0000000000000
    #define INPUT64_LANE1 0x3ff0000010000000
  #else
    #error "Unsupported packed conversion exception test kind"
  #endif
#endif

#ifndef INPUT64_LANE1
#define INPUT64_LANE1 0x3ff0000000000000
#endif

.section .rodata
.balign 16
mxcsr_unmasked:
  .long TEST_MXCSR
#if TEST_WIDEN
source_vector:
  .long INPUT32_LANE0, 0x3f800000, 0, 0
#else
source_vector:
  .quad INPUT64_LANE0, INPUT64_LANE1
#endif

.section .text
.global _start
.type _start,@function
_start:
  ldmxcsr mxcsr_unmasked(%rip)
  movdqu source_vector(%rip), %xmm0
#if TEST_WIDEN
.global packed_float_widen_fault
packed_float_widen_fault:
  cvtps2pd %xmm0, %xmm0
#else
.global packed_float_narrow_fault
packed_float_narrow_fault:
  cvtpd2ps %xmm0, %xmm0
#endif

  # Reaching this point means the unmasked exception check was missed.
  mov $1, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
