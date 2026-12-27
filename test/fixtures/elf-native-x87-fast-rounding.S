# SPDX-License-Identifier: MIT
# Baseline x86-64 reference probe for IRCompiler BuildFastX87Helper soundness:
#   1) F80ToF64 / F80ToF32 fast paths: C1 cleared on zero/exact and round-down,
#      set to 1 on round-up (positive and negative, RNE tie-even and tie-odd),
#      with sticky PE=1 and masked exceptions (FCW=0x037F).
#   2) F80ToF64 unmasked PM=0 (FCW=0x035F): sets PE=1, C1=0, ES=1, B=1.
#   3) F80Add/Sub PC=64 exponent diff == 65 cancellation rounding:
#      preserves SigB bit 63 onto the RNE rounding bit (no 1-ULP round-up bug).
# Uses strictly write(1/2) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming.
.text
.global _start
.type _start,@function

# Helper: load x87 env with %di=FCW, %si=FSW (clobbers %rax)
.balign 16
load_x87_env:
  fninit
  fnsave x87_env(%rip)
  movw %di, x87_env(%rip)
  movw %si, x87_env+4(%rip)
  frstor x87_env(%rip)
  ret

# Helper: check fstpl result against expected (%rdx) and C1 bit (%cl = 0 or 1), exit %r12 on mismatch.
.balign 16
check_fstp64:
  fnstenv x87_env(%rip)
  movq out64(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  movzwl x87_env+4(%rip), %eax
  shrl $9, %eax
  andl $1, %eax
  movzbl %cl, %ecx
  movq %rax, %r14
  movq %rcx, %r15
  cmpl %ecx, %eax
  jne .Lfail
  ret

# Helper: check fstps result against expected (%edx) and C1 bit (%cl = 0 or 1), exit %r12 on mismatch.
.balign 16
check_fstp32:
  fnstenv x87_env(%rip)
  movl out32(%rip), %r14d
  movl %edx, %r15d
  cmpl %edx, %r14d
  jne .Lfail
  movzwl x87_env+4(%rip), %eax
  shrl $9, %eax
  andl $1, %eax
  movzbl %cl, %ecx
  movq %rax, %r14
  movq %rcx, %r15
  cmpl %ecx, %eax
  jne .Lfail
  ret

# Helper: check fsubrp/faddp PC=64 result at out80 against (%rdx = sig, %cx = se), exit %r12 on mismatch.
.balign 16
check_ext80:
  movq out80(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  movzwl out80+8(%rip), %r14d
  movzwl %cx, %r15d
  cmpw %cx, %r14w
  jne .Lfail
  ret

.balign 16
_start:
  # --- Case 1: fstp64 zero_pos (prePE=1, preC1=1 -> C1=0) ---
  movl $1, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_zero_pos(%rip)
  fstpl out64(%rip)
  xorq %rdx, %rdx
  xorb %cl, %cl
  call check_fstp64

  # --- Case 2: fstp64 exact_pos (prePE=1, preC1=1 -> C1=0) ---
  movl $2, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_exact_pos(%rip)
  fstpl out64(%rip)
  movabsq $0x3ff0000000000000, %rdx
  xorb %cl, %cl
  call check_fstp64

  # --- Case 3: fstp64 rdn_pos (prePE=1, preC1=1 -> C1=0) ---
  movl $3, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_f64_rdn_pos(%rip)
  fstpl out64(%rip)
  movabsq $0x3ff0000000000000, %rdx
  xorb %cl, %cl
  call check_fstp64

  # --- Case 4: fstp64 rup_pos (prePE=1, preC1=0 -> C1=1) ---
  movl $4, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_f64_rup_pos(%rip)
  fstpl out64(%rip)
  movabsq $0x3ff0000000000001, %rdx
  movb $1, %cl
  call check_fstp64

  # --- Case 5: fstp64 rdn_neg (prePE=1, preC1=1 -> C1=0) ---
  movl $5, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_f64_rdn_neg(%rip)
  fstpl out64(%rip)
  movabsq $0xbff0000000000000, %rdx
  xorb %cl, %cl
  call check_fstp64

  # --- Case 6: fstp64 rup_neg (prePE=1, preC1=0 -> C1=1) ---
  movl $6, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_f64_rup_neg(%rip)
  fstpl out64(%rip)
  movabsq $0xbff0000000000001, %rdx
  movb $1, %cl
  call check_fstp64

  # --- Case 7: fstp32 zero_pos (prePE=1, preC1=1 -> C1=0) ---
  movl $7, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_zero_pos(%rip)
  fstps out32(%rip)
  xorl %edx, %edx
  xorb %cl, %cl
  call check_fstp32

  # --- Case 8: fstp32 exact_pos (prePE=1, preC1=1 -> C1=0) ---
  movl $8, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_exact_pos(%rip)
  fstps out32(%rip)
  movl $0x3f800000, %edx
  xorb %cl, %cl
  call check_fstp32

  # --- Case 9: fstp32 rdn_neg (prePE=1, preC1=1 -> C1=0) ---
  movl $9, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_f32_rdn_neg(%rip)
  fstps out32(%rip)
  movl $0xbf800000, %edx
  xorb %cl, %cl
  call check_fstp32

  # --- Case 10: fstp32 rup_neg (prePE=1, preC1=0 -> C1=1) ---
  movl $10, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_f32_rup_neg(%rip)
  fstps out32(%rip)
  movl $0xbf800001, %edx
  movb $1, %cl
  call check_fstp32

  # --- Case 11: fstp32 tie_even_pos (prePE=1, preC1=1 -> C1=0) ---
  movl $11, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_f32_tie_even(%rip)
  fstps out32(%rip)
  movl $0x3f800000, %edx
  xorb %cl, %cl
  call check_fstp32

  # --- Case 12: fstp32 tie_odd_pos (prePE=1, preC1=0 -> C1=1) ---
  movl $12, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_f32_tie_odd(%rip)
  fstps out32(%rip)
  movl $0x3f800002, %edx
  movb $1, %cl
  call check_fstp32

  # --- Case 13: fstp64 PM=0, prePE=0 -> PE=1, C1=0, ES=1, B=1 (non-waiting) ---
  movl $13, %r12d
  movw $0x035f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_f64_rdn_pos(%rip)
  fstpl out64(%rip)
  fnstenv x87_env(%rip)
  fninit
  movabsq $0x3ff0000000000000, %rdx
  movq out64(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  movzwl x87_env+4(%rip), %eax
  andl $0x82a0, %eax   # B(15) | C1(9) | ES(7) | PE(5)
  movq %rax, %r14
  movl $0x80a0, %r15d
  cmpl $0x80a0, %eax   # B=1, C1=0, ES=1, PE=1
  jne .Lfail

  # --- Case 14: fsubrp PC=64, d=65, exact tie (b=0x8000000000000000) -> 3fff:8000... ---
  movl $14, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_d65_tie(%rip)
  fsubrp %st, %st(1)
  fstpt out80(%rip)
  movabsq $0x8000000000000000, %rdx
  movw $0x3fff, %cx
  call check_ext80

  # --- Case 15: fsubrp PC=64, d=65, b=0x8000000000000001 -> 3ffe:ffffffffffffffff ---
  movl $15, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_d65_lo1(%rip)
  fsubrp %st, %st(1)
  fstpt out80(%rip)
  movabsq $0xffffffffffffffff, %rdx
  movw $0x3ffe, %cx
  call check_ext80

  # --- Case 16: fsubrp PC=64, d=65, b=0xc000000000000000 -> 3ffe:ffffffffffffffff ---
  movl $16, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_d65_mid(%rip)
  fsubrp %st, %st(1)
  fstpt out80(%rip)
  movabsq $0xffffffffffffffff, %rdx
  movw $0x3ffe, %cx
  call check_ext80

  # --- Case 17: fsubrp PC=64, d=65, b=0xfffffffffffffffe -> 3ffe:ffffffffffffffff ---
  movl $17, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_d65_hi2(%rip)
  fsubrp %st, %st(1)
  fstpt out80(%rip)
  movabsq $0xffffffffffffffff, %rdx
  movw $0x3ffe, %cx
  call check_ext80

  # --- Case 18: fsubrp PC=64, d=65, b=0xffffffffffffffff -> 3ffe:ffffffffffffffff ---
  movl $18, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_d65_max(%rip)
  fsubrp %st, %st(1)
  fstpt out80(%rip)
  movabsq $0xffffffffffffffff, %rdx
  movw $0x3ffe, %cx
  call check_ext80

  # --- Case 19: faddp PC=64, d=65, 1.0 + b_max -> 3fff:8000000000000000 ---
  movl $19, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_d65_max(%rip)
  faddp %st, %st(1)
  fstpt out80(%rip)
  movabsq $0x8000000000000000, %rdx
  movw $0x3fff, %cx
  call check_ext80

  # Print PASS\n and exit(0)
  movl $1, %eax
  movl $1, %edi
  leaq pass_msg(%rip), %rsi
  movl $5, %edx
  syscall
  movl $60, %eax
  xorl %edi, %edi
  syscall

# Format %rax as 16 lowercase hex digits into (%rdi..%rdi+15). Clobbers %rcx,%rdx.
write_hex64:
  movl $16, %ecx
.Lhex_loop:
  rolq $4, %rax
  movl %eax, %edx
  andl $0xf, %edx
  addb $'0', %dl
  cmpb $'9', %dl
  jbe .Lhex_store
  addb $('a' - '0' - 10), %dl
.Lhex_store:
  movb %dl, (%rdi)
  incq %rdi
  decl %ecx
  jnz .Lhex_loop
  ret

.Lfail:
  fninit
  # Format "FAIL case=XXXXXXXXXXXXXXXX got=XXXXXXXXXXXXXXXX exp=XXXXXXXXXXXXXXXX\n" (69 bytes)
  cld
  leaq fail_buf(%rip), %rdi
  leaq fail_prefix(%rip), %rsi
  movl $10, %ecx
  rep movsb
  movl %r12d, %eax
  call write_hex64
  leaq fail_got(%rip), %rsi
  movl $5, %ecx
  rep movsb
  movq %r14, %rax
  call write_hex64
  leaq fail_exp(%rip), %rsi
  movl $5, %ecx
  rep movsb
  movq %r15, %rax
  call write_hex64
  movb $'\n', (%rdi)
  movl $1, %eax
  movl $2, %edi
  leaq fail_buf(%rip), %rsi
  movl $69, %edx
  syscall
  movl $60, %eax
  movl %r12d, %edi
  syscall

.section .rodata
pass_msg:
  .ascii "PASS\n"
fail_prefix:
  .ascii "FAIL case="
fail_got:
  .ascii " got="
fail_exp:
  .ascii " exp="

.balign 16
val_zero_pos:
  .quad 0x0000000000000000
  .word 0x0000
val_exact_pos:
  .quad 0x8000000000000000
  .word 0x3fff
val_f64_rdn_pos:
  .quad 0x8000000000000001
  .word 0x3fff
val_f64_rup_pos:
  .quad 0x8000000000000401
  .word 0x3fff
val_f64_rdn_neg:
  .quad 0x8000000000000001
  .word 0xbfff
val_f64_rup_neg:
  .quad 0x8000000000000401
  .word 0xbfff
val_f32_rdn_neg:
  .quad 0x8000000000000800
  .word 0xbfff
val_f32_rup_neg:
  .quad 0x8000008000000800
  .word 0xbfff
val_f32_tie_even:
  .quad 0x8000008000000000
  .word 0x3fff
val_f32_tie_odd:
  .quad 0x8000018000000000
  .word 0x3fff
val_one:
  .quad 0x8000000000000000
  .word 0x3fff
val_d65_tie:
  .quad 0x8000000000000000
  .word 0x3fbe
val_d65_lo1:
  .quad 0x8000000000000001
  .word 0x3fbe
val_d65_mid:
  .quad 0xc000000000000000
  .word 0x3fbe
val_d65_hi2:
  .quad 0xfffffffffffffffe
  .word 0x3fbe
val_d65_max:
  .quad 0xffffffffffffffff
  .word 0x3fbe

.bss
.balign 16
x87_env:
  .space 128
out64:
  .space 8
out32:
  .space 4
.balign 16
out80:
  .space 16
fail_buf:
  .space 80
