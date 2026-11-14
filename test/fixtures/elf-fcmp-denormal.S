// SPDX-License-Identifier: MIT
.global _start
.text
.macro CHECK_NAN_DENORM32 cmp, nan, denorm, nan_first
  ldmxcsr mxcsr_daz_off(%rip)
  .if \nan_first
    movl $\nan, %eax
    movd %eax, %xmm0
    movl $\denorm, %eax
    movd %eax, %xmm1
  .else
    movl $\denorm, %eax
    movd %eax, %xmm0
    movl $\nan, %eax
    movd %eax, %xmm1
  .endif
  \cmp %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x45, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jnz fail
.endm

.macro CHECK_NAN_DENORM64 cmp, nan, denorm, nan_first
  ldmxcsr mxcsr_daz_off(%rip)
  .if \nan_first
    movabs $\nan, %rax
    movq %rax, %xmm0
    movabs $\denorm, %rax
    movq %rax, %xmm1
  .else
    movabs $\denorm, %rax
    movq %rax, %xmm0
    movabs $\nan, %rax
    movq %rax, %xmm1
  .endif
  \cmp %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x45, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jnz fail
.endm

_start:
  ldmxcsr mxcsr_daz_off(%rip)
  movl $1, %eax
  movd %eax, %xmm0
  pxor %xmm1, %xmm1
  ucomiss %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x00, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jz fail

  ldmxcsr mxcsr_daz_off(%rip)
  movl $0x80000001, %eax
  movd %eax, %xmm0
  pxor %xmm1, %xmm1
  ucomiss %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x01, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jz fail

  ldmxcsr mxcsr_daz_on(%rip)
  movl $1, %eax
  movd %eax, %xmm0
  pxor %xmm1, %xmm1
  ucomiss %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x40, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jnz fail

  ldmxcsr mxcsr_daz_on(%rip)
  movl $0x80000001, %eax
  movd %eax, %xmm0
  pxor %xmm1, %xmm1
  ucomiss %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x40, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jnz fail

  ldmxcsr mxcsr_daz_off(%rip)
  movabs $1, %rax
  movq %rax, %xmm0
  pxor %xmm1, %xmm1
  ucomisd %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x00, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jz fail

  ldmxcsr mxcsr_daz_on(%rip)
  movabs $0x8000000000000001, %rax
  movq %rax, %xmm0
  pxor %xmm1, %xmm1
  ucomisd %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x40, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jnz fail

  ldmxcsr mxcsr_daz_off(%rip)
  movl $0x80000000, %eax
  movd %eax, %xmm0
  pxor %xmm1, %xmm1
  ucomiss %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x40, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jnz fail

  ldmxcsr mxcsr_daz_off(%rip)
  movl $0x3f800000, %eax
  movd %eax, %xmm0
  movl $0x40000000, %eax
  movd %eax, %xmm1
  ucomiss %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x01, %rax
  jne fail
  stmxcsr mxcsr_after(%rip)
  testl $0x02, mxcsr_after(%rip)
  jnz fail

  # Any NaN makes the compare unordered and suppresses a simultaneous DE,
  # regardless of signalling opcode or operand order. IE signalling remains
  # intentionally outside the FCmp IR contract.
  CHECK_NAN_DENORM32 ucomiss, 0x7fc00001, 0x00000001, 1
  CHECK_NAN_DENORM32 ucomiss, 0x7fc00001, 0x00000001, 0
  CHECK_NAN_DENORM32 ucomiss, 0x7f800001, 0x00000001, 1
  CHECK_NAN_DENORM32 ucomiss, 0x7f800001, 0x00000001, 0
  CHECK_NAN_DENORM32 comiss, 0x7fc00001, 0x00000001, 1
  CHECK_NAN_DENORM32 comiss, 0x7fc00001, 0x00000001, 0
  CHECK_NAN_DENORM32 comiss, 0x7f800001, 0x00000001, 1
  CHECK_NAN_DENORM32 comiss, 0x7f800001, 0x00000001, 0
  CHECK_NAN_DENORM64 ucomisd, 0x7ff8000000000001, 0x0000000000000001, 1
  CHECK_NAN_DENORM64 ucomisd, 0x7ff8000000000001, 0x0000000000000001, 0
  CHECK_NAN_DENORM64 ucomisd, 0x7ff0000000000001, 0x0000000000000001, 1
  CHECK_NAN_DENORM64 ucomisd, 0x7ff0000000000001, 0x0000000000000001, 0
  CHECK_NAN_DENORM64 comisd, 0x7ff8000000000001, 0x0000000000000001, 1
  CHECK_NAN_DENORM64 comisd, 0x7ff8000000000001, 0x0000000000000001, 0
  CHECK_NAN_DENORM64 comisd, 0x7ff0000000000001, 0x0000000000000001, 1
  CHECK_NAN_DENORM64 comisd, 0x7ff0000000000001, 0x0000000000000001, 0

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
mxcsr_daz_off:
  .long 0x00001f80
mxcsr_daz_on:
  .long 0x00001fc0
mxcsr_after:
  .long 0

.section .note.GNU-stack,"",@progbits
