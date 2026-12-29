# SPDX-License-Identifier: MIT
# Build with one TEST_* define. The runner seeds the input registers, then
# checks that a faulting atomic preserves its pre-instruction register state.
.global _start
.global fault_site
.text
_start:
  stc
  setc %cl
#if defined(TEST_CMPXCHG8)
  mov %rbp, %rax
fault_site:
  lock cmpxchgb %bl, (%r13)
#elif defined(TEST_CMPXCHG16)
  mov %rbp, %rax
fault_site:
  lock cmpxchgw %bx, (%r13)
#elif defined(TEST_CMPXCHG32)
  mov %rbp, %rax
fault_site:
  lock cmpxchgl %ebx, (%r13)
#elif defined(TEST_CMPXCHG64)
  mov %rbp, %rax
fault_site:
  lock cmpxchgq %rbx, (%r13)
#elif defined(TEST_CMPXCHG8B)
  mov %rbp, %rax
  mov %rsi, %rdx
fault_site:
  lock cmpxchg8b (%r13)
#elif defined(TEST_CMPXCHG16B)
  mov %rbp, %rax
  mov %rsi, %rdx
fault_site:
  lock cmpxchg16b (%r13)
#elif defined(TEST_XCHG)
  mov %rbp, %rbx
fault_site:
  xchg %rbx, (%r13)
#elif defined(TEST_XADD)
  mov %rbp, %rbx
fault_site:
  lock xaddq %rbx, (%r13)
#else
#error Select one atomic fault-state case
#endif
  ud2
.section .note.GNU-stack,"",@progbits
