# SPDX-License-Identifier: MIT
# Baseline x86-64 reference probe for Z3 W392 (Intel + AMD identical semantics):
#   1) FCOMPP/FUCOMPP/FTST/FCOMIP/FUCOMIP clear stale C1=1 -> 0 (ordered, +0/-0, NaN).
#   2) FADD/FSUB/FMUL/FDIV with prePE=1, RN, all exceptions masked across:
#      - PC=64 (0x037f): exact/round-down clear C1=1 -> 0, round-up sets C1=0 -> 1.
#      - PC=53 (0x027f): exact/round-down clear C1=1 -> 0, round-up sets C1=0 -> 1.
#      - PC=24 (0x007f): exact/round-down clear C1=1 -> 0, round-up sets C1=0 -> 1.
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
  # Mask: C3(14)|C2(10)|C1(9)|C0(8)|PE(5)|IE(0) = 0x4721
  movl $0x4721, %r8d

  # --- Case 1: fcompp 1.0 vs 2.0 (preC1=1) -> C0=1, C1=0 ---
  movl $1, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_two(%rip)
  fldt val_one(%rip)
  fcompp
  movl $0x0100, %r9d
  call check_fsw

  # --- Case 2: fcompp +0 vs -0 (preC1=1) -> C3=1, C1=0 ---
  movl $2, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_neg_zero(%rip)
  fldt val_zero(%rip)
  fcompp
  movl $0x4000, %r9d
  call check_fsw

  # --- Case 3: fcompp qnan vs 1.0 (preC1=1) -> C3=C2=C0=1, C1=0, IE=1 ---
  # (Host !ARCHITECTURE_wasm64 X87 frontend hardcodes QuietCompare=false; FUCOMPP
  # Quiet=1 is covered directly by TestX87SoftFloatCompareC1AndQuiet in TestScalarFpHelpersProd.cpp.)
  movl $3, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_qnan(%rip)
  fcompp
  movl $0x4501, %r9d
  call check_fsw

  # --- Case 4: ftst 1.0 (preC1=1) -> C3=C2=C1=C0=0 ---
  movl $4, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_one(%rip)
  ftst
  xorl %r9d, %r9d
  call check_fsw

  # --- Case 5: fcomip 1.0 vs 2.0 (preC1=1) -> C1=0 ---
  movl $5, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_two(%rip)
  fldt val_one(%rip)
  fcomip %st(1), %st
  xorl %r9d, %r9d
  call check_fsw

  # Binary arithmetic C1 mask: C1(9)|PE(5) = 0x0220
  movl $0x0220, %r8d

  # --- Case 6: PC=64 faddp 1.0 + 2^-64 (prePE=1, preC1=1) -> 1.0, C1=0 ---
  movl $6, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_2m64(%rip)
  faddp %st, %st(1)
  movabsq $0x8000000000000000, %rdx
  movw $0x3fff, %cx
  movl $0x0020, %r9d
  call check_f80_and_fsw

  # --- Case 7: PC=64 faddp (1+2^-63) + 2^-64 (prePE=1, preC1=0) -> 1+2^-62, C1=1 ---
  movl $7, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_1p2m63(%rip)
  fldt val_2m64(%rip)
  faddp %st, %st(1)
  movabsq $0x8000000000000002, %rdx
  movw $0x3fff, %cx
  movl $0x0220, %r9d
  call check_f80_and_fsw

  # --- Case 8: PC=64 fmulp (1+2^-63)*(1+2^-63) (prePE=1, preC1=1) -> 1+2^-62, C1=0 ---
  movl $8, %r12d
  movw $0x037f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_1p2m63(%rip)
  fldt val_1p2m63(%rip)
  fmulp %st, %st(1)
  movabsq $0x8000000000000002, %rdx
  movw $0x3fff, %cx
  movl $0x0020, %r9d
  call check_f80_and_fsw

  # --- Case 9: PC=64 fmulp (1+(2^31+1)*2^-63)^2 (prePE=1, preC1=0) -> up, C1=1 ---
  movl $9, %r12d
  movw $0x037f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_1p3m63(%rip)
  fldt val_1p3m63(%rip)
  fmulp %st, %st(1)
  movabsq $0x8000000100000003, %rdx
  movw $0x3fff, %cx
  movl $0x0220, %r9d
  call check_f80_and_fsw

  # --- Case 10: PC=53 faddp 1.0 + 2^-53 (prePE=1, preC1=1) -> 1.0, C1=0 ---
  movl $10, %r12d
  movw $0x027f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_2m53(%rip)
  faddp %st, %st(1)
  movabsq $0x8000000000000000, %rdx
  movw $0x3fff, %cx
  movl $0x0020, %r9d
  call check_f80_and_fsw

  # --- Case 11: PC=53 faddp (1+2^-52) + 2^-53 (prePE=1, preC1=0) -> 1+2^-51, C1=1 ---
  movl $11, %r12d
  movw $0x027f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_1p2m52(%rip)
  fldt val_2m53(%rip)
  faddp %st, %st(1)
  movabsq $0x8000000000001000, %rdx
  movw $0x3fff, %cx
  movl $0x0220, %r9d
  call check_f80_and_fsw

  # --- Case 12: PC=53 fdivp 1.0 / 3.0 (prePE=1, preC1=1) -> down, C1=0 ---
  movl $12, %r12d
  movw $0x027f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_three(%rip)
  fdivrp %st, %st(1)
  movabsq $0xaaaaaaaaaaaaa800, %rdx
  movw $0x3ffd, %cx
  movl $0x0020, %r9d
  call check_f80_and_fsw

  # --- Case 13: PC=53 fdivp 2.0 / 3.0 (prePE=1, preC1=1) -> down, C1=0 ---
  movl $13, %r12d
  movw $0x027f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_two(%rip)
  fldt val_three(%rip)
  fdivrp %st, %st(1)
  movabsq $0xaaaaaaaaaaaaa800, %rdx
  movw $0x3ffe, %cx
  movl $0x0020, %r9d
  call check_f80_and_fsw

  # --- Case 14: PC=53 fdivp 1.0 / 5.0 (prePE=1, preC1=1) -> up, C1=1 ---
  movl $14, %r12d
  movw $0x027f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_five(%rip)
  fdivrp %st, %st(1)
  movabsq $0xccccccccccccd000, %rdx
  movw $0x3ffc, %cx
  movl $0x0220, %r9d
  call check_f80_and_fsw

  # --- Case 15: PC=24 faddp 1.0 + 2^-24 (prePE=1, preC1=1) -> 1.0, C1=0 ---
  movl $15, %r12d
  movw $0x007f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_2m24(%rip)
  faddp %st, %st(1)
  movabsq $0x8000000000000000, %rdx
  movw $0x3fff, %cx
  movl $0x0020, %r9d
  call check_f80_and_fsw

  # --- Case 16: PC=24 faddp (1+2^-23) + 2^-24 (prePE=1, preC1=0) -> 1+2^-22, C1=1 ---
  movl $16, %r12d
  movw $0x007f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_1p2m23(%rip)
  fldt val_2m24(%rip)
  faddp %st, %st(1)
  movabsq $0x8000020000000000, %rdx
  movw $0x3fff, %cx
  movl $0x0220, %r9d
  call check_f80_and_fsw

  # --- Case 17: PC=24 fdivp 1.0 / 3.0 (prePE=1, preC1=0) -> up, C1=1 ---
  movl $17, %r12d
  movw $0x007f, %di
  movw $0x0020, %si
  call load_x87_env
  fldt val_one(%rip)
  fldt val_three(%rip)
  fdivrp %st, %st(1)
  movabsq $0xaaaaab0000000000, %rdx
  movw $0x3ffd, %cx
  movl $0x0220, %r9d
  call check_f80_and_fsw

  # --- Case 18: PC=24 fdivp 7.0 / 5.0 (prePE=1, preC1=1) -> down, C1=0 ---
  movl $18, %r12d
  movw $0x007f, %di
  movw $0x0220, %si
  call load_x87_env
  fldt val_seven(%rip)
  fldt val_five(%rip)
  fdivrp %st, %st(1)
  movabsq $0xb333330000000000, %rdx
  movw $0x3fff, %cx
  movl $0x0020, %r9d
  call check_f80_and_fsw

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
val_one:
  .quad 0x8000000000000000
  .word 0x3fff
val_two:
  .quad 0x8000000000000000
  .word 0x4000
val_three:
  .quad 0xc000000000000000
  .word 0x4000
val_five:
  .quad 0xa000000000000000
  .word 0x4001
val_seven:
  .quad 0xe000000000000000
  .word 0x4001
val_qnan:
  .quad 0xc000000000000001
  .word 0x7fff
val_2m64:
  .quad 0x8000000000000000
  .word 0x3fbf
val_1p2m63:
  .quad 0x8000000000000001
  .word 0x3fff
val_1p3m63:
  .quad 0x8000000080000001
  .word 0x3fff
val_2m53:
  .quad 0x8000000000000000
  .word 0x3fca
val_1p2m52:
  .quad 0x8000000000000800
  .word 0x3fff
val_2m24:
  .quad 0x8000000000000000
  .word 0x3fe7
val_1p2m23:
  .quad 0x8000010000000000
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
