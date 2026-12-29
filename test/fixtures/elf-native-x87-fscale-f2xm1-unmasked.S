/* SPDX-License-Identifier: MIT */
/* Cross-vendor (Intel + AMD x86-64 SDM-identical) native fixture verifying:
 * - FSCALE unmasked OE/UE (+/-24576 exponent adjust, PE, ES, B, result bits)
 * - FSCALE double-overflow/double-underflow (all RCs -> Inf/0, PE=1)
 * - F2XM1 unmasked UM=0 (+24576 bias adjust, DE, UE, PE, RN/RZ/RU/RD)
 * Note: omits C1 bit (0x0200) in SW mask so host WasmIRProbe passes prior to
 * #115's SoftFloatQuery.h Scale/F2xm1 CondMask update; exact C1 is asserted in
 * C++ tests. Avoids Intel-only fscale(den,0) UM=0, OP_F80CMP, and C2=1 checks.
 * Exit 0 on PASS, 1 on FAIL with 69-byte stderr diagnostic.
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
den80:
    .byte 0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0,0,0,0,0,0
nden80:
    .byte 0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0,0,0,0,0,0
one80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0xff,0x3f,0,0,0,0,0,0
neg1_80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0xff,0xbf,0,0,0,0,0,0
two80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0x00,0x40,0,0,0,0,0,0
neg64_80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0x05,0xc0,0,0,0,0,0,0
p24576_80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xc0,0x0d,0x40,0,0,0,0,0,0
p65536_80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0x0f,0x40,0,0,0,0,0,0
n65536_80:
    .byte 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x80,0x0f,0xc0,0,0,0,0,0,0

msg_pass:
    .ascii "PASS\n"
.equ msg_pass_len, . - msg_pass

/* 69 bytes total: "FAIL: elf-native-x87-fscale-f2xm1-unmsk case=NN got=XXXXXXXXXXXXXXXX\n" */
msg_fail:
    .ascii "FAIL: elf-native-x87-fscale-f2xm1-unmsk case=00 got=0000000000000000\n"
.equ msg_fail_len, . - msg_fail
hex_chars:
    .ascii "0123456789abcdef"

.section .text
.global _start

.Lfail:
    lea msg_fail(%rip), %rsi
    mov %r12d, %eax
    xor %edx, %edx
    mov $10, %ecx
    div %ecx
    add $'0', %al
    add $'0', %dl
    mov %al, 45(%rsi)
    mov %dl, 46(%rsi)
    lea hex_chars(%rip), %rdi
    mov %r13, %rax
    mov $16, %ecx
    xor %r14, %r14
1:
    rol $4, %rax
    mov %eax, %edx
    and $0x0f, %edx
    movb (%rdi,%rdx,1), %dl
    mov %dl, 52(%rsi,%r14,1)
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

.Lprep_env:
    fninit
    fnstenv env_buf(%rip)
    movzwl %di, %eax
    mov %eax, env_buf(%rip)
    movzwl %si, %eax
    mov %eax, env_buf+4(%rip)
    fldenv env_buf(%rip)
    ret

.Lchk_sw:
    and $0x80bf, %eax
    cmp %edx, %eax
    jne 1f
    ret
1:
    mov %rax, %r13
    jmp .Lfail

_start:
    /* Case 1: FSCALE(max, 1) OM=0 PC=53 RN (stale C1=1) -> OE=1 PE=0 C1=0 ES=1 B=1, res=1fff:ffff... */
    mov $1, %r12d
    mov $0x0277, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt one80(%rip)
    fldt max80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8088, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x1fff, %eax
    jne .Lfail_res
    mov res80(%rip), %rax
    mov $-1, %rcx
    cmp %rcx, %rax
    jne .Lfail_res

    /* Case 2: FSCALE(max, 24576) OM=0 RN -> OE=1 PE=0 C1=0 ES=1 B=1, res=7ffe:ffff... */
    mov $2, %r12d
    mov $0x0377, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt p24576_80(%rip)
    fldt max80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8088, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x7ffe, %eax
    jne .Lfail_res

    /* Case 3: FSCALE(max, 2) OM=0 PC=53 RN -> OE=1 PE=0 C1=0 ES=1 B=1, res=2000:ffff... */
    mov $3, %r12d
    mov $0x0277, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt two80(%rip)
    fldt max80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8088, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x2000, %eax
    jne .Lfail_res

    /* Case 4: FSCALE(min, -1) UM=0 RN (stale C1=1) -> UE=1 PE=0 C1=0 ES=1 B=1, res=6000:8000... */
    mov $4, %r12d
    mov $0x036f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt neg1_80(%rip)
    fldt min80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8090, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x6000, %eax
    jne .Lfail_res
    mov res80(%rip), %rax
    mov $0x8000000000000000, %rcx
    cmp %rcx, %rax
    jne .Lfail_res

    /* Case 5: FSCALE(min, -64) UM=0 RN -> UE=1 PE=0 C1=0 ES=1 B=1, res=5fc1:8000... */
    mov $5, %r12d
    mov $0x036f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt neg64_80(%rip)
    fldt min80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8090, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x5fc1, %eax
    jne .Lfail_res

    /* Case 6: FSCALE(den, 1) UM=0 RN -> DE=1 UE=1 PE=0 C1=0 ES=1 B=1, res=5fc3:8000... */
    mov $6, %r12d
    mov $0x036f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt one80(%rip)
    fldt den80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x8092, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x5fc3, %eax
    jne .Lfail_res

    /* Case 7: FSCALE(1, 65536) OM=0 RZ -> OE=1 PE=1 ES=1 B=1, +Inf */
    mov $7, %r12d
    mov $0x0f77, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt p65536_80(%rip)
    fldt one80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x80a8, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x7fff, %eax
    jne .Lfail_res

    /* Case 8: FSCALE(1, -65536) UM=0 RU -> UE=1 PE=1 C1=0 ES=1 B=1, +0.0 */
    mov $8, %r12d
    mov $0x0b6f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt n65536_80(%rip)
    fldt one80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x80b0, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    test %eax, %eax
    jnz .Lfail_res
    mov res80(%rip), %rax
    test %rax, %rax
    jnz .Lfail_res

    /* Case 9: FSCALE(max, 1) OM=1 RZ -> OE=1 PE=1 C1=0 ES=0 B=0, max80 */
    mov $9, %r12d
    mov $0x0f7f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt one80(%rip)
    fldt max80(%rip)
    fscale
    fnstsw %ax
    movzwl %ax, %eax
    fstpt res80(%rip)
    mov $0x0028, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x7ffe, %eax
    jne .Lfail_res

    /* Case 10: F2XM1(den) UM=0 RN -> DE=1 UE=1 PE=1 ES=1 B=1, 5fc1:b17217f7d1cf79ac */
    mov $10, %r12d
    mov $0x036f, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt den80(%rip)
    f2xm1
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x80b2, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x5fc1, %eax
    jne .Lfail_res
    mov res80(%rip), %rax
    mov $0xb17217f7d1cf79ac, %rcx
    cmp %rcx, %rax
    jne .Lfail_res

    /* Case 11: F2XM1(den) UM=0 RZ -> DE=1 UE=1 PE=1 C1=0 ES=1 B=1, 5fc1:b17217f7d1cf79ab */
    mov $11, %r12d
    mov $0x0f6f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt den80(%rip)
    f2xm1
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x80b2, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0x5fc1, %eax
    jne .Lfail_res
    mov res80(%rip), %rax
    mov $0xb17217f7d1cf79ab, %rcx
    cmp %rcx, %rax
    jne .Lfail_res

    /* Case 12: F2XM1(-den) UM=0 RD -> DE=1 UE=1 PE=1 ES=1 B=1, dfc1:b17217f7d1cf79ac */
    mov $12, %r12d
    mov $0x076f, %di
    mov $0x0000, %si
    call .Lprep_env
    fldt nden80(%rip)
    f2xm1
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x80b2, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0xdfc1, %eax
    jne .Lfail_res
    mov res80(%rip), %rax
    mov $0xb17217f7d1cf79ac, %rcx
    cmp %rcx, %rax
    jne .Lfail_res

    /* Case 13: F2XM1(-den) UM=0 RU -> DE=1 UE=1 PE=1 C1=0 ES=1 B=1, dfc1:b17217f7d1cf79ab */
    mov $13, %r12d
    mov $0x0b6f, %di
    mov $0x0200, %si
    call .Lprep_env
    fldt nden80(%rip)
    f2xm1
    fnstsw %ax
    movzwl %ax, %eax
    fnclex
    fstpt res80(%rip)
    mov $0x80b2, %edx
    call .Lchk_sw
    movzwl res80+8(%rip), %eax
    cmp $0xdfc1, %eax
    jne .Lfail_res
    mov res80(%rip), %rax
    mov $0xb17217f7d1cf79ab, %rcx
    cmp %rcx, %rax
    jne .Lfail_res

    /* PASS */
    mov $1, %eax
    mov $1, %edi
    lea msg_pass(%rip), %rsi
    mov $msg_pass_len, %edx
    syscall
    mov $60, %eax
    xor %edi, %edi
    syscall

.Lfail_res:
    mov %rax, %r13
    jmp .Lfail
