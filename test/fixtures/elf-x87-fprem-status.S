# SPDX-License-Identifier: MIT
.text
.globl _start
_start:
    fninit
    fldt two(%rip)
    fldt eleven_halves(%rip)
    fprem
    fnstsw %ax
    andw $0x473f, %ax
    cmpw $0x4000, %ax             # Truncated quotient 2, C3 set.
    jne fail
    fstpt result(%rip)
    fstp %st(0)
    movabs $0xc000000000000000, %r8
    cmpq %r8, result(%rip)
    jne fail
    cmpw $0x3fff, result+8(%rip)   # +1.5
    jne fail

    fldt two(%rip)
    fldt eleven_halves(%rip)
    fprem1
    fnstsw %ax
    andw $0x473f, %ax
    cmpw $0x4200, %ax             # Nearest quotient 3, C3 and C1 set.
    jne fail
    fstpt result(%rip)
    fstp %st(0)
    movabs $0x8000000000000000, %r8
    cmpq %r8, result(%rip)
    jne fail
    cmpw $0xbffe, result+8(%rip)   # -0.5
    jne fail

    fldt three(%rip)
    fldt large(%rip)
    fprem
    fnstsw %ax
    testw $0x0400, %ax
    jz fail
    movl $512, %ecx
partial:
    fprem
    fnstsw %ax
    testw $0x0400, %ax
    jz complete
    decl %ecx
    jnz partial
    jmp fail
complete:
    andw $0x473f, %ax
    cmpw $0x0300, %ax             # Quotient modulo 8 is 5.
    jne fail
    fstpt result(%rip)
    fstp %st(0)
    cmpq %r8, result(%rip)
    jne fail
    cmpw $0x3fff, result+8(%rip)   # 2^8192 mod 3 == 1.
    jne fail

    fldcw denormal_unmasked(%rip)
    fldt two(%rip)
    fldt subnormal(%rip)
    fprem
    fnstsw %ax
    andw $0x80bf, %ax
    cmpw $0x8082, %ax            # DE is pending, with ES and B.
    jne fail
    fnclex
    fstpt result(%rip)
    cmpq $1, result(%rip)
    jne fail
    cmpw $0, result+8(%rip)
    jne fail
    xorl %edi, %edi
    jmp exit
fail:
    movl $1, %edi
exit:
    movl $60, %eax
    syscall
.section .rodata
two:             .quad 0x8000000000000000
                 .word 0x4000
three:           .quad 0xc000000000000000
                 .word 0x4000
eleven_halves:   .quad 0xb000000000000000
                 .word 0x4001
large:           .quad 0x8000000000000000
                 .word 0x5fff
subnormal:       .quad 1
                 .word 0
denormal_unmasked: .word 0x037d
.bss
.balign 16
result: .skip 10
.section .note.GNU-stack,"",@progbits
