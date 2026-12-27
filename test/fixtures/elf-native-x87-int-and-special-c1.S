# SPDX-License-Identifier: MIT
# Baseline x86-64 reference probe for Z3 W390:
#   1) FISTP64 / FISTTP64 (RC=0..3, boundaries, den1, unnormal): PE/IE and C1 round-up/clear.
#   2) FPATAN (+0/+1 stale C1 clear, finite nonzero RC=0..3 and C1 round-up).
#   3) FSCALE (overflow RC=0/1, OM=0 clears C1=0, min*2^-100 RC=2, den1*2^0 UM=0 no UE, den1*2^0.5 UM=0 UE=1).
#   4) FSIN(2^63) clears stale C1=1 -> 0 with C2=1; FSQRT(1.0) and FBSTP(unnorm) clear stale C1=1 -> 0.
# Uses strictly write(1/2) and exit(60) syscalls; auto-discovered via elf-native-*.S naming.
.text
.global _start
.type _start,@function

# Helper: load x87 env with %di=FCW, %si=FSW
.balign 16
load_x87_env:
  fninit
  fnsave x87_env(%rip)
  movw %di, x87_env(%rip)
  movw %si, x87_env+4(%rip)
  frstor x87_env(%rip)
  ret

# Helper: check fsw & %r8d == %r9d (saves env via fnstenv, then fninit)
.balign 16
check_fsw:
  fnstenv x87_env(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl %r9d, %r15d
  cmpl %r9d, %eax
  jne .Lfail
  ret

# Helper: check out64 == %rdx and fsw & %r8d == %r9d
.balign 16
check_i64_and_fsw:
  call check_fsw
  movq out64(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  ret

# Helper: check out80 == (%rdx sig, %cx se) and fsw & %r8d == %r9d
.balign 16
check_f80_and_fsw:
  call check_fsw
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
  # Default mask: B(15)|C2(10)|C1(9)|ES(7)|PE(5)|UE(4)|OE(3)|DE(1)|IE(0) = 0x86bb
  movl $0x86bb, %r8d

  # --- Case 1: fistpq 1.5 RC=0 -> 2, PE=1, C1=1 ---
  movl $1, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_1p5(%rip)
  fistpq out64(%rip)
  movl $2, %edx
  movl $0x0220, %r9d
  call check_i64_and_fsw

  # --- Case 2: fistpq 1.5 RC=1 (preC1=1) -> 1, PE=1, C1=0 ---
  movl $2, %r12d
  movw $0x077f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_1p5(%rip)
  fistpq out64(%rip)
  movl $1, %edx
  movl $0x0020, %r9d
  call check_i64_and_fsw

  # --- Case 3: fistpq 2.5 RC=0 (preC1=1) -> 2, PE=1, C1=0 ---
  movl $3, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_2p5(%rip)
  fistpq out64(%rip)
  movl $2, %edx
  movl $0x0020, %r9d
  call check_i64_and_fsw

  # --- Case 4: fistpq -1.5 RC=1 -> -2, PE=1, C1=1 ---
  movl $4, %r12d
  movw $0x077f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_n1p5(%rip)
  fistpq out64(%rip)
  movq $-2, %rdx
  movl $0x0220, %r9d
  call check_i64_and_fsw

  # --- Case 5: fistpq 2^63-1 RC=0 (preC1=1) -> INT64_MIN, IE=1, PE=0, C1=0 ---
  movl $5, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_i64max_m(%rip)
  fistpq out64(%rip)
  movabsq $0x8000000000000000, %rdx
  movl $0x0001, %r9d
  call check_i64_and_fsw

  # --- Case 6: fistpq 2^63-1 RC=1 (preC1=1) -> INT64_MAX, PE=1, IE=0, C1=0 ---
  movl $6, %r12d
  movw $0x077f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_i64max_m(%rip)
  fistpq out64(%rip)
  movabsq $0x7fffffffffffffff, %rdx
  movl $0x0020, %r9d
  call check_i64_and_fsw

  # --- Case 7: fistpq den1 RC=2 -> 1, PE=1, C1=1 ---
  movl $7, %r12d
  movw $0x0b7f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_den1(%rip)
  fistpq out64(%rip)
  movl $1, %edx
  movl $0x0220, %r9d
  call check_i64_and_fsw

  # --- Case 8: fistpq unnorm RC=0 (preC1=1) -> INT64_MIN, IE=1, C1=0 ---
  movl $8, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_unnorm(%rip)
  fistpq out64(%rip)
  movabsq $0x8000000000000000, %rdx
  movl $0x0001, %r9d
  call check_i64_and_fsw

  # --- Case 9: fisttpq 1.5 RC=2 (preC1=1) -> 1, PE=1, C1=0 ---
  movl $9, %r12d
  movw $0x0b7f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_1p5(%rip)
  fisttpq out64(%rip)
  movl $1, %edx
  movl $0x0020, %r9d
  call check_i64_and_fsw

  # --- Case 10: fpatan +0/+1 (preC1=1) -> +0, SW=0 ---
  movl $10, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_zero(%rip)
  fldt val_one(%rip)
  fpatan
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  xorl %r15d, %r15d
  testl %eax, %eax
  jne .Lfail
  cmpq $0, out80(%rip)
  jne .Lfail
  cmpw $0, out80+8(%rip)
  jne .Lfail

  # --- Case 11: fpatan +1/+1 RC=0 -> pi/4 up, PE=1, C1=1 ---
  movl $11, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_one(%rip)
  fpatan
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x0220, %r15d
  cmpl $0x0220, %eax
  jne .Lfail
  movabsq $0xc90fdaa22168c235, %rdx
  movq out80(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  cmpw $0x3ffe, out80+8(%rip)
  jne .Lfail

  # --- Case 12: fpatan +1/+1 RC=1 (preC1=1) -> pi/4 down, PE=1, C1=0 ---
  movl $12, %r12d
  movw $0x077f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_one(%rip)
  fpatan
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x0020, %r15d
  cmpl $0x0020, %eax
  jne .Lfail
  movabsq $0xc90fdaa22168c234, %rdx
  movq out80(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  cmpw $0x3ffe, out80+8(%rip)
  jne .Lfail

  # --- Case 13: fpatan +1/+2 RC=0 (preC1=1) -> down, PE=1, C1=0 ---
  movl $13, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_two(%rip)
  fpatan
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x0020, %r15d
  cmpl $0x0020, %eax
  jne .Lfail
  movabsq $0xed63382b0dda7b45, %rdx
  movq out80(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  cmpw $0x3ffd, out80+8(%rip)
  jne .Lfail

  # --- Case 14: fpatan +1/+2 RC=2 -> up, PE=1, C1=1 ---
  movl $14, %r12d
  movw $0x0b7f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_two(%rip)
  fpatan
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x0220, %r15d
  cmpl $0x0220, %eax
  jne .Lfail
  movabsq $0xed63382b0dda7b46, %rdx
  movq out80(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  cmpw $0x3ffd, out80+8(%rip)
  jne .Lfail

  # --- Case 15: fscale max*2^1 RC=0 -> +inf, OE=1, PE=1, C1=1 ---
  movl $15, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_max(%rip)
  fscale
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x0228, %r15d
  cmpl $0x0228, %eax
  jne .Lfail
  movabsq $0x8000000000000000, %rdx
  movq out80(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  cmpw $0x7fff, out80+8(%rip)
  jne .Lfail

  # --- Case 16: fscale max*2^1 RC=1 (preC1=1) -> +MAX, OE=1, PE=1, C1=0 ---
  movl $16, %r12d
  movw $0x077f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_max(%rip)
  fscale
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x0028, %r15d
  cmpl $0x0028, %eax
  jne .Lfail
  movabsq $0xffffffffffffffff, %rdx
  movq out80(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  cmpw $0x7ffe, out80+8(%rip)
  jne .Lfail

  # --- Case 17: fscale max*2^1 OM=0 (preC1=1) -> OE=1, C1=0, ES=1, B=1 ---
  movl $17, %r12d
  movw $0x0377, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_max(%rip)
  fscale
  fnstenv x87_env(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl $0x8289, %eax   # B|C1|ES|OE|IE
  movq %rax, %r14
  movl $0x8088, %r15d
  cmpl $0x8088, %eax
  jne .Lfail

  # --- Case 18: fscale min*2^-100 RC=2 -> minSub, UE=1, PE=1, C1=1 ---
  movl $18, %r12d
  movw $0x0b7f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_m100(%rip)
  fldt val_min_norm(%rip)
  fscale
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x0230, %r15d
  cmpl $0x0230, %eax
  jne .Lfail
  cmpq $1, out80(%rip)
  jne .Lfail
  cmpw $0, out80+8(%rip)
  jne .Lfail

  # --- Case 19: fscale den1*2^0 UM=0 (preC1=1) -> den1, DE=1, UE=0, C1=0, ES=0, B=0 ---
  movl $19, %r12d
  movw $0x036f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_zero(%rip)
  fldt val_den1(%rip)
  fscale
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x0002, %r15d
  cmpl $0x0002, %eax
  jne .Lfail
  cmpq $1, out80(%rip)
  jne .Lfail
  cmpw $0, out80+8(%rip)
  jne .Lfail

  # --- Case 20: fscale den1*2^0.5 UM=0 (preC1=1) -> DE=1, UE=1, C1=0, ES=1, B=1 ---
  movl $20, %r12d
  movw $0x036f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_half(%rip)
  fldt val_den1(%rip)
  fscale
  fnstenv x87_env(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl $0x8092, %r15d
  cmpl $0x8092, %eax
  jne .Lfail

  # --- Case 21: fsin 2^63 (preC1=1) -> C2=1, C1=0 ---
  movl $21, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_2p63(%rip)
  fsin
  movl $0x0400, %r9d
  call check_fsw

  # --- Case 22: fsqrt 1.0 (preC1=1) -> C1=0 ---
  movl $22, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fsqrt
  xorl %r9d, %r9d
  call check_fsw

  # --- Case 23: fbstp unnorm (preC1=1) -> IE=1, C1=0 ---
  movl $23, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_unnorm(%rip)
  fbstp out80(%rip)
  movl $0x0001, %r9d
  call check_fsw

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
val_zero:
  .quad 0x0000000000000000
  .word 0x0000
val_half:
  .quad 0x8000000000000000
  .word 0x3ffe
val_one:
  .quad 0x8000000000000000
  .word 0x3fff
val_1p5:
  .quad 0xc000000000000000
  .word 0x3fff
val_n1p5:
  .quad 0xc000000000000000
  .word 0xbfff
val_two:
  .quad 0x8000000000000000
  .word 0x4000
val_2p5:
  .quad 0xa000000000000000
  .word 0x4000
val_m100:
  .quad 0xc800000000000000
  .word 0xc005
val_i64max_m:
  .quad 0xffffffffffffffff
  .word 0x403d
val_2p63:
  .quad 0x8000000000000000
  .word 0x403e
val_max:
  .quad 0xffffffffffffffff
  .word 0x7ffe
val_min_norm:
  .quad 0x8000000000000000
  .word 0x0001
val_den1:
  .quad 0x0000000000000001
  .word 0x0000
val_unnorm:
  .quad 0x4000000000000000
  .word 0x3fff

.bss
.balign 16
x87_env:
  .space 128
out64:
  .space 8
.balign 16
out80:
  .space 16
fail_buf:
  .space 80
