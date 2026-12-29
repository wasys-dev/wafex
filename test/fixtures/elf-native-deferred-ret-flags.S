# SPDX-License-Identifier: MIT
# WasmIRProbe-compatible x86-64 oracle verifying deferred-return flag
# preservation (CF/PF/AF/ZF/SF/OF) across add/sub/cmpxchg/cpuid/rdtsc/call/ret
# and multi-block flag-liveness edges.
# Uses strictly write(1/2) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming in scripts/check-elf-reference.sh.
.global _start
.text

.equ WRITE, 1
.equ EXIT, 60
.equ EFL_MASK, 0x8d5 # OF(11)|SF(7)|ZF(6)|AF(4)|PF(2)|CF(0)

.macro CHECK_CASE id, got_reg, exp_imm
  movq $\id, %r12
  movq \got_reg, %r13
  movq $\exp_imm, %r14
  cmpq %r14, %r13
  jne .Lfail
.endm

_start:
  # Case 1: add with CF=1, AF=1, PF=1, ZF=1 -> 0x055 across ret
  mov $0xffffffffffffffff, %rdi
  mov $1, %rsi
  call .Lret_add64
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 1, %rax, 0x055

  # Case 2: sub with CF=1, AF=1, SF=1, PF=1 -> 0x095 across ret
  mov $0, %rdi
  mov $1, %rsi
  call .Lret_sub64
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 2, %rax, 0x095

  # Case 3: sub signed overflow (INT64_MIN - 1 -> OF=1, AF=1, PF=1 -> 0x814) across ret
  movq $0x8000000000000000, %rdi
  mov $1, %rsi
  call .Lret_sub64
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 3, %rax, 0x814

  # Case 4: sub followed by lock cmpxchg (success -> ZF=1, PF=1 -> 0x044) across ret
  lea cas_word(%rip), %rdx
  movq $0x1234, (%rdx)
  mov $0x1234, %rax
  mov $0x5678, %rsi
  call .Lret_cas
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 4, %rax, 0x044
  movq cas_word(%rip), %r13
  CHECK_CASE 5, %r13, 0x5678

  # Case 6: rdtsc does not clobber flags set by prior sub (0x095)
  mov $0, %rdi
  mov $1, %rsi
  call .Lret_sub_rdtsc
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 6, %rax, 0x095

  # Case 7: cpuid does not clobber flags set by prior add (0x055)
  mov $0xffffffffffffffff, %rdi
  mov $1, %rsi
  call .Lret_add_cpuid
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 7, %rax, 0x055

  # Case 8: 32-bit sub followed by ret (0x814: INT32_MIN - 1 -> OF=1, AF=1, PF=1)
  mov $0x80000000, %edi
  mov $1, %esi
  call .Lret_sub32
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 8, %rax, 0x814

  mov $WRITE, %eax
  mov $1, %edi
  lea ok_msg(%rip), %rsi
  mov $21, %edx
  syscall
  mov $EXIT, %eax
  xor %edi, %edi
  syscall

.Lret_add64:
  add %rsi, %rdi
  ret

.Lret_sub64:
  sub %rsi, %rdi
  ret

.Lret_sub32:
  sub %esi, %edi
  ret

.Lret_cas:
  lock cmpxchg %rsi, (%rdx)
  ret

.Lret_sub_rdtsc:
  sub %rsi, %rdi
  rdtsc
  ret

.Lret_add_cpuid:
  add %rsi, %rdi
  push %rbx
  mov $0, %eax
  cpuid
  pop %rbx
  ret

.Lfail:
  lea fail_buf+10(%rip), %rdi
  mov %r12, %rax
  call .Lfmt_hex64
  lea fail_buf+31(%rip), %rdi
  mov %r13, %rax
  call .Lfmt_hex64
  lea fail_buf+52(%rip), %rdi
  mov %r14, %rax
  call .Lfmt_hex64
  mov $WRITE, %eax
  mov $2, %edi
  lea fail_buf(%rip), %rsi
  mov $69, %edx
  syscall
  mov $EXIT, %eax
  mov $2, %edi
  syscall

.Lfmt_hex64:
  lea hex_digits(%rip), %r8
  mov $16, %ecx
.Lfmt_loop:
  rol $4, %rax
  mov %rax, %r9
  and $0xf, %r9
  movb (%r8,%r9,1), %r9b
  movb %r9b, (%rdi)
  inc %rdi
  dec %ecx
  jne .Lfmt_loop
  ret

.data
.align 16
cas_word:
  .quad 0
fail_buf:
  .ascii "FAIL case=0000000000000000 got=0000000000000000 exp=0000000000000000\n"
hex_digits:
  .ascii "0123456789abcdef"
ok_msg:
  .ascii "DEFERRED_RET_FLAG_OK\n"
