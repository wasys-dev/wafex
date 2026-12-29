# SPDX-License-Identifier: MIT
# Native Linux x86-64 oracle verifying that pre-#XM integer EFLAGS (CF/ZF/SF/OF)
# remain intact in SIGFPE ucontext.uc_mcontext.gregs[REG_EFL] across unmasked
# SSE exceptions (divss/addss/mulss+addss/ucomiss/cvtpd2ps) even when a later
# instruction unconditionally overwrites EFLAGS.
# Placed outside elf-native-*.S because test/run-elf.mjs supports write/exit only.
.global _start
.text

.equ SIGFPE, 8
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ RT_SIGACTION, 13
.equ RT_SIGRETURN, 15
.equ WRITE, 1
.equ EXIT, 60
.equ UCONTEXT_RIP, 168
.equ UCONTEXT_EFL, 176
.equ EFL_MASK, 0x8c1 # OF(11) | SF(7) | ZF(6) | CF(0)

.macro ARM_TRAP expect_efl, resume_label
  movl $\expect_efl, expected_efl(%rip)
  lea \resume_label(%rip), %r10
  mov %r10, resume_rip(%rip)
.endm

_start:
  lea sigfpe_handler(%rip), %rax
  mov %rax, sigfpe_action(%rip)
  movq $SA_SIGINFO_RESTORER, sigfpe_action+8(%rip)
  lea signal_restorer(%rip), %rax
  mov %rax, sigfpe_action+16(%rip)
  movq $0, sigfpe_action+24(%rip)

  mov $RT_SIGACTION, %rax
  mov $SIGFPE, %rdi
  lea sigfpe_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10
  syscall
  test %rax, %rax
  js .Lfail

  # Case 1: cmp (1 < 2 -> CF=1, SF=1, ZF=0, OF=0 -> 0x81) -> unmasked divss 1/0 (#XM) -> cmp overwrites
  ARM_TRAP 0x081, .Lr1
  ldmxcsr mxcsr_unmask_zm(%rip)
  movss f32_one(%rip), %xmm0
  movss f32_zero(%rip), %xmm1
  mov $1, %r8d
  mov $2, %r9d
  cmp %r9d, %r8d
  divss %xmm1, %xmm0
.Lr1:
  xor %eax, %eax

  # Case 2: cmp (5 == 5 -> ZF=1 -> 0x40) -> unmasked addss (inexact, PM=0) -> cmp overwrites
  ARM_TRAP 0x040, .Lr2
  ldmxcsr mxcsr_unmask_pm(%rip)
  movss f32_one(%rip), %xmm0
  movss f32_tiny(%rip), %xmm1
  mov $5, %r8d
  cmp %r8d, %r8d
  addss %xmm1, %xmm0
.Lr2:
  xor %eax, %eax

  # Case 3: sub (INT32_MIN - 1 -> OF=1, CF=0, SF=0, ZF=0 -> 0x800) -> mulss+addss (PM=0) -> cmov -> cmp
  ARM_TRAP 0x800, .Lr3
  ldmxcsr mxcsr_unmask_pm(%rip)
  movss f32_a(%rip), %xmm0
  movss f32_c(%rip), %xmm1
  mov $0x80000000, %r8d
  mov $1, %r9d
  sub %r9d, %r8d
  mulss f32_b(%rip), %xmm0
  addss %xmm0, %xmm1
.Lr3:
  cmovb %r8d, %r9d
  xor %eax, %eax

  # Case 4: cmp (0 - 1 -> CF=1, SF=1 -> 0x81) -> unmasked cvtpd2ps (inexact, PM=0) -> xor overwrites
  ARM_TRAP 0x081, .Lr4
  ldmxcsr mxcsr_unmask_pm(%rip)
  movdqu pd_inexact(%rip), %xmm0
  mov $0, %r8d
  mov $1, %r9d
  cmp %r9d, %r8d
  cvtpd2ps %xmm0, %xmm1
.Lr4:
  xor %eax, %eax

  # Case 5: cmp (1 < 2 -> 0x81) -> unmasked ucomiss sNaN (IM=0) -> xor overwrites
  ARM_TRAP 0x081, .Lr5
  ldmxcsr mxcsr_unmask_im(%rip)
  movss f32_snan(%rip), %xmm0
  movss f32_one(%rip), %xmm1
  mov $1, %r8d
  mov $2, %r9d
  cmp %r9d, %r8d
  ucomiss %xmm1, %xmm0
.Lr5:
  xor %eax, %eax

  ldmxcsr mxcsr_default(%rip)

  cmpl $5, handler_count(%rip)
  jne .Lfail
  cmpl $0, handler_failed(%rip)
  jne .Lfail

  mov $WRITE, %rax
  mov $1, %rdi
  lea msg(%rip), %rsi
  mov $21, %rdx
  syscall
  xor %edi, %edi
  mov $EXIT, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $EXIT, %eax
  syscall

.balign 16
sigfpe_handler:
  incl handler_count(%rip)
  mov UCONTEXT_EFL(%rdx), %rax
  and $EFL_MASK, %eax
  cmpl expected_efl(%rip), %eax
  je .Lsig_ok
  movl $1, handler_failed(%rip)
.Lsig_ok:
  mov resume_rip(%rip), %rax
  mov %rax, UCONTEXT_RIP(%rdx)
  ret

.balign 16
signal_restorer:
  mov $RT_SIGRETURN, %eax
  syscall

.section .bss
.balign 16
sigfpe_action:
  .skip 32
resume_rip:
  .quad 0
expected_efl:
  .long 0
handler_count:
  .long 0
handler_failed:
  .long 0

.section .rodata
.balign 16
mxcsr_default:
  .long 0x1f80
mxcsr_unmask_im:
  .long 0x1f00
mxcsr_unmask_zm:
  .long 0x1d80
mxcsr_unmask_pm:
  .long 0x0f80
f32_zero:
  .long 0x00000000
f32_one:
  .long 0x3f800000
f32_tiny:
  .long 0x33800000
f32_a:
  .long 0x3f800001
f32_b:
  .long 0x3f800003
f32_c:
  .long 0x00000000
f32_snan:
  .long 0x7f800001
.balign 16
pd_inexact:
  .quad 0x47effffff0000000, 0

msg:
  .ascii "BRANCHFOLD_XM_EFL_OK\n"
