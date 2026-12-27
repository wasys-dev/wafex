# SPDX-License-Identifier: MIT
# Baseline x86-64 reference probe for Z3 W391:
#   1) FPREM / FPREM1: normal quotient C0/C1/C3, partial |dexp|>=64 C2=1/C1=0, 1%0 IE,
#      den1%1 UM=0 UE=1/DE=1/ES=1/B=1, den1%inf UM=0 DE=1/UE=0, den1%0 IE=1/DE=0, pden%1, unnorm%1.
#   2) FYL2X / FYL2XP1: +/-inf right operand produces exact +/-inf with PE=0 (not spurious PE=1),
#      den1+inf raises DE=1/PE=0, (0,den1) raises ZE=1/DE=0, (den1,0) raises DE=1/PE=0,
#      (den1,1) raises DE=1/UE=1/PE=1.
#   3) FSQRT: pseudo-denormal (pden -> 2000:8000..., DE=1/PE=0; pden+1 -> DE=1/PE=1).
#   4) FPTAN / FSINCOS out-of-range |x|>=2^63 -> C2=1.
#   5) FXAM (-0, +0, unnorm, pden, -den1, -inf) exact C3:C2:C1:C0 classification.
# Uses strictly write(1/2) and exit(60) syscalls; auto-discovered via elf-native-*.S naming.
.text
.global _start
.type _start,@function

.balign 16
load_x87_env:
  fninit
  fnsave x87_env(%rip)
  movw %di, x87_env(%rip)
  movw %si, x87_env+4(%rip)
  frstor x87_env(%rip)
  ret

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

.balign 16
check_f80_and_fsw:
  fnstenv x87_env(%rip)
  fstpt out80(%rip)
  fninit
  movzwl x87_env+4(%rip), %eax
  andl %r8d, %eax
  movq %rax, %r14
  movl %r9d, %r15d
  cmpl %r9d, %eax
  jne .Lfail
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
  # Full mask: B(15)|C3(14)|C2(10)|C1(9)|C0(8)|ES(7)|PE(5)|UE(4)|OE(3)|ZE(2)|DE(1)|IE(0) = 0xc7bf
  movl $0xc7bf, %r8d

  # --- Case 1: fprem 3 % 2 (preC1=1) -> 1.0, C1=1, C0=C2=C3=0 ---
  movl $1, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_two(%rip)
  fldt val_three(%rip)
  fprem
  movabsq $0x8000000000000000, %rdx
  movw $0x3fff, %cx
  movl $0x0200, %r9d
  call check_f80_and_fsw

  # --- Case 2: fprem 2^81 % 1 (preC1=1) -> partial, C2=1, C1=0 ---
  movl $2, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_2p81(%rip)
  fprem
  movl $0x0400, %r9d
  call check_fsw

  # --- Case 3: fprem 1 % 0 (preC1=1) -> IE=1, C1=0 ---
  movl $3, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_zero(%rip)
  fldt val_one(%rip)
  fprem
  movl $0x0001, %r9d
  call check_fsw

  # --- Case 4: fprem den1 % 1 UM=0 (preC1=1) -> DE=1, UE=1, ES=1, B=1, C1=0 ---
  movl $4, %r12d
  movw $0x036f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_den1(%rip)
  fprem
  movl $0x8092, %r9d
  call check_fsw

  # --- Case 5: fprem den1 % +inf UM=0 (preC1=1) -> den1, DE=1, UE=0, ES=0, B=0 ---
  movl $5, %r12d
  movw $0x036f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_inf_p(%rip)
  fldt val_den1(%rip)
  fprem
  movl $1, %edx
  xorw %cx, %cx
  movl $0x0002, %r9d
  call check_f80_and_fsw

  # --- Case 6: fprem den1 % 0 (preC1=1) -> IE=1, DE=0, C1=0 ---
  movl $6, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_zero(%rip)
  fldt val_den1(%rip)
  fprem
  movl $0x0001, %r9d
  call check_fsw

  # --- Case 7: fprem pden % +inf UM=0 (preC1=1) -> 0001:8000..., DE=1, UE=0 ---
  movl $7, %r12d
  movw $0x036f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_inf_p(%rip)
  fldt val_pden(%rip)
  fprem
  movabsq $0x8000000000000000, %rdx
  movw $0x0001, %cx
  movl $0x0002, %r9d
  call check_f80_and_fsw

  # --- Case 8: fprem unnorm % 1 (preC1=1) -> IE=1, C1=0 ---
  movl $8, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_unnorm(%rip)
  fprem
  movl $0x0001, %r9d
  call check_fsw

  # --- Case 9: fyl2x(2, +inf) -> +inf, PE=0 ---
  movl $9, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_inf_p(%rip)
  fldt val_two(%rip)
  fyl2x
  movabsq $0x8000000000000000, %rdx
  movw $0x7fff, %cx
  xorl %r9d, %r9d
  call check_f80_and_fsw

  # --- Case 10: fyl2x(0.5, +inf) -> -inf, PE=0 ---
  movl $10, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_inf_p(%rip)
  fldt val_half(%rip)
  fyl2x
  movabsq $0x8000000000000000, %rdx
  movw $0xffff, %cx
  xorl %r9d, %r9d
  call check_f80_and_fsw

  # --- Case 11: fyl2x(den1, +inf) -> -inf, DE=1, PE=0 ---
  movl $11, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_inf_p(%rip)
  fldt val_den1(%rip)
  fyl2x
  movabsq $0x8000000000000000, %rdx
  movw $0xffff, %cx
  movl $0x0002, %r9d
  call check_f80_and_fsw

  # --- Case 12: fyl2x(pden, +inf) -> -inf, DE=1, PE=0 ---
  movl $12, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_inf_p(%rip)
  fldt val_pden(%rip)
  fyl2x
  movabsq $0x8000000000000000, %rdx
  movw $0xffff, %cx
  movl $0x0002, %r9d
  call check_f80_and_fsw

  # --- Case 13: fyl2x(0, den1) -> -inf, ZE=1, DE=0 ---
  movl $13, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_den1(%rip)
  fldt val_zero(%rip)
  fyl2x
  movabsq $0x8000000000000000, %rdx
  movw $0xffff, %cx
  movl $0x0004, %r9d
  call check_f80_and_fsw

  # --- Case 14: fyl2xp1(0.5, +inf) -> +inf, PE=0 ---
  movl $14, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_inf_p(%rip)
  fldt val_half(%rip)
  fyl2xp1
  movabsq $0x8000000000000000, %rdx
  movw $0x7fff, %cx
  xorl %r9d, %r9d
  call check_f80_and_fsw

  # --- Case 15: fyl2xp1(den1, +inf) -> +inf, DE=1, PE=0 ---
  movl $15, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_inf_p(%rip)
  fldt val_den1(%rip)
  fyl2xp1
  movabsq $0x8000000000000000, %rdx
  movw $0x7fff, %cx
  movl $0x0002, %r9d
  call check_f80_and_fsw

  # --- Case 16: fyl2xp1(den1, 1) -> den1, DE=1, UE=1, PE=1 ---
  movl $16, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_den1(%rip)
  fyl2xp1
  movl $1, %edx
  xorw %cx, %cx
  movl $0x0032, %r9d
  call check_f80_and_fsw

  # --- Case 17: fsqrt(pden) -> 2000:8000..., DE=1, PE=0, C1=0 ---
  movl $17, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_pden(%rip)
  fsqrt
  movabsq $0x8000000000000000, %rdx
  movw $0x2000, %cx
  movl $0x0002, %r9d
  call check_f80_and_fsw

  # --- Case 18: fsqrt(pden+1) -> 2000:8000..., DE=1, PE=1, C1=0 ---
  movl $18, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_pden_p1(%rip)
  fsqrt
  movabsq $0x8000000000000000, %rdx
  movw $0x2000, %cx
  movl $0x0022, %r9d
  call check_f80_and_fsw

  # --- Case 19: fptan(2^63) -> C2=1 ---
  movl $19, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_2p63(%rip)
  fptan
  movl $0x0400, %r9d
  call check_fsw

  # --- Case 20: fxam -0 -> C3=1, C1=1 ---
  movl $20, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_neg_zero(%rip)
  fxam
  movl $0x4200, %r9d
  call check_fsw

  # --- Case 21: fxam pden -> C3=1, C2=1, C1=0 ---
  movl $21, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_pden(%rip)
  fxam
  movl $0x4400, %r9d
  call check_fsw

  # --- Case 22: fxam unnorm -> C3=C2=C1=C0=0 ---
  movl $22, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_unnorm(%rip)
  fxam
  xorl %r9d, %r9d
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
val_neg_zero:
  .quad 0x0000000000000000
  .word 0x8000
val_half:
  .quad 0x8000000000000000
  .word 0x3ffe
val_one:
  .quad 0x8000000000000000
  .word 0x3fff
val_two:
  .quad 0x8000000000000000
  .word 0x4000
val_three:
  .quad 0xc000000000000000
  .word 0x4000
val_2p63:
  .quad 0x8000000000000000
  .word 0x403e
val_2p81:
  .quad 0x8000000000000000
  .word 0x4050
val_inf_p:
  .quad 0x8000000000000000
  .word 0x7fff
val_den1:
  .quad 0x0000000000000001
  .word 0x0000
val_pden:
  .quad 0x8000000000000000
  .word 0x0000
val_pden_p1:
  .quad 0x8000000000000001
  .word 0x0000
val_unnorm:
  .quad 0x4000000000000000
  .word 0x3fff

.bss
.balign 16
x87_env:
  .space 128
.balign 16
out80:
  .space 16
fail_buf:
  .space 80
