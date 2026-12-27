/* SPDX-License-Identifier: MIT */
/* Cross-vendor (Intel + AMD x86-64 SDM-identical) native fixture verifying:
 * - x87 unmasked OE/UE (+/-24576 exponent adjust, PE, C1, ES, B, result bits)
 * - x87 masked OE RN/RZ (PE, C1, result bits)
 * - x87 stack overflow/underflow (SF, IE, C1)
 * - x87 FLDENV ES/B recomputation and FBLD stale C1 clear + signed -0
 * - SSE2 FTZ tininess-before-rounding & DAZ/NaN/DE/ZE/IE rules
 * Exit 0 on PASS, 1 on FAIL with 68-byte stderr diagnostic.
 */
.section .data
.align 16
env_buf:
    .space 32
res80:
    .space 16
max80:
    .byte 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xfe,0x7f,0,0,0,0,0,0
min80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0x01,0x00,0,0,0,0,0,0
two80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0x00,0x40,0,0,0,0,0,0
half80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0xfe,0x3f,0,0,0,0,0,0
three80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xc0,0x00,0x40,0,0,0,0,0,0
one_third80:
    .byte 0xab,0xaa,0xaa,0xaa,0xaa,0xaa,0xaa,0xaa,0xfd,0x3f,0,0,0,0,0,0
two_16383:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0xfe,0x7f,0,0,0,0,0,0
bcd_neg0:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0,0,0,0,0,0
mxcsr_tmp:
    .long 0

msg_pass:
    .ascii "PASS\n"
.equ msg_pass_len, . - msg_pass

/* 68 bytes total: "FAIL: elf-native-x87-env-stack-and-sse case=NN got=XXXXXXXXXXXXXXXX\n" */
msg_fail:
    .ascii "FAIL: elf-native-x87-env-stack-and-sse case=00 got=0000000000000000\n"
.equ msg_fail_len, . - msg_fail
hex_chars:
    .ascii "0123456789abcdef"

.section .text
.global _start

/* Clobbers rax, rcx, rdx, rsi, rdi. Inputs: r12d = case, r13 = got. */
.Lfail:
    lea msg_fail(%rip), %rsi
    mov %r12d, %eax
    xor %edx, %edx
    mov $10, %ecx
    div %ecx
    add $'0', %al
    add $'0', %dl
    mov %al, 44(%rsi)
    mov %dl, 45(%rsi)
    lea hex_chars(%rip), %rdi
    mov %r13, %rax
    mov $16, %ecx
1:
    rol $4, %rax
    mov %eax, %edx
    and $0x0f, %edx
    movb (%rdi,%rdx,1), %dl
    mov %dl, 51(%rsi,%r14,1)
    inc %r14
    dec %ecx
    jnz 1b
    mov $1, %eax
    mov $2, %edi
    mov $msg_fail_len, %edx
    syscall
    mov $60, %eax
    mov $1, %edi
    syscall

/* Prepare env_buf with fcw = %di, fsw = %si (all stack slots empty). */
.Lprep_env:
    fninit
    fnstenv env_buf(%rip)
    movzwl %di, %eax
    mov %eax, env_buf(%rip)
    movzwl %si, %eax
    mov %eax, env_buf+4(%rip)
    fldenv env_buf(%rip)
    ret

/* Check FSW low+high mask (0x82bf: B, C1, ES, PE, UE, OE, ZE, DE, IE) equals %dx. */
.Lchk_sw:
    and $0x82bf, %eax
    cmp %edx, %eax
    jne 1f
    ret
1:
    mov %rax, %r13
    xor %r14, %r14
    jmp .Lfail

_start:
    xor %r14, %r14

    /* Case 1: faddp(max, max) OM=0 RN (stale C1=1) -> OE=1, PE=0, C1=0, ES=1, B=1, res=1fff:ffff... */
    mov $1, %r12d
    mov $0x0377, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt max80(%rip)
    fldt max80(%rip)
    faddp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8088, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x1fff, %eax
    jne .Lfail_res16
    mov res80(%rip), %rax
    mov $-1, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64

    /* Case 2: fmulp(max, 2) OM=0 RN (stale C1=1) -> OE=1, PE=0, C1=0, ES=1, B=1, res=1fff:ffff... */
    mov $2, %r12d
    mov $0x0377, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt max80(%rip)
    fldt two80(%rip)
    fmulp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8088, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x1fff, %eax
    jne .Lfail_res16
    mov res80(%rip), %rax
    mov $-1, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64

    /* Case 3: fmulp(max, max) OM=0 RN -> OE=1, PE=1, C1=0, ES=1, B=1, res=5ffe:fffe */
    mov $3, %r12d
    mov $0x0377, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt max80(%rip)
    fldt max80(%rip)
    fmulp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x80a8, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x5ffe, %eax
    jne .Lfail_res16
    mov res80(%rip), %rax
    mov $-2, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64

    /* Case 4: fmulp(max, max) OM=0 RU -> OE=1, PE=1, C1=1, ES=1, B=1, res=5ffe:ffff */
    mov $4, %r12d
    mov $0x0b77, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt max80(%rip)
    fldt max80(%rip)
    fmulp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x82a8, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x5ffe, %eax
    jne .Lfail_res16
    mov res80(%rip), %rax
    mov $-1, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64

    /* Case 5: faddp(max, min) OM=0 RU -> OE=1, PE=1, C1=1, ES=1, B=1, res=1fff:8000... */
    mov $5, %r12d
    mov $0x0b77, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt max80(%rip)
    fldt min80(%rip)
    faddp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x82a8, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x1fff, %eax
    jne .Lfail_res16
    mov res80(%rip), %rax
    mov $0x8000000000000000, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64

    /* Case 6: fmulp(min, 0.5) UM=0 RN (stale C1=1) -> UE=1, PE=0, C1=0, ES=1, B=1, res=6000:8000... */
    mov $6, %r12d
    mov $0x036f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt min80(%rip)
    fldt half80(%rip)
    fmulp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8090, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x6000, %eax
    jne .Lfail_res16
    mov res80(%rip), %rax
    mov $0x8000000000000000, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64

    /* Case 7: fdivrp(min, 3) UM=0 RN -> UE=1, PE=1, C1=1, ES=1, B=1, res=5fff:aaaa...ab */
    mov $7, %r12d
    mov $0x036f, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt min80(%rip)
    fldt three80(%rip)
    fdivrp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x82b0, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x5fff, %eax
    jne .Lfail_res16
    mov res80(%rip), %rax
    mov $0xaaaaaaaaaaaaaaab, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64

    /* Case 8: fdivrp(max, 1/3) OM=0 RN -> OE=1, PE=1, C1=1, ES=1, B=1, res=2000:bfff... */
    mov $8, %r12d
    mov $0x0377, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt max80(%rip)
    fldt one_third80(%rip)
    fdivrp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x82a8, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x2000, %eax
    jne .Lfail_res16
    mov res80(%rip), %rax
    mov $0xbfffffffffffffff, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64

    /* Case 9: faddp(max, max) OM=1 RN -> OE=1, PE=1, C1=1, ES=0, B=0, +Inf */
    mov $9, %r12d
    mov $0x037f, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt max80(%rip)
    fldt max80(%rip)
    faddp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fstpt res80(%rip)
    mov $0x0228, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x7fff, %eax
    jne .Lfail_res16

    /* Case 10: faddp(max, max) OM=1 RZ -> OE=1, PE=1, C1=0, ES=0, B=0, max80 */
    mov $10, %r12d
    mov $0x0f7f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt max80(%rip)
    fldt max80(%rip)
    faddp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fstpt res80(%rip)
    mov $0x0028, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x7ffe, %eax
    jne .Lfail_res16

    /* Case 11: faddp(2^16383, 2^16383) OM=0 PC=53 RN -> OE=1, PE=0, C1=0, ES=1, B=1 */
    mov $11, %r12d
    mov $0x0277, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt two_16383(%rip)
    fldt two_16383(%rip)
    faddp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8088, %edx
    call .Lchk_sw

    /* Case 12: faddp(2^16383, 2^16383) OM=1 PC=53 RN -> OE=1, PE=1, C1=1, ES=0, B=0 */
    mov $12, %r12d
    mov $0x027f, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt two_16383(%rip)
    fldt two_16383(%rip)
    faddp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    fstpt res80(%rip)
    mov $0x0228, %edx
    call .Lchk_sw

    /* Case 13: stack underflow (faddp on empty stack, stale C1=1) -> SF=1, IE=1, C1=0 */
    mov $13, %r12d
    mov $0x037f, %di
    mov $0x0200, %si
    call .Lprep_env
    faddp %st(0), %st(1)
    fnstsw %ax
    movzwl %ax, %eax
    and $0x0241, %eax
    cmp $0x0041, %eax
    jne .Lfail_res16

    /* Case 14: stack overflow (9x fld1) -> SF=1, IE=1, C1=1 */
    mov $14, %r12d
    mov $0x037f, %di
    mov $0x0000, %si
    call .Lprep_env
    fld1; fld1; fld1; fld1; fld1; fld1; fld1; fld1
    fld1
    fnstsw %ax
    movzwl %ax, %eax
    and $0x0241, %eax
    cmp $0x0241, %eax
    jne .Lfail_res16

    /* Case 15: FLDENV recomputes ES=0, B=0 when IE=1, IM=1, ES=1 */
    mov $15, %r12d
    mov $0x037f, %di
    mov $0x0081, %si
    call .Lprep_env
    fnstsw %ax
    movzwl %ax, %eax
    and $0x8081, %eax
    cmp $0x0001, %eax
    jne .Lfail_res16

    /* Case 16: FLDENV recomputes ES=1, B=1 when IE=1, IM=0, ES=0 */
    mov $16, %r12d
    mov $0x037e, %di
    mov $0x0001, %si
    call .Lprep_env
    fnstsw %ax
    movzwl %ax, %eax
    and $0x8081, %eax
    cmp $0x8081, %eax
    jne .Lfail_res16

    /* Case 17: FBLD(-0) clears stale C1=1 and preserves -0.0 sign */
    mov $17, %r12d
    mov $0x037f, %di
    mov $0x0200, %si
    call .Lprep_env
    fbld bcd_neg0(%rip)
    fnstsw %ax
    movzwl %ax, %eax
    fstpt res80(%rip)
    and $0x0201, %eax
    cmp $0x0000, %eax
    jne .Lfail_res16
    movzwl res80+8(%rip), %eax
    cmp $0x8000, %eax
    jne .Lfail_res16

    /* Case 18: SSE2 MULSD DBL_MIN*(1-2^-53) with FTZ=1, RN -> +0.0, fl=0x30 (UE|PE) */
    mov $18, %r12d
    movl $0x9f80, mxcsr_tmp(%rip)
    ldmxcsr mxcsr_tmp(%rip)
    mov $0x3fefffffffffffff, %rax
    movq %rax, %xmm0
    mov $0x0010000000000000, %rax
    movq %rax, %xmm1
    mulsd %xmm1, %xmm0
    stmxcsr mxcsr_tmp(%rip)
    movq %xmm0, %rax
    test %rax, %rax
    jnz .Lfail_res64
    mov mxcsr_tmp(%rip), %eax
    and $0x3f, %eax
    cmp $0x30, %eax
    jne .Lfail_res16

    /* Case 19: SSE2 DIVSD(den, 0) DAZ=0 -> +Inf, fl=0x04 (ZE only) */
    mov $19, %r12d
    movl $0x1f80, mxcsr_tmp(%rip)
    ldmxcsr mxcsr_tmp(%rip)
    mov $1, %eax
    movq %rax, %xmm0
    pxor %xmm1, %xmm1
    divsd %xmm1, %xmm0
    stmxcsr mxcsr_tmp(%rip)
    mov mxcsr_tmp(%rip), %eax
    and $0x3f, %eax
    cmp $0x04, %eax
    jne .Lfail_res16

    /* Case 20: SSE2 DIVSD(den, 0) DAZ=1 -> qNaN indef, fl=0x01 (IE only) */
    mov $20, %r12d
    movl $0x1fc0, mxcsr_tmp(%rip)
    ldmxcsr mxcsr_tmp(%rip)
    mov $1, %eax
    movq %rax, %xmm0
    pxor %xmm1, %xmm1
    divsd %xmm1, %xmm0
    stmxcsr mxcsr_tmp(%rip)
    movq %xmm0, %rax
    mov $0xfff8000000000000, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64
    mov mxcsr_tmp(%rip), %eax
    and $0x3f, %eax
    cmp $0x01, %eax
    jne .Lfail_res16

    /* Case 21: SSE2 SQRTSD(-den) DAZ=1 -> -0.0, fl=0x00 */
    mov $21, %r12d
    movl $0x1fc0, mxcsr_tmp(%rip)
    ldmxcsr mxcsr_tmp(%rip)
    mov $0x8000000000000001, %rax
    movq %rax, %xmm0
    sqrtsd %xmm0, %xmm0
    stmxcsr mxcsr_tmp(%rip)
    movq %xmm0, %rax
    mov $0x8000000000000000, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64
    mov mxcsr_tmp(%rip), %eax
    and $0x3f, %eax
    test %eax, %eax
    jnz .Lfail_res16

    /* Case 22: SSE2 SQRTSD(-0.0) DAZ=0 -> -0.0, fl=0x00 */
    mov $22, %r12d
    movl $0x1f80, mxcsr_tmp(%rip)
    ldmxcsr mxcsr_tmp(%rip)
    mov $0x8000000000000000, %rax
    movq %rax, %xmm0
    sqrtsd %xmm0, %xmm0
    stmxcsr mxcsr_tmp(%rip)
    movq %xmm0, %rax
    mov $0x8000000000000000, %rcx
    cmp %rcx, %rax
    jne .Lfail_res64
    mov mxcsr_tmp(%rip), %eax
    and $0x3f, %eax
    test %eax, %eax
    jnz .Lfail_res16

    /* PASS */
    mov $1, %eax
    mov $1, %edi
    lea msg_pass(%rip), %rsi
    mov $msg_pass_len, %edx
    syscall
    mov $60, %eax
    xor %edi, %edi
    syscall

.Lfail_res16:
    mov %rax, %r13
    xor %r14, %r14
    jmp .Lfail
.Lfail_res64:
    mov %rax, %r13
    xor %r14, %r14
    jmp .Lfail
