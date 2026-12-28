/* SPDX-License-Identifier: MIT */
/* Native x86-64 fixture exercising the exact SSE2 memchr loop shape from
 * paired search benchmarks (movdqu / pcmpeqb / pmovmskb / test / jne /
 * add +16 / lea len+idx / add -16 / add -16 / cmp 15 / ja) across:
 *   - 64 KiB multi-page scan (no match & matches at key boundaries)
 *   - 4 KiB cross-page boundaries (4095, 4096, 4097)
 *   - aligned and unaligned buffer starts
 *   - byte 0, 15, 16, 31, 48, 63, mid-buffer, and last-byte matches
 *   - writable/aliased needle page (no stores inside loop)
 *   - short tails (0, 1, 15, 16, 31, 32)
 */
.text
.globl _start

/* rdi = buf, rsi = len, rdx = needle16_ptr -> rax = first matching offset or -1 */
.p2align 4
sse2_memchr_loop_const:
    push %rbx
    push %r14
    mov %rdi, %r14
    mov %rsi, %rbx
    cmp $0x10, %rbx
    jb .Ltail_const
    xor %ecx, %ecx
    mov %r14, %rdx
.p2align 4
.Lhdr_const:
    movdqu (%rdx), %xmm0
    pcmpeqb needle_const(%rip), %xmm0
    pmovmskb %xmm0, %esi
    test %esi, %esi
    jne .Lmatch_const
    add $0x10, %rdx
    lea (%rbx, %rcx, 1), %rsi
    add $-0x10, %rsi
    add $-0x10, %rcx
    cmp $0xf, %rsi
    ja .Lhdr_const
    lea (%rbx, %rcx, 1), %rdi
    neg %rcx
    jmp .Ltail_common_const
.Ltail_const:
    mov %rbx, %rdi
    xor %ecx, %ecx
    mov %r14, %rdx
.Ltail_common_const:
    mov $-1, %rax
    test %rdi, %rdi
    je .Ldone_const
    movzbl needle_const(%rip), %esi
.Ltail_byte_const:
    movzbl (%rdx), %r8d
    cmp %sil, %r8b
    je .Lfound_tail_const
    inc %rdx
    inc %rcx
    dec %rdi
    jne .Ltail_byte_const
    jmp .Ldone_const
.Lmatch_const:
    bsf %esi, %esi
    neg %rcx
    lea (%rcx, %rsi, 1), %rax
    jmp .Ldone_const
.Lfound_tail_const:
    mov %rcx, %rax
.Ldone_const:
    pop %r14
    pop %rbx
    ret

/* rdi = buf, rsi = len, rdx = needle16_ptr -> rax = first matching offset or -1 */
.p2align 4
sse2_memchr_loop_reg:
    push %rbx
    push %r14
    push %r15
    mov %rdi, %r14
    mov %rsi, %rbx
    mov %rdx, %r15
    cmp $0x10, %rbx
    jb .Ltail_reg
    xor %ecx, %ecx
    mov %r14, %rdx
.p2align 4
.Lhdr_reg:
    movdqu (%rdx), %xmm0
    pcmpeqb (%r15), %xmm0
    pmovmskb %xmm0, %esi
    test %esi, %esi
    jne .Lmatch_reg
    add $0x10, %rdx
    lea (%rbx, %rcx, 1), %rsi
    add $-0x10, %rsi
    add $-0x10, %rcx
    cmp $0xf, %rsi
    ja .Lhdr_reg
    lea (%rbx, %rcx, 1), %rdi
    neg %rcx
    jmp .Ltail_common_reg
.Ltail_reg:
    mov %rbx, %rdi
    xor %ecx, %ecx
    mov %r14, %rdx
.Ltail_common_reg:
    mov $-1, %rax
    test %rdi, %rdi
    je .Ldone_reg
    movzbl (%r15), %esi
.Ltail_byte_reg:
    movzbl (%rdx), %r8d
    cmp %sil, %r8b
    je .Lfound_tail_reg
    inc %rdx
    inc %rcx
    dec %rdi
    jne .Ltail_byte_reg
    jmp .Ldone_reg
.Lmatch_reg:
    bsf %esi, %esi
    neg %rcx
    lea (%rcx, %rsi, 1), %rax
    jmp .Ldone_reg
.Lfound_tail_reg:
    mov %rcx, %rax
.Ldone_reg:
    pop %r15
    pop %r14
    pop %rbx
    ret

.Lclear_buf:
    lea buf(%rip), %rdi
    mov $0x1111111111111111, %rax
    mov $(65568 / 8), %ecx
    rep stosq
    ret

.Lfail:
    mov $1, %eax
    mov $2, %edi
    lea fail_msg(%rip), %rsi
    mov $fail_msg_len, %edx
    syscall
    mov $60, %eax
    mov $1, %edi
    syscall

_start:
    /* Case 1: 64 KiB no match (aligned) */
    call .Lclear_buf
    lea buf(%rip), %rdi
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $-1, %rax
    jne .Lfail

    /* Case 2: 64 KiB match at byte 0 */
    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 0(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $0, %rax
    jne .Lfail

    /* Case 3: byte 15, 16, 31, 48, 63, 4095, 4096, 4097, 32768, 65535 */
    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 15(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $15, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 16(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $16, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 31(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $31, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 48(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $48, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 63(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $63, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 4095(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $4095, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 4096(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $4096, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 4097(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $4097, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 32768(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $32768, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 65535(%rdi)
    mov $65536, %rsi
    call sse2_memchr_loop_const
    cmp $65535, %rax
    jne .Lfail

    /* Case 4: unaligned start (+7) crossing page boundaries */
    call .Lclear_buf
    lea buf+7(%rip), %rdi
    movb $0x5a, 4089(%rdi)
    mov $65500, %rsi
    call sse2_memchr_loop_const
    cmp $4089, %rax
    jne .Lfail

    /* Case 5: writable/aliased needle inside scanned buffer */
    call .Lclear_buf
    lea buf(%rip), %rdi
    mov $0x5a5a5a5a5a5a5a5a, %rax
    mov %rax, 128(%rdi)
    mov %rax, 136(%rdi)
    lea 128(%rdi), %rdx
    mov $65536, %rsi
    call sse2_memchr_loop_reg
    cmp $128, %rax
    jne .Lfail

    /* Case 6: short tails (0, 1, 15, 16, 31, 32) */
    call .Lclear_buf
    lea buf(%rip), %rdi
    xor %esi, %esi
    call sse2_memchr_loop_const
    cmp $-1, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 0(%rdi)
    mov $1, %rsi
    call sse2_memchr_loop_const
    cmp $0, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 14(%rdi)
    mov $15, %rsi
    call sse2_memchr_loop_const
    cmp $14, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 15(%rdi)
    mov $16, %rsi
    call sse2_memchr_loop_const
    cmp $15, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 30(%rdi)
    mov $31, %rsi
    call sse2_memchr_loop_const
    cmp $30, %rax
    jne .Lfail

    call .Lclear_buf
    lea buf(%rip), %rdi
    movb $0x5a, 31(%rdi)
    mov $32, %rsi
    call sse2_memchr_loop_const
    cmp $31, %rax
    jne .Lfail

    /* Success */
    mov $1, %eax
    mov $1, %edi
    lea ok_msg(%rip), %rsi
    mov $ok_msg_len, %edx
    syscall
    mov $60, %eax
    xor %edi, %edi
    syscall

.section .rodata
.p2align 4
needle_const:
    .rept 16
    .byte 0x5a
    .endr
ok_msg:
    .ascii "SSE2_MEMCHR_BURST_OK\n"
.equ ok_msg_len, . - ok_msg
fail_msg:
    .ascii "SSE2_MEMCHR_BURST_FAIL\n"
.equ fail_msg_len, . - fail_msg

.bss
.p2align 12
buf:
    .skip 65568
