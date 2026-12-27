/* SPDX-License-Identifier: MIT */
    .text
    .p2align 4
    .globl grouped_copy_once
    .type grouped_copy_once, @function
grouped_copy_once:
    /* Match the grouped glibc loop's three loads, then three stores. */
    movq    %rcx, %r8
.Lgroup:
    movaps  16(%rsi), %xmm1
    movaps  32(%rsi), %xmm2
    .globl grouped_load3
grouped_load3:
    movaps  48(%rsi), %xmm3
    movaps  %xmm1, 16(%rdi)
    movaps  %xmm2, 32(%rdi)
    .globl grouped_store3
grouped_store3:
    movaps  %xmm3, 48(%rdi)
    addq    %rdx, %rdi
    addq    %rdx, %rsi
    cmpq    %rdi, %r8
    ja      .Lgroup
    ret
    .size grouped_copy_once, .-grouped_copy_once

    .section .note.GNU-stack,"",@progbits
