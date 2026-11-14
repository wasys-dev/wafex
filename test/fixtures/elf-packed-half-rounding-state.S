# SPDX-License-Identifier: MIT
# Check F16C immediate rounding, Push/Pop restoration, and MXCSR control preservation.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -mf16c -nostdlib -static-pie \
#   -Wl,--build-id=none test/fixtures/elf-packed-half-rounding-state.S \
#   -o /tmp/elf-packed-half-rounding-state

.section .rodata
.balign 16
halfway_f32:
  .long 0x3f801000, 0xbf801000, 0x3f801000, 0xbf801000
half_values:
  .quad 0xfc007c00bc003c00
expected_f32:
  .long 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000
mxcsr_down:
  .long 0x00003f80
mxcsr_precision_unmasked:
  .long 0x00002f80 # Round down; all exceptions masked except precision.
mxcsr_up:
  .long 0x00005f80 # All exceptions masked, round upward.

.macro CHECK_CONVERSION mode, expected
  movups halfway_f32(%rip), %xmm0
  vcvtps2ph $\mode, %xmm0, %xmm1
  movq %xmm1, %rax
  movabs $\expected, %rdx
  cmp %rdx, %rax
  jne .Lfail

  # The instruction's immediate overrides RC only for this conversion. Its
  # temporary Push/Pop must leave the guest MXCSR control bits untouched.
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0xffc0, %eax
  cmp $0x3f80, %eax
  jne .Lfail
.endm

.section .text
.global _start
.type _start,@function
_start:
  # Install an SA_SIGINFO handler so the #XM path can resume after the
  # immediate-rounded conversion without executing its matching Pop.
  lea sigfpe_handler(%rip), %rax
  movq %rax, signal_action(%rip)
  lea sigreturn_restorer(%rip), %rax
  movq %rax, signal_action+16(%rip)
  mov $13, %eax
  mov $8, %edi
  lea signal_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne .Lfail

  ldmxcsr mxcsr_down(%rip)

  # The four f32 inputs are ties between adjacent half values. They distinguish
  # nearest, toward -infinity, toward +infinity, and toward-zero.
  CHECK_CONVERSION 0, 0xbc003c00bc003c00
  CHECK_CONVERSION 1, 0xbc013c00bc013c00
  CHECK_CONVERSION 2, 0xbc003c01bc003c01
  CHECK_CONVERSION 3, 0xbc003c00bc003c00

  # Bit 2 selects MXCSR.RC instead of the immediate. MXCSR remains set to down.
  CHECK_CONVERSION 4, 0xbc013c00bc013c00

  # Widen four normal half values without changing the surrounding MXCSR.
  movq half_values(%rip), %xmm2
  vcvtph2ps %xmm2, %xmm0
  movdqu expected_f32(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0xffc0, %eax
  cmp $0x3f80, %eax
  jne .Lfail

  # The temporary RC=nearest is abandoned by the unmasked PE. The handler
  # skips that instruction and edits only saved MXCSR's PE mask/status bits,
  # retaining guest RC=down. The first resumed conversion must use that RC.
  ldmxcsr mxcsr_precision_unmasked(%rip)
  movups halfway_f32(%rip), %xmm0
  movl $6, expected_si_code(%rip) # FPE_FLTRES
  lea .Lafter_unmasked(%rip), %rax
  movq %rax, resume_ip(%rip)
.global half_unmasked_fault
half_unmasked_fault:
  vcvtps2ph $0, %xmm0, %xmm1
.Lafter_unmasked:
  cmpl $1, handled_count(%rip)
  jne .Lfail
  cmpl $0, failure(%rip)
  jne .Lfail

  # Do not reload MXCSR here: it would refresh private RC and hide a stale
  # PushRoundingMode token. Down differs from the faulting immediate's nearest.
  movups halfway_f32(%rip), %xmm0
  vcvtps2ph $4, %xmm0, %xmm1
  movq %xmm1, %rax
  movabs $0xbc013c00bc013c00, %rdx
  cmp %rdx, %rax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0xffc0, %eax
  cmp $0x3f80, %eax
  jne .Lfail

  # Explicitly update MXCSR afterward and verify the new round-up behavior.
  ldmxcsr mxcsr_up(%rip)
  movups halfway_f32(%rip), %xmm0
  vcvtps2ph $4, %xmm0, %xmm1
  movq %xmm1, %rax
  movabs $0xbc003c01bc003c01, %rdx
  cmp %rdx, %rax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0xffc0, %eax
  cmp $0x5f80, %eax
  jne .Lfail

  xor %edi, %edi
  jmp .Lexit
.Lfail:
  mov $1, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start

.type sigfpe_handler,@function
sigfpe_handler:
  incl handled_count(%rip)
  movl 8(%rsi), %eax
  cmpl expected_si_code(%rip), %eax
  jne .Lhandler_bad_code

  # fpregs points at the saved FXSAVE state; MXCSR is at offset 24. Mask PE
  # and clear its sticky bit so the resumed tie conversion is non-faulting,
  # while leaving the saved RC (round down) untouched.
  movq 224(%rdx), %rax # ucontext_t.uc_mcontext.fpregs
  testq %rax, %rax
  je .Lhandler_bad_fpstate
  andl $0xffffffdf, 24(%rax)
  orl $0x1000, 24(%rax)
  jmp .Lhandler_resume

.Lhandler_bad_fpstate:
  movl $1, failure(%rip)
  jmp .Lhandler_resume
.Lhandler_bad_code:
  movl $1, failure(%rip)
.Lhandler_resume:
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

.bss
.balign 4
observed_mxcsr:
  .zero 4
failure:
  .zero 4
handled_count:
  .zero 4
expected_si_code:
  .zero 4
resume_ip:
  .zero 8

.section .data
.balign 8
signal_action:
  .quad 0 # handler, filled with a RIP-relative address at startup
  .quad 0x04000004 # SA_RESTORER | SA_SIGINFO
  .quad 0 # restorer, filled with a RIP-relative address at startup
  .quad 0 # sigset_t

.section .note.GNU-stack,"",@progbits
