# SPDX-License-Identifier: MIT
# WasmIRProbe-compatible x86-64 + SSE2 oracle for ScalarLoopOps burst loops:
#   - Forward/backward dual-stream SSE2 copy (cmp ptr,end jb/ja & cmp end,ptr ja/jb)
#   - Forward SSE2 fill (cmp end,dst ja, cmp dst,end jb overshoot, cmp end,dst jbe)
#   - Forward SSE2 RMW paddb loops (sub cnt,32 jne & cmp ptr,end jb)
#   - Countdown copy with final RFLAGS (CF/ZF/SF/OF) preservation
# Uses strictly write(1/2) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming in scripts/check-elf-reference.sh.
.global _start
.text

.equ WRITE, 1
.equ EXIT, 60
.equ EFL_MASK, 0x8c1 # OF(11) | SF(7) | ZF(6) | CF(0)
.equ BUF_LEN, 256
.equ SENTINEL, 0xa5a5a5a5a5a5a5a5

.macro CHECK_CASE id, got_reg, exp_imm
  movq $\id, %r12
  movq \got_reg, %r13
  movq $\exp_imm, %r14
  cmpq %r14, %r13
  jne .Lfail
.endm

_start:
  # Initialize src pattern: src[i] = (uint8_t)(i * 3 + 7)
  lea src_buf(%rip), %rsi
  xor %ecx, %ecx
.Linit_src:
  mov %ecx, %eax
  imull $3, %eax, %eax
  addl $7, %eax
  movb %al, (%rsi,%rcx,1)
  inc %ecx
  cmp $BUF_LEN, %ecx
  jb .Linit_src

  # Case 1: Forward copy (cmp ptr, end; jb)
  call .Lclear_dst
  lea src_buf(%rip), %rsi
  lea dst_buf(%rip), %rdi
  lea dst_buf+BUF_LEN(%rip), %rdx
.Lcopy_fwd_jb:
  movdqu (%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, (%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  cmp %rdx, %rdi
  jb .Lcopy_fwd_jb
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 1, %rax, 0x040
  mov $2, %r12
  call .Lverify_copy

  # Case 3: Forward copy reversed compare (cmp end, ptr; ja)
  call .Lclear_dst
  lea src_buf(%rip), %rsi
  lea dst_buf(%rip), %rdi
  lea dst_buf+BUF_LEN(%rip), %rdx
.Lcopy_fwd_ja:
  movdqu (%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, (%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  cmp %rdi, %rdx
  ja .Lcopy_fwd_ja
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 3, %rax, 0x040
  mov $4, %r12
  call .Lverify_copy

  # Case 5: Backward copy (cmp ptr, end; ja)
  call .Lclear_dst
  lea src_buf+BUF_LEN-64(%rip), %rsi
  lea dst_buf+BUF_LEN-64(%rip), %rdi
  lea dst_buf-64(%rip), %rdx
.Lcopy_bwd_ja:
  movdqu (%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, (%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  sub $64, %rsi
  sub $64, %rdi
  cmp %rdx, %rdi
  ja .Lcopy_bwd_ja
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 5, %rax, 0x040
  mov $6, %r12
  call .Lverify_copy

  # Case 7: Backward copy reversed compare (cmp end, ptr; jb)
  call .Lclear_dst
  lea src_buf+BUF_LEN-64(%rip), %rsi
  lea dst_buf+BUF_LEN-64(%rip), %rdi
  lea dst_buf-64(%rip), %rdx
.Lcopy_bwd_jb:
  movdqu (%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, (%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  sub $64, %rsi
  sub $64, %rdi
  cmp %rdi, %rdx
  jb .Lcopy_bwd_jb
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 7, %rax, 0x040
  mov $8, %r12
  call .Lverify_copy

  # Case 9: Forward SSE2 fill reversed compare (cmp end, dst; ja)
  call .Lclear_dst
  lea dst_buf(%rip), %rdi
  lea dst_buf+BUF_LEN(%rip), %rdx
  movq $0x5a5a5a5a5a5a5a5a, %rax
  movq %rax, %xmm0
  punpcklqdq %xmm0, %xmm0
.Lfill_fwd_ja:
  movdqu %xmm0, (%rdi)
  movdqu %xmm0, 16(%rdi)
  movdqu %xmm0, 32(%rdi)
  movdqu %xmm0, 48(%rdi)
  add $64, %rdi
  cmp %rdi, %rdx
  ja .Lfill_fwd_ja
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 9, %rax, 0x040
  mov $10, %r12
  mov $0x5a5a5a5a5a5a5a5a, %r14
  mov $BUF_LEN, %rcx
  call .Lverify_fill

  # Case 11: Forward SSE2 fill overshoot (cmp dst, end; jb with 256+16 -> writes 320 B)
  call .Lclear_dst
  lea dst_buf(%rip), %rdi
  lea dst_buf+BUF_LEN+16(%rip), %rdx
  movq $0x3333333333333333, %rax
  movq %rax, %xmm0
  punpcklqdq %xmm0, %xmm0
.Lfill_fwd_jb_over:
  movdqu %xmm0, (%rdi)
  movdqu %xmm0, 16(%rdi)
  movdqu %xmm0, 32(%rdi)
  movdqu %xmm0, 48(%rdi)
  add $64, %rdi
  cmp %rdx, %rdi
  jb .Lfill_fwd_jb_over
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 11, %rax, 0x000
  mov $12, %r12
  mov $0x3333333333333333, %r14
  mov $(BUF_LEN + 64), %rcx
  call .Lverify_fill

  # Case 13: Forward SSE2 fill false-edge jbe exit (cmp end, dst; jbe exit)
  call .Lclear_dst
  lea dst_buf(%rip), %rdi
  lea dst_buf+BUF_LEN(%rip), %rdx
  movq $0x7777777777777777, %rax
  movq %rax, %xmm0
  punpcklqdq %xmm0, %xmm0
.Lfill_fwd_jbe:
  movdqu %xmm0, (%rdi)
  movdqu %xmm0, 16(%rdi)
  movdqu %xmm0, 32(%rdi)
  movdqu %xmm0, 48(%rdi)
  add $64, %rdi
  cmp %rdi, %rdx
  jbe .Lfill_fwd_jbe_done
  jmp .Lfill_fwd_jbe
.Lfill_fwd_jbe_done:
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 13, %rax, 0x040
  mov $14, %r12
  mov $0x7777777777777777, %r14
  mov $BUF_LEN, %rcx
  call .Lverify_fill

  # Case 15: Forward SSE2 RMW paddb countdown (sub cnt, 32; jne)
  call .Linit_rmw_dst
  lea src_buf(%rip), %rsi
  lea dst_buf(%rip), %rdi
  mov $BUF_LEN, %rcx
.Lrmw_cnt:
  movdqu (%rdi), %xmm0
  movdqu 16(%rdi), %xmm1
  movdqu (%rsi), %xmm2
  movdqu 16(%rsi), %xmm3
  paddb %xmm2, %xmm0
  paddb %xmm3, %xmm1
  movdqu %xmm0, (%rdi)
  movdqu %xmm1, 16(%rdi)
  add $32, %rsi
  add $32, %rdi
  sub $32, %rcx
  jne .Lrmw_cnt
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 15, %rax, 0x040
  mov $16, %r12
  call .Lverify_rmw

  # Case 17: Forward SSE2 RMW paddb ptr cmp (cmp ptr, end; jb)
  call .Linit_rmw_dst
  lea src_buf(%rip), %rsi
  lea dst_buf(%rip), %rdi
  lea dst_buf+BUF_LEN(%rip), %rdx
.Lrmw_jb:
  movdqu (%rdi), %xmm0
  movdqu 16(%rdi), %xmm1
  movdqu (%rsi), %xmm2
  movdqu 16(%rsi), %xmm3
  paddb %xmm2, %xmm0
  paddb %xmm3, %xmm1
  movdqu %xmm0, (%rdi)
  movdqu %xmm1, 16(%rdi)
  add $32, %rsi
  add $32, %rdi
  cmp %rdx, %rdi
  jb .Lrmw_jb
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 17, %rax, 0x040
  mov $18, %r12
  call .Lverify_rmw

  # Case 19: Countdown copy (sub cnt, 64; jne) with final RFLAGS check
  call .Lclear_dst
  lea src_buf(%rip), %rsi
  lea dst_buf(%rip), %rdi
  mov $BUF_LEN, %rcx
.Lcopy_cnt:
  movdqu (%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, (%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  sub $64, %rcx
  jne .Lcopy_cnt
  pushfq
  pop %rax
  and $EFL_MASK, %rax
  CHECK_CASE 19, %rax, 0x040
  mov $20, %r12
  call .Lverify_copy

  # Verify post-dst guard qword untouched
  lea dst_guard(%rip), %rax
  movq (%rax), %r13
  CHECK_CASE 21, %r13, SENTINEL

  # All checks passed
  mov $WRITE, %eax
  mov $1, %edi
  lea ok_msg(%rip), %rsi
  mov $21, %edx
  syscall
  mov $EXIT, %eax
  xor %edi, %edi
  syscall

.Lclear_dst:
  lea dst_buf(%rip), %rdi
  mov $(BUF_LEN + 64), %ecx
  xor %eax, %eax
.Lclr_loop:
  movq %rax, (%rdi)
  add $8, %rdi
  sub $8, %ecx
  jne .Lclr_loop
  lea dst_guard(%rip), %rdi
  movq $SENTINEL, %rax
  movq %rax, (%rdi)
  ret

.Linit_rmw_dst:
  lea dst_buf(%rip), %rdi
  xor %ecx, %ecx
.Linit_rmw_loop:
  movb %cl, (%rdi,%rcx,1)
  inc %ecx
  cmp $BUF_LEN, %ecx
  jb .Linit_rmw_loop
  lea dst_guard(%rip), %rdi
  movq $SENTINEL, %rax
  movq %rax, (%rdi)
  ret

.Lverify_copy:
  lea src_buf(%rip), %rsi
  lea dst_buf(%rip), %rdi
  xor %ecx, %ecx
.Lvc_loop:
  movzbq (%rdi,%rcx,1), %r13
  movzbq (%rsi,%rcx,1), %r14
  cmpq %r14, %r13
  jne .Lfail
  inc %ecx
  cmp $BUF_LEN, %ecx
  jb .Lvc_loop
  ret

.Lverify_fill:
  lea dst_buf(%rip), %rdi
  xor %edx, %edx
.Lvf_loop:
  movq (%rdi,%rdx,1), %r13
  cmpq %r14, %r13
  jne .Lfail
  add $8, %rdx
  cmp %rcx, %rdx
  jb .Lvf_loop
  ret

.Lverify_rmw:
  lea src_buf(%rip), %rsi
  lea dst_buf(%rip), %rdi
  xor %ecx, %ecx
.Lvr_loop:
  movzbq (%rdi,%rcx,1), %r13
  movzbl (%rsi,%rcx,1), %eax
  addl %ecx, %eax
  movzbq %al, %r14
  cmpq %r14, %r13
  jne .Lfail
  inc %ecx
  cmp $BUF_LEN, %ecx
  jb .Lvr_loop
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
fail_buf:
  .ascii "FAIL case=0000000000000000 got=0000000000000000 exp=0000000000000000\n"
hex_digits:
  .ascii "0123456789abcdef"
ok_msg:
  .ascii "LOOP_CARRY_INVERT_OK\n"

.bss
.align 16
src_buf:
  .space BUF_LEN
.align 16
dst_buf:
  .space (BUF_LEN + 64)
.align 8
dst_guard:
  .space 8
