# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start,@function
_start:
  # Fast inline FADD at PC=53/RN: exact tie rounds to 1.0, PE is sticky,
  # C1 remains clear, and FADDp leaves only the destination stack tag set.
  fninit
  fldcw pc53_rn(%rip)
  fldl one(%rip)
  fldl half_ulp(%rip)
  faddp %st, %st(1)
  fxsave64 fxstate(%rip)
  fstl result(%rip)
  movq result(%rip), %rax
  movabs $0x3ff0000000000000, %rcx
  cmpq %rcx, %rax
  jne fail_fast_result
  cmpb $0x80, fxstate+4(%rip)
  jne fail_fast_ftw
  movzwl fxstate+2(%rip), %eax
  testl $0x0020, %eax
  jz fail_fast_pe
  testl $0x0200, %eax
  jnz fail_fast_c1
  andl $0x3800, %eax
  cmpl $0x3800, %eax
  jne fail_fast_top
  fstp %st(0)
  fxsave64 fxstate(%rip)
  cmpb $0, fxstate+4(%rip)
  jne fail_fast_pop
  lea fast_pass(%rip), %rsi
  movl $fast_pass_len, %edx
  call write_line

  # Same FCW and same helper, but the tiny operand is outside the inline
  # helper's supported exponent range and must use the SoftFloat fallback.
  fninit
  fldcw pc53_rn(%rip)
  fldl one(%rip)
  fldl tiny_pow2(%rip)
  faddp %st, %st(1)
  fxsave64 fxstate(%rip)
  fstl result(%rip)
  movq result(%rip), %rax
  movabs $0x3ff0000000000000, %rcx
  cmpq %rcx, %rax
  jne fail_range_result
  cmpb $0x80, fxstate+4(%rip)
  jne fail_range_ftw
  movzwl fxstate+2(%rip), %eax
  testl $0x0020, %eax
  jz fail_range_pe
  testl $0x0200, %eax
  jnz fail_range_c1
  andl $0x3800, %eax
  cmpl $0x3800, %eax
  jne fail_range_top
  lea fallback_range_pass(%rip), %rsi
  movl $fallback_range_pass_len, %edx
  call write_line

  # PC=53/RU misses the RN-only fast helper. Verify the tie rounds upward,
  # sets PE and C1, and preserves the same single occupied stack slot.
  fninit
  fldcw pc53_ru(%rip)
  fldl one(%rip)
  fldl half_ulp(%rip)
  faddp %st, %st(1)
  fxsave64 fxstate(%rip)
  fstl result(%rip)
  movq result(%rip), %rax
  movabs $0x3ff0000000000001, %rcx
  cmpq %rcx, %rax
  jne fail_round_result
  cmpb $0x80, fxstate+4(%rip)
  jne fail_round_ftw
  movzwl fxstate+2(%rip), %eax
  testl $0x0020, %eax
  jz fail_round_pe
  testl $0x0200, %eax
  jz fail_round_c1
  andl $0x3800, %eax
  cmpl $0x3800, %eax
  jne fail_round_top
  lea fallback_round_pass(%rip), %rsi
  movl $fallback_round_pass_len, %edx
  call write_line

  lea all_pass(%rip), %rsi
  movl $all_pass_len, %edx
  call write_line
  xorl %edi, %edi
  jmp exit_now

fail_fast_result: lea fail_fast_result_msg(%rip), %rsi; movl $fail_fast_result_msg_len, %edx; jmp fail
fail_fast_ftw: lea fail_fast_ftw_msg(%rip), %rsi; movl $fail_fast_ftw_msg_len, %edx; jmp fail
fail_fast_pe: lea fail_fast_pe_msg(%rip), %rsi; movl $fail_fast_pe_msg_len, %edx; jmp fail
fail_fast_c1: lea fail_fast_c1_msg(%rip), %rsi; movl $fail_fast_c1_msg_len, %edx; jmp fail
fail_fast_top: lea fail_fast_top_msg(%rip), %rsi; movl $fail_fast_top_msg_len, %edx; jmp fail
fail_fast_pop: lea fail_fast_pop_msg(%rip), %rsi; movl $fail_fast_pop_msg_len, %edx; jmp fail
fail_range_result: lea fail_range_result_msg(%rip), %rsi; movl $fail_range_result_msg_len, %edx; jmp fail
fail_range_ftw: lea fail_range_ftw_msg(%rip), %rsi; movl $fail_range_ftw_msg_len, %edx; jmp fail
fail_range_pe: lea fail_range_pe_msg(%rip), %rsi; movl $fail_range_pe_msg_len, %edx; jmp fail
fail_range_c1: lea fail_range_c1_msg(%rip), %rsi; movl $fail_range_c1_msg_len, %edx; jmp fail
fail_range_top: lea fail_range_top_msg(%rip), %rsi; movl $fail_range_top_msg_len, %edx; jmp fail
fail_round_result: lea fail_round_result_msg(%rip), %rsi; movl $fail_round_result_msg_len, %edx; jmp fail
fail_round_ftw: lea fail_round_ftw_msg(%rip), %rsi; movl $fail_round_ftw_msg_len, %edx; jmp fail
fail_round_pe: lea fail_round_pe_msg(%rip), %rsi; movl $fail_round_pe_msg_len, %edx; jmp fail
fail_round_c1: lea fail_round_c1_msg(%rip), %rsi; movl $fail_round_c1_msg_len, %edx; jmp fail
fail_round_top: lea fail_round_top_msg(%rip), %rsi; movl $fail_round_top_msg_len, %edx; jmp fail

fail:
  call write_line
  movl $1, %edi
exit_now:
  movl $60, %eax
  syscall

write_line:
  movl $1, %eax
  movl $1, %edi
  syscall
  ret

.section .rodata
.align 8
pc53_rn: .word 0x027f
pc53_ru: .word 0x0a7f
.align 8
one: .quad 0x3ff0000000000000
half_ulp: .quad 0x3ca0000000000000
# 2^-500: ext80-normal after FLD m64, but outside the helper's [-400,400] range.
tiny_pow2: .quad 0x20b0000000000000

.macro line name, text
\name: .ascii "\text\n"
\name\()_len = . - \name
.endm
line fast_pass, "X87_FAST_PC53_TAG_PASS"
line fallback_range_pass, "X87_FALLBACK_RANGE_TAG_PASS"
line fallback_round_pass, "X87_FALLBACK_ROUNDING_FLAGS_PASS"
line all_pass, "X87_E2E_PASS"
line fail_fast_result_msg, "X87_FAIL_FAST_RESULT"
line fail_fast_ftw_msg, "X87_FAIL_FAST_FTW"
line fail_fast_pe_msg, "X87_FAIL_FAST_PE"
line fail_fast_c1_msg, "X87_FAIL_FAST_C1"
line fail_fast_top_msg, "X87_FAIL_FAST_TOP"
line fail_fast_pop_msg, "X87_FAIL_FAST_POP"
line fail_range_result_msg, "X87_FAIL_RANGE_RESULT"
line fail_range_ftw_msg, "X87_FAIL_RANGE_FTW"
line fail_range_pe_msg, "X87_FAIL_RANGE_PE"
line fail_range_c1_msg, "X87_FAIL_RANGE_C1"
line fail_range_top_msg, "X87_FAIL_RANGE_TOP"
line fail_round_result_msg, "X87_FAIL_ROUND_RESULT"
line fail_round_ftw_msg, "X87_FAIL_ROUND_FTW"
line fail_round_pe_msg, "X87_FAIL_ROUND_PE"
line fail_round_c1_msg, "X87_FAIL_ROUND_C1"
line fail_round_top_msg, "X87_FAIL_ROUND_TOP"

.section .bss
.align 16
fxstate: .skip 512
.align 8
result: .skip 8
.section .note.GNU-stack,"",@progbits
