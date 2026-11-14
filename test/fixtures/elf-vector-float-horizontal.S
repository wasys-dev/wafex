# SPDX-License-Identifier: MIT
#ifndef VECTOR_FLOAT_REDUCTION_UNMASKED_FAULT
#define VECTOR_FLOAT_REDUCTION_UNMASKED_FAULT 0
#endif

#ifndef VECTOR_FLOAT_DOT_REDUCTION_UNMASKED_FAULT
#define VECTOR_FLOAT_DOT_REDUCTION_UNMASKED_FAULT 0
#endif

#ifndef VECTOR_FLOAT_REDUCTION_MASKED_PE_PRIORITY_FAULT
#define VECTOR_FLOAT_REDUCTION_MASKED_PE_PRIORITY_FAULT 0
#endif

#ifndef VECTOR_FLOAT_REDUCTION_MASKED_OE_PRIORITY_FAULT
#define VECTOR_FLOAT_REDUCTION_MASKED_OE_PRIORITY_FAULT 0
#endif

#ifndef VECTOR_FLOAT_REDUCTION_UNMASKED_UE_PRIORITY_FAULT
#define VECTOR_FLOAT_REDUCTION_UNMASKED_UE_PRIORITY_FAULT 0
#endif

#if VECTOR_FLOAT_REDUCTION_UNMASKED_FAULT + VECTOR_FLOAT_DOT_REDUCTION_UNMASKED_FAULT + VECTOR_FLOAT_REDUCTION_MASKED_PE_PRIORITY_FAULT + \
    VECTOR_FLOAT_REDUCTION_MASKED_OE_PRIORITY_FAULT + VECTOR_FLOAT_REDUCTION_UNMASKED_UE_PRIORITY_FAULT > 1
#error Select at most one reduction fault case
#endif

#ifndef SKIP_3DNOW
#define SKIP_3DNOW 0
#endif

.global _start
.text

.macro CHECK_PS op, source1, source2, expected, result
  movaps \source1(%rip), %xmm0
  movaps \source2(%rip), %xmm1
  \op %xmm1, %xmm0
  movdqu %xmm0, \result(%rip)
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail
.endm

.macro CHECK_PD op, source1, source2, expected, result
  movapd \source1(%rip), %xmm0
  movapd \source2(%rip), %xmm1
  \op %xmm1, %xmm0
  movdqu %xmm0, \result(%rip)
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail
.endm

.macro CHECK_MXCSR expected
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  jne fail
.endm

_start:
  CHECK_PS haddps, ps_source1, ps_source2, ps_expected, ps_result
  CHECK_PD haddpd, pd_source1, pd_source2, pd_expected, pd_result
  CHECK_PS haddps, ps_zero_source1, ps_zero_source2, ps_zero_expected, ps_zero_result

  # NaN payloads are not required to match across native and Wasm arithmetic.
  # Check the result class for lane 0 and exact sums in the remaining lanes.
  movaps ps_nan_source1(%rip), %xmm0
  movaps ps_nan_source2(%rip), %xmm1
  haddps %xmm1, %xmm0
  movdqu %xmm0, ps_nan_result(%rip)
  movdqu ps_nan_expected(%rip), %xmm2
  pcmpeqd %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  and $0xfff0, %eax
  cmp $0xfff0, %eax
  jne fail
  movl ps_nan_result(%rip), %eax
  mov %eax, %ecx
  and $0x7f800000, %ecx
  cmp $0x7f800000, %ecx
  jne fail
  and $0x007fffff, %eax
  test %eax, %eax
  jz fail

  movapd pd_nan_source1(%rip), %xmm0
  movapd pd_nan_source2(%rip), %xmm1
  haddpd %xmm1, %xmm0
  movdqu %xmm0, pd_nan_result(%rip)
  movq pd_nan_result(%rip), %rax
  mov %rax, %rcx
  movabs $0x7ff0000000000000, %rdx
  and %rdx, %rcx
  cmp %rdx, %rcx
  jne fail
  movabs $0x000fffffffffffff, %rdx
  and %rdx, %rax
  test %rax, %rax
  jz fail
  movq pd_nan_result+8(%rip), %rax
  movabs $0x4014000000000000, %rdx
  cmp %rdx, %rax
  jne fail

  # The DPPS/DPPD reductions exercise the scalar VFAddV result and its
  # zero-extended result lanes.
  movaps dotps_source1(%rip), %xmm0
  movaps dotps_source2(%rip), %xmm1
  dpps $0xff, %xmm1, %xmm0
  movdqu %xmm0, dotps_result(%rip)
  movdqu dotps_expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail

  movapd dotpd_source1(%rip), %xmm0
  movapd dotpd_source2(%rip), %xmm1
  dppd $0x33, %xmm1, %xmm0
  movdqu %xmm0, dotpd_result(%rip)
  movdqu dotpd_expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail

  # Each horizontal instruction unions flags from its constituent scalar
  # additions while preserving the original MXCSR controls.
  ldmxcsr mxcsr_masked(%rip)
  movaps hadd_flags_de_pe_source1(%rip), %xmm0
  movaps hadd_flags_de_pe_source2(%rip), %xmm1
  haddps %xmm1, %xmm0
  CHECK_MXCSR 0x22

  # Separate pairs raise invalid and overflow. Overflow's own precision flag
  # is suppressed by the unmasked overflow priority only in the fault build;
  # with all exceptions masked, all three flags remain sticky.
  ldmxcsr mxcsr_masked(%rip)
  movaps hadd_flags_ie_oe_source1(%rip), %xmm0
  movaps hadd_flags_ie_oe_source2(%rip), %xmm1
  haddps %xmm1, %xmm0
  movaps %xmm0, hadd_flags_ie_oe_result(%rip)
  CHECK_MXCSR 0x29
  movl hadd_flags_ie_oe_result+4(%rip), %eax
  cmpl $0x7f800000, %eax
  jne fail
  movl hadd_flags_ie_oe_result+8(%rip), %eax
  cmpl $0x40400000, %eax
  jne fail
  movl hadd_flags_ie_oe_result+12(%rip), %eax
  cmpl $0x41400000, %eax
  jne fail

  # DPPS performs pairwise additions followed by one final scalar add. This
  # data raises IE in the upper pair and OE|PE in the lower pair.
  ldmxcsr mxcsr_masked(%rip)
  movaps dot_flags_ie_oe_source1(%rip), %xmm0
  movaps dot_flags_ie_oe_source2(%rip), %xmm1
  dpps $0xff, %xmm1, %xmm0
  movaps %xmm0, dot_flags_ie_oe_result(%rip)
  CHECK_MXCSR 0x29
  movl dot_flags_ie_oe_result(%rip), %eax
  movl %eax, %ecx
  andl $0x7f800000, %ecx
  cmpl $0x7f800000, %ecx
  jne fail
  andl $0x007fffff, %eax
  testl %eax, %eax
  jz fail

#if !SKIP_3DNOW
  # PFPNACC's MMX reduction uses an i64 VFAddP with two f32 lanes.
  movq mmx_dest(%rip), %mm0
  movq mmx_source(%rip), %mm1
  pfpnacc %mm1, %mm0
  movq %mm0, mmx_result(%rip)
  movabs $0x4110000040e00000, %rax
  cmp mmx_result(%rip), %rax
  jne fail
#endif

#if VECTOR_FLOAT_REDUCTION_UNMASKED_FAULT
  # IE is unmasked and OE is also unmasked in a sibling result lane. Native
  # HADDPS reports only IE (0x1b01), and faults before committing XMM0.
  ldmxcsr mxcsr_unmasked_ie_oe(%rip)
  movaps hadd_flags_ie_oe_source1(%rip), %xmm0
  movaps hadd_flags_ie_oe_source2(%rip), %xmm1
.global vector_float_reduction_fault_site
vector_float_reduction_fault_site:
  haddps %xmm1, %xmm0
  jmp fail
#elif VECTOR_FLOAT_DOT_REDUCTION_UNMASKED_FAULT
  # The selected products are exact; the pair sums raise IE and OE. The native
  # DPPS fault reports IE (0x1b01), before committing its architectural result.
  ldmxcsr mxcsr_unmasked_ie_oe(%rip)
  movaps dot_flags_ie_oe_source1(%rip), %xmm0
  movaps dot_flags_ie_oe_source2(%rip), %xmm1
.global vector_float_dot_reduction_fault_site
vector_float_dot_reduction_fault_site:
  dpps $0xff, %xmm1, %xmm0
  jmp fail
#elif VECTOR_FLOAT_REDUCTION_MASKED_PE_PRIORITY_FAULT
  # IE is unmasked and another HADDPS pair raises masked PE. The native fault
  # MXCSR is 0x1f01: the lower-priority masked PE flag is suppressed.
  ldmxcsr mxcsr_unmasked_ie(%rip)
  movaps hadd_flags_ie_pe_source1(%rip), %xmm0
  movaps hadd_flags_ie_pe_source2(%rip), %xmm1
.global vector_float_reduction_masked_pe_fault_site
vector_float_reduction_masked_pe_fault_site:
  haddps %xmm1, %xmm0
  jmp fail
#elif VECTOR_FLOAT_REDUCTION_MASKED_OE_PRIORITY_FAULT
  # IE is unmasked and sibling OE is masked. Native HADDPS records only IE
  # (0x1f01) and faults before the architectural destination is committed.
  ldmxcsr mxcsr_unmasked_ie(%rip)
  movaps hadd_flags_ie_oe_source1(%rip), %xmm0
  movaps hadd_flags_ie_oe_source2(%rip), %xmm1
.global vector_float_reduction_masked_oe_fault_site
vector_float_reduction_masked_oe_fault_site:
  haddps %xmm1, %xmm0
  jmp fail
#elif VECTOR_FLOAT_REDUCTION_UNMASKED_UE_PRIORITY_FAULT
  # IE and UE are unmasked. Native HADDPS records IE|DE (0x9703) and
  # suppresses the sibling underflow result status.
  ldmxcsr mxcsr_unmasked_ie_ue(%rip)
  movaps hadd_flags_ie_ue_source1(%rip), %xmm0
  movaps hadd_flags_ie_ue_source2(%rip), %xmm1
.global vector_float_reduction_unmasked_ue_fault_site
vector_float_reduction_unmasked_ue_fault_site:
  haddps %xmm1, %xmm0
  jmp fail
#else
  xor %edi, %edi
  jmp done
#endif
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
ps_source1:
  .long 0x3f800000, 0x40000000, 0x40800000, 0x41000000
ps_source2:
  .long 0x41800000, 0x42000000, 0x42800000, 0x43000000
ps_expected:
  .long 0x40400000, 0x41400000, 0x42400000, 0x43400000
ps_result:
  .zero 16

pd_source1:
  .quad 0x3ff0000000000000, 0x4000000000000000
pd_source2:
  .quad 0x4010000000000000, 0x4020000000000000
pd_expected:
  .quad 0x4008000000000000, 0x4028000000000000
pd_result:
  .zero 16

# -0 + -0 remains -0. The mixed-sign zero pair follows the active rounding mode.
ps_zero_source1:
  .long 0x80000000, 0x80000000, 0x80000000, 0x00000000
ps_zero_source2:
  .long 0x00000000, 0x00000000, 0x80000000, 0x00000000
ps_zero_expected:
  .long 0x80000000, 0x00000000, 0x00000000, 0x00000000
ps_zero_result:
  .zero 16

ps_nan_source1:
  .long 0x7fc12345, 0x3f800000, 0x40000000, 0x40400000
ps_nan_source2:
  .long 0x40800000, 0x40a00000, 0x40c00000, 0x40e00000
ps_nan_expected:
  .long 0, 0x40a00000, 0x41100000, 0x41500000
ps_nan_result:
  .zero 16

pd_nan_source1:
  .quad 0x7ff8000000001234, 0x3ff0000000000000
pd_nan_source2:
  .quad 0x4000000000000000, 0x4008000000000000
pd_nan_result:
  .zero 16

dotps_source1:
  .long 0xbf800000, 0x40000000, 0xc0400000, 0x40800000
dotps_source2:
  .long 0x40a00000, 0xc0c00000, 0x40e00000, 0xc1000000
dotps_expected:
  .long 0xc28c0000, 0xc28c0000, 0xc28c0000, 0xc28c0000
dotps_result:
  .zero 16

dotpd_source1:
  .quad 0x4000000000000000, 0x4008000000000000
dotpd_source2:
  .quad 0x4010000000000000, 0x4014000000000000
dotpd_expected:
  .quad 0x4037000000000000, 0x4037000000000000
dotpd_result:
  .zero 16

.balign 16
hadd_flags_de_pe_source1:
  .long 0x00000001, 0x00000000, 0x3f800000, 0x33800000
hadd_flags_de_pe_source2:
  .long 0, 0, 0, 0

hadd_flags_ie_oe_source1:
  .long 0x7f800001, 0, 0x7f7fffff, 0x7f7fffff
hadd_flags_ie_oe_source2:
  .long 0x3f800000, 0x40000000, 0x40800000, 0x41000000
hadd_flags_ie_oe_result:
  .zero 16

dot_flags_ie_oe_source1:
  .long 0x7f7fffff, 0x7f7fffff, 0x7f800000, 0xff800000
dot_flags_ie_oe_source2:
  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000
dot_flags_ie_oe_result:
  .zero 16

hadd_flags_ie_pe_source1:
  .long 0x7f800001, 0, 0x3f800000, 0x3f800000
hadd_flags_ie_pe_source2:
  .long 0, 0, 0x33800000, 0

hadd_flags_ie_ue_source1:
  .long 0x7f800001, 0, 0x00000001, 0x00000001
hadd_flags_ie_ue_source2:
  .long 0, 0, 0, 0

.balign 4
mxcsr_masked:
  .long 0x00001f80
mxcsr_unmasked_ie_oe:
  .long 0x00001b00
mxcsr_unmasked_ie:
  .long 0x00001f00
mxcsr_unmasked_ie_ue:
  .long 0x00009700
mxcsr_result:
  .long 0

.balign 8
mmx_dest:
  .long 0x41200000, 0x40400000
mmx_source:
  .long 0x40800000, 0x40a00000
mmx_result:
  .quad 0

.section .note.GNU-stack,"",@progbits
