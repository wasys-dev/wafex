# SPDX-License-Identifier: MIT
# XRSTOR must leave components outside EDX:EAX untouched. Requested
# components with a clear XSTATE_BV bit are initialized instead of restored.

.equ SYS_write, 1
.equ SYS_exit, 60

.section .data
.balign 64
xsave_area:
  .zero 1024
cw_image:
  .word 0x077f
cw_current:
  .word 0x0b7f
cw_expected:
  .word 0
cw_observed:
  .word 0
mxcsr_image:
  .long 0x1f80
mxcsr_current:
  .long 0x3f80
mxcsr_observed:
  .long 0
.balign 16
xmm_image:
  .quad 0x1020304050607080, 0x90a0b0c0d0e0f001
xmm_current:
  .quad 0x1122334455667788, 0x99aabbccddeeff00
xmm_observed:
  .zero 16
xmm_zero:
  .zero 16

.section .rodata
success_token:
  .ascii "XRSTOR_REQUEST_MASK_OK\n"
.set success_token_len, .-success_token

.section .text
.global _start
.type _start,@function
_start:
  # Require OS-enabled XSAVE and x87/SSE state. This fixture does not require
  # AVX, though it may run on hosts that enable it.
  movl $1, %eax
  cpuid
  andl $0x0c000000, %ecx
  cmpl $0x0c000000, %ecx
  jne .Lunsupported
  xorl %ecx, %ecx
  xgetbv
  andl $3, %eax
  cmpl $3, %eax
  jne .Lunsupported

  # Save a present x87+SSE image with distinct values in both components.
  fninit
  fldcw cw_image(%rip)
  ldmxcsr mxcsr_image(%rip)
  movdqu xmm_image(%rip), %xmm0
  movl $3, %eax
  xorl %edx, %edx
  xsave64 xsave_area(%rip)
  movl xsave_area+512(%rip), %eax
  andl $3, %eax
  cmpl $3, %eax
  jne .Lfail

  # Request x87 only. Restore its present image, but leave current SSE and
  # MXCSR values untouched even though the image contains different values.
  fldcw cw_current(%rip)
  ldmxcsr mxcsr_current(%rip)
  movdqu xmm_current(%rip), %xmm0
  movl $1, %eax
  xorl %edx, %edx
  xrstor64 xsave_area(%rip)
  fnstcw cw_observed(%rip)
  movzwl cw_image(%rip), %ecx
  cmpw cw_observed(%rip), %cx
  jne .Lfail
  stmxcsr mxcsr_observed(%rip)
  movl mxcsr_current(%rip), %ecx
  cmpl mxcsr_observed(%rip), %ecx
  jne .Lfail
  movdqu %xmm0, xmm_observed(%rip)
  movdqu xmm_current(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %ecx
  cmpl $0xffff, %ecx
  jne .Lfail

  # Request SSE only. Restore its present image and MXCSR, while preserving
  # the current x87 control word.
  fldcw cw_current(%rip)
  ldmxcsr mxcsr_current(%rip)
  movdqu xmm_current(%rip), %xmm0
  movl $2, %eax
  xorl %edx, %edx
  xrstor64 xsave_area(%rip)
  fnstcw cw_observed(%rip)
  movzwl cw_current(%rip), %ecx
  cmpw cw_observed(%rip), %cx
  jne .Lfail
  stmxcsr mxcsr_observed(%rip)
  movl mxcsr_image(%rip), %ecx
  cmpl mxcsr_observed(%rip), %ecx
  jne .Lfail
  movdqu %xmm0, xmm_observed(%rip)
  movdqu xmm_image(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %ecx
  cmpl $0xffff, %ecx
  jne .Lfail

  # With RFBM=0, even present image components must leave current state alone.
  fldcw cw_current(%rip)
  ldmxcsr mxcsr_current(%rip)
  movdqu xmm_current(%rip), %xmm0
  xorl %eax, %eax
  xorl %edx, %edx
  xrstor64 xsave_area(%rip)
  fnstcw cw_observed(%rip)
  movzwl cw_current(%rip), %ecx
  cmpw cw_observed(%rip), %cx
  jne .Lfail
  stmxcsr mxcsr_observed(%rip)
  movl mxcsr_current(%rip), %ecx
  cmpl mxcsr_observed(%rip), %ecx
  jne .Lfail
  movdqu %xmm0, xmm_observed(%rip)
  movdqu xmm_current(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %ecx
  cmpl $0xffff, %ecx
  jne .Lfail

  # If SSE is requested but its XSTATE_BV bit is clear, initialize SSE while
  # retaining unrequested x87 state. Stale bytes in the image are ignored.
  andl $~2, xsave_area+512(%rip)
  fldcw cw_current(%rip)
  ldmxcsr mxcsr_image(%rip)
  movdqu xmm_current(%rip), %xmm0
  movl $2, %eax
  xorl %edx, %edx
  xrstor64 xsave_area(%rip)
  fnstcw cw_observed(%rip)
  movzwl cw_current(%rip), %ecx
  cmpw cw_observed(%rip), %cx
  jne .Lfail
  stmxcsr mxcsr_observed(%rip)
  cmpl $0x1f80, mxcsr_observed(%rip)
  jne .Lfail
  movdqu %xmm0, xmm_observed(%rip)
  movdqu xmm_zero(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %ecx
  cmpl $0xffff, %ecx
  jne .Lfail

  # Likewise, a requested x87 component with a clear state bit is initialized,
  # while the unrequested SSE component remains current.
  andl $~1, xsave_area+512(%rip)
  fldcw cw_current(%rip)
  ldmxcsr mxcsr_current(%rip)
  movdqu xmm_current(%rip), %xmm0
  movl $1, %eax
  xorl %edx, %edx
  xrstor64 xsave_area(%rip)
  fnstcw cw_observed(%rip)
  cmpw $0x037f, cw_observed(%rip)
  jne .Lfail
  stmxcsr mxcsr_observed(%rip)
  movl mxcsr_current(%rip), %ecx
  cmpl mxcsr_observed(%rip), %ecx
  jne .Lfail
  movdqu %xmm0, xmm_observed(%rip)
  movdqu xmm_current(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %ecx
  cmpl $0xffff, %ecx
  jne .Lfail

  movl $SYS_write, %eax
  movl $1, %edi
  leaq success_token(%rip), %rsi
  movl $success_token_len, %edx
  syscall
  testq %rax, %rax
  js .Lfail
  movl $7, %edi
  jmp .Lexit

.Lunsupported:
  movl $77, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $SYS_exit, %eax
  syscall
  ud2
