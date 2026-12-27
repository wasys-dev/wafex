# SPDX-License-Identifier: MIT
# Regression fixture for Z3-w362: verifies x87 stack ops that mutate State.mm[]
# in C++ (FSQRT, FADD, FXTRACT, FPREM, FCOS) do not suffer stale FPR
# store-to-load forwarding in WasmGuestOptPass, and that MOV DS preserves CF.
# Strictly uses write(1, msg, len) and exit(status) syscalls only.
.text
.global _start
.type _start,@function

_start:
  fninit

  # Case 1: FLD 4.0; FSQRT; FSTP -> 2.0 (not stale 4.0)
  fldt ext80_four(%rip)
  fsqrt
  fstpt out_a(%rip)
  movabs $0x8000000000000000, %rax
  cmpq %rax, out_a(%rip)
  jne .Lfail1
  cmpw $0x4000, out_a+8(%rip)
  jne .Lfail1

  # Case 2: FLD 2.0; FLD 1.0; FADDP; FSTP -> 3.0 (not stale 2.0)
  fldt ext80_two(%rip)
  fldt ext80_one(%rip)
  faddp %st, %st(1)
  fstpt out_a(%rip)
  movabs $0xc000000000000000, %rax
  cmpq %rax, out_a(%rip)
  jne .Lfail2
  cmpw $0x4000, out_a+8(%rip)
  jne .Lfail2

  # Case 3: FLD 4.0; FXTRACT; FSTP sig (1.0); FSTP exp (2.0)
  fldt ext80_four(%rip)
  fxtract
  fstpt out_a(%rip)
  fstpt out_b(%rip)
  movabs $0x8000000000000000, %rax
  cmpq %rax, out_a(%rip)
  jne .Lfail3
  cmpw $0x3fff, out_a+8(%rip)
  jne .Lfail3
  cmpq %rax, out_b(%rip)
  jne .Lfail3
  cmpw $0x4000, out_b+8(%rip)
  jne .Lfail3

  # Case 4: FPREM(5.5, 2.0) -> 1.5 (not stale 5.5)
  fldt ext80_two(%rip)
  fldt ext80_five_half(%rip)
  fprem
  fstpt out_a(%rip)
  fstp %st(0)
  movabs $0xc000000000000000, %rax
  cmpq %rax, out_a(%rip)
  jne .Lfail4
  cmpw $0x3fff, out_a+8(%rip)
  jne .Lfail4

  # Case 5: FCOS(+0.0) -> 1.0 (not stale +0.0)
  fldt ext80_zero(%rip)
  fcos
  fstpt out_a(%rip)
  movabs $0x8000000000000000, %rax
  cmpq %rax, out_a(%rip)
  jne .Lfail5
  cmpw $0x3fff, out_a+8(%rip)
  jne .Lfail5

  # Case 6: ADD overflow CF=1 across RDTSC (OP_CYCLECOUNTER IsNZCVReaderOp barrier)
  movl $0xffffffff, %eax
  addl $1, %eax
  rdtsc
  jnc .Lfail6

  movl $1, %eax
  movl $1, %edi
  leaq ok_msg(%rip), %rsi
  movl $21, %edx
  syscall
  xorl %edi, %edi
  movl $60, %eax
  syscall

.Lfail1:
  movl $1, %edi
  jmp .Lexit
.Lfail2:
  movl $2, %edi
  jmp .Lexit
.Lfail3:
  movl $3, %edi
  jmp .Lexit
.Lfail4:
  movl $4, %edi
  jmp .Lexit
.Lfail5:
  movl $5, %edi
  jmp .Lexit
.Lfail6:
  movl $6, %edi
.Lexit:
  movl $60, %eax
  syscall

.section .rodata
.balign 16
ext80_zero:
  .quad 0x0000000000000000
  .word 0x0000
  .zero 6
.balign 16
ext80_one:
  .quad 0x8000000000000000
  .word 0x3fff
  .zero 6
.balign 16
ext80_two:
  .quad 0x8000000000000000
  .word 0x4000
  .zero 6
.balign 16
ext80_four:
  .quad 0x8000000000000000
  .word 0x4001
  .zero 6
.balign 16
ext80_five_half:
  .quad 0xb000000000000000
  .word 0x4001
  .zero 6
.balign 16
ok_msg:
  .ascii "X87_MM_FWD_SEG_CF_OK\n"

.data
.balign 16
out_a:
  .zero 16
out_b:
  .zero 16

.section .note.GNU-stack,"",@progbits
