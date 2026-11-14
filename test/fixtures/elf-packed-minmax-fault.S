# SPDX-License-Identifier: MIT
# Verify packed MIN/MAX #XM delivery and that the legacy destination remains
# unchanged when masked invalid or denormal exceptions are unmasked.
#ifndef PACKED_MINMAX_FAULT_CASE
#define PACKED_MINMAX_FAULT_CASE 0
#endif

.section .text
.global _start
.type _start,@function
_start:
  # Install an SA_SIGINFO handler so the interrupted XMM0 value and si_code
  # can be checked before returning to the instruction after the fault.
  mov $13, %eax
  mov $8, %edi
  lea signal_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne fail

#if PACKED_MINMAX_FAULT_CASE == 0
  ldmxcsr mxcsr_invalid_unmasked(%rip)
  movaps invalid_source1(%rip), %xmm0
  movaps invalid_source2(%rip), %xmm1
  movl $7, expected_si_code(%rip)
  lea after_invalid(%rip), %rax
  movq %rax, resume_ip(%rip)
.global fault_site
fault_site:
  minps %xmm1, %xmm0
after_invalid:
#elif PACKED_MINMAX_FAULT_CASE == 1
  ldmxcsr mxcsr_denormal_unmasked(%rip)
  movaps denormal_source1(%rip), %xmm0
  movaps denormal_source2(%rip), %xmm1
  movl $5, expected_si_code(%rip)
  lea after_denormal(%rip), %rax
  movq %rax, resume_ip(%rip)
.global fault_site
fault_site:
  maxps %xmm1, %xmm0
after_denormal:
#else
#error Unsupported PACKED_MINMAX_FAULT_CASE
#endif

  cmpl $0, failure(%rip)
  jne fail
  xor %edi, %edi
  jmp exit

fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall

.type sigfpe_handler,@function
sigfpe_handler:
  # Read the interrupted XMM0 from the FXSAVE image in the supplied ucontext;
  # the handler's own XMM registers are caller-saved and are not the guest state.
  movq 224(%rdx), %rax # ucontext_t.uc_mcontext.fpregs
  testq %rax, %rax
  je handler_fail
  movq 160(%rax), %r8 # _libc_fpstate._xmm[0].element[0]
  movq %r8, saved_xmm0(%rip)
  movq 168(%rax), %r8
  movq %r8, saved_xmm0+8(%rip)
  movl 8(%rsi), %eax
  cmpl expected_si_code(%rip), %eax
  jne handler_fail
  movl saved_xmm0+0(%rip), %eax
  cmpl expected_xmm0+0(%rip), %eax
  jne handler_fail
  movl saved_xmm0+4(%rip), %eax
  cmpl expected_xmm0+4(%rip), %eax
  jne handler_fail
  movl saved_xmm0+8(%rip), %eax
  cmpl expected_xmm0+8(%rip), %eax
  jne handler_fail
  movl saved_xmm0+12(%rip), %eax
  cmpl expected_xmm0+12(%rip), %eax
  jne handler_fail
  jmp handler_resume
handler_fail:
  movl $1, failure(%rip)
handler_resume:
  # x86-64 ucontext_t.uc_mcontext.gregs[REG_RIP] is at byte offset 168.
  movq resume_ip(%rip), %rax
  movq %rax, 168(%rdx)
  ret
.size sigfpe_handler, .-sigfpe_handler

.type sigreturn_restorer,@function
sigreturn_restorer:
  mov $15, %eax
  syscall
  ud2
.size sigreturn_restorer, .-sigreturn_restorer

.section .data
.balign 16
signal_action:
  .quad sigfpe_handler
  .quad 0x04000004 # SA_RESTORER | SA_SIGINFO
  .quad sigreturn_restorer
  .quad 0 # sigset_t

mxcsr_invalid_unmasked:
  .long 0x00001f00 # IM=0, all other SIMD exceptions masked.
mxcsr_denormal_unmasked:
  .long 0x00001e80 # DM=0, all other SIMD exceptions masked.
expected_si_code:
  .long 0
failure:
  .long 0
resume_ip:
  .quad 0

.balign 16
saved_xmm0:
  .zero 16
expected_xmm0:
#if PACKED_MINMAX_FAULT_CASE == 0
  .long 0x7fc00001, 0x40000000, 0x40400000, 0x40800000
#else
  .long 0x00000001, 0x40000000, 0x40400000, 0x40800000
#endif
invalid_source1:
  .long 0x7fc00001, 0x40000000, 0x40400000, 0x40800000
invalid_source2:
  .long 0, 0, 0, 0
denormal_source1:
  .long 0x00000001, 0x40000000, 0x40400000, 0x40800000
denormal_source2:
  .long 0, 0, 0, 0

.section .note.GNU-stack,"",@progbits
