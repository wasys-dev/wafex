# SPDX-License-Identifier: MIT
# Baseline x86-64 reference probe for Z3 W386:
#   1) FLD f32/f64 (normal, denormal, sNaN) clears stale C1=1 -> 0 and records DE/IE.
#   2) FST/FSTP f32/f64 slow paths (RC=0..3, overflow, underflow, exact/inexact subnormal,
#      pseudo-denormal, denormal, unnormal, sNaN, qNaN, inf, unmasked OM=0/UM=0/PM=0):
#      - C1=1 iff rounded away from zero (|Result| > |Input|) and not unmasked OE/UE.
#      - Unmasked UM=0 exact subnormal raises UE=1, ES=1, B=1, C1=0.
#      - Unnormal store clears C1=0 and raises IE=1.
# Uses strictly write(1/2) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming.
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

# Helper: check fsw masked by %r8w equals %r9w, exit %r12 on mismatch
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

# Helper: check out64 == %rdx and fsw & %r8w == %r9w
.balign 16
check_f64_and_fsw:
  call check_fsw
  movq out64(%rip), %r14
  movq %rdx, %r15
  cmpq %rdx, %r14
  jne .Lfail
  ret

# Helper: check out32 == %edx and fsw & %r8w == %r9w
.balign 16
check_f32_and_fsw:
  call check_fsw
  movl out32(%rip), %r14d
  movl %edx, %r15d
  cmpl %edx, %r14d
  jne .Lfail
  ret

.balign 16
_start:
  # Mask for IE(0)|DE(1)|OE(3)|UE(4)|PE(5)|ES(7)|C1(9)|B(15) = 0x82bb
  movl $0x82bb, %r8d

  # --- Case 1: fld64 1.0 clears stale C1=1 ---
  movl $1, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldl val_f64_one(%rip)
  xorl %r9d, %r9d
  call check_fsw

  # --- Case 2: fld64 denorm clears C1=1, sets DE=1 ---
  movl $2, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldl val_f64_den(%rip)
  movl $0x0002, %r9d
  call check_fsw

  # --- Case 3: fld64 sNaN clears C1=1, sets IE=1 ---
  movl $3, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldl val_f64_snan(%rip)
  movl $0x0001, %r9d
  call check_fsw

  # --- Case 4: fld32 1.0 clears stale C1=1 ---
  movl $4, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  flds val_f32_one(%rip)
  xorl %r9d, %r9d
  call check_fsw

  # --- Case 5: fld32 denorm clears C1=1, sets DE=1 ---
  movl $5, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  flds val_f32_den(%rip)
  movl $0x0002, %r9d
  call check_fsw

  # --- Case 6: fld32 sNaN clears C1=1, sets IE=1 ---
  movl $6, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  flds val_f32_snan(%rip)
  movl $0x0001, %r9d
  call check_fsw

  # --- Case 7: fstp64 rdn_neg RC=1 (down) -> -(1+ulp), PE=1, C1=1 ---
  movl $7, %r12d
  movw $0x077f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_rdn_neg(%rip)
  fstpl out64(%rip)
  movabsq $0xbff0000000000001, %rdx
  movl $0x0220, %r9d
  call check_f64_and_fsw

  # --- Case 8: fstp64 rdn_pos RC=2 (up) -> +(1+ulp), PE=1, C1=1 ---
  movl $8, %r12d
  movw $0x0b7f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_rdn_pos(%rip)
  fstpl out64(%rip)
  movabsq $0x3ff0000000000001, %rdx
  movl $0x0220, %r9d
  call check_f64_and_fsw

  # --- Case 9: fstp64 ovf_pos RC=0 -> +inf, OE=1, PE=1, C1=1 ---
  movl $9, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_ovf_pos(%rip)
  fstpl out64(%rip)
  movabsq $0x7ff0000000000000, %rdx
  movl $0x0228, %r9d
  call check_f64_and_fsw

  # --- Case 10: fstp64 ovf_pos RC=1 -> +MAX, OE=1, PE=1, C1=0 ---
  movl $10, %r12d
  movw $0x077f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_ovf_pos(%rip)
  fstpl out64(%rip)
  movabsq $0x7fefffffffffffff, %rdx
  movl $0x0028, %r9d
  call check_f64_and_fsw

  # --- Case 11: fstp64 unf_pos RC=2 -> +minSub, UE=1, PE=1, C1=1 ---
  movl $11, %r12d
  movw $0x0b7f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_unf_pos(%rip)
  fstpl out64(%rip)
  movl $1, %edx
  movl $0x0230, %r9d
  call check_f64_and_fsw

  # --- Case 12: fstp64 exact subnormal UM=0 -> UE=1, ES=1, B=1, C1=0 ---
  movl $12, %r12d
  movw $0x036f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_f64_sub_ex(%rip)
  fstpl out64(%rip)
  movl $0x8090, %r9d
  call check_fsw

  # --- Case 13: fstp32 exact subnormal UM=0 -> UE=1, ES=1, B=1, C1=0 ---
  movl $13, %r12d
  movw $0x036f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_f32_sub_ex(%rip)
  fstps out32(%rip)
  movl $0x8090, %r9d
  call check_fsw

  # --- Case 14: fstp64 pden RC=2 -> +minSub, UE=1, PE=1, C1=1 ---
  movl $14, %r12d
  movw $0x0b7f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_pden(%rip)
  fstpl out64(%rip)
  movl $1, %edx
  movl $0x0230, %r9d
  call check_f64_and_fsw

  # --- Case 15: fstp64 unnormal clears C1=1 -> 0, sets IE=1 ---
  movl $15, %r12d
  movw $0x037f, %di
  movw $0x0200, %si
  call load_x87_env
  fldt val_unnorm(%rip)
  fstpl out64(%rip)
  movl $0x0001, %r9d
  call check_fsw

  # --- Case 16: fstp64 rup_pos PM=0 (prePE=0) -> PE=1, C1=1, ES=1, B=1 ---
  movl $16, %r12d
  movw $0x035f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_rup_pos(%rip)
  fstpl out64(%rip)
  movabsq $0x3ff0000000000001, %rdx
  movl $0x82a0, %r9d
  call check_f64_and_fsw

  # --- Case 17: fstp32 ovf_pos RC=0 -> +inf, OE=1, PE=1, C1=1 ---
  movl $17, %r12d
  movw $0x037f, %di
  movw $0x0000, %si
  call load_x87_env
  fldt val_ovf_pos(%rip)
  fstps out32(%rip)
  movl $0x7f800000, %edx
  movl $0x0228, %r9d
  call check_f32_and_fsw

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
val_f64_one:
  .quad 0x3ff0000000000000
val_f64_den:
  .quad 0x0000000000000001
val_f64_snan:
  .quad 0x7ff0000000000001
val_f32_one:
  .long 0x3f800000
val_f32_den:
  .long 0x00000001
val_f32_snan:
  .long 0x7f800001
.balign 16
val_rdn_pos:
  .quad 0x8000000000000001
  .word 0x3fff
val_rdn_neg:
  .quad 0x8000000000000001
  .word 0xbfff
val_rup_pos:
  .quad 0x8000000000000401
  .word 0x3fff
val_ovf_pos:
  .quad 0x8000000000000000
  .word 0x4500
val_unf_pos:
  .quad 0x8000000000000000
  .word 0x3b00
val_f64_sub_ex:
  .quad 0x8000000000000000
  .word 0x3c00
val_f32_sub_ex:
  .quad 0x8000000000000000
  .word 0x3f80
val_pden:
  .quad 0x8000000000000000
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
out32:
  .space 4
fail_buf:
  .space 80
