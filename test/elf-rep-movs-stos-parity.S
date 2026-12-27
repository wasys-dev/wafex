# SPDX-License-Identifier: MIT
# Minimal REP STOSB/MOVSB repro: inputs/outputs published via memory slots.
.global _start
.text
.equ WRITE, 1
.equ EXIT, 60
_start:
  # S1: rep stosb 12 x 0x41 at buf+250, DF=0.
  lea buf+250(%rip), %rdi
  movl $0x41, %eax
  movq $12, %rcx
  movq %rdi, slots(%rip)
  movq %rcx, slots+8(%rip)
  movq %rax, slots+16(%rip)
  call pr3
  movq slots(%rip), %rdi
  movq slots+8(%rip), %rcx
  movq slots+16(%rip), %rax
  rep stosb
  movq %rdi, slots(%rip)
  movq %rcx, slots+8(%rip)
  movq %rax, slots+16(%rip)
  call pr3
  lea buf+246(%rip), %rdi
  call dump16

  # S2: rep stosb 12 x 0x41 at buf+250, DF=1 (backward).
  std
  lea buf+250(%rip), %rdi
  movl $0x41, %eax
  movq $12, %rcx
  rep stosb
  cld
  lea buf+238(%rip), %rdi
  call dump16

  # S3: rep stosb 2000 x 0x5A at buf+1000 (crosses the 1024-element slice).
  lea buf+1000(%rip), %rdi
  movl $0x5A, %eax
  movq $2000, %rcx
  rep stosb
  lea buf+996(%rip), %rdi
  call dump16
  lea buf+2996(%rip), %rdi
  call dump16

  # S4: rep stosb with RCX=0: exact no-op (rdi unchanged).
  lea buf+4200(%rip), %rdi
  movl $0x99, %eax
  movq $0, %rcx
  rep stosb
  movq %rdi, slots(%rip)
  movq %rcx, slots+8(%rip)
  movq %rax, slots+16(%rip)
  call pr3r

  # S5: rep stosb with RCX=1.
  lea buf+4400(%rip), %rdi
  movl $0x99, %eax
  movq $1, %rcx
  rep stosb
  lea buf+4396(%rip), %rdi
  call dump16

  # Fill the M1 source with a nonzero pattern.
  lea buf+100(%rip), %rdi
  movl $0x66, %eax
  movq $20, %rcx
  rep stosb

  # M1: rep movsb 20 bytes from buf+100 to buf+600.
  lea buf+100(%rip), %rsi
  lea buf+600(%rip), %rdi
  movq $20, %rcx
  movq %rdi, slots(%rip)
  movq %rcx, slots+8(%rip)
  movq %rsi, slots+16(%rip)
  call pr3
  movq slots(%rip), %rdi
  movq slots+8(%rip), %rcx
  movq slots+16(%rip), %rsi
  rep movsb
  movq %rdi, slots(%rip)
  movq %rcx, slots+8(%rip)
  movq %rsi, slots+16(%rip)
  call pr3
  lea buf+596(%rip), %rdi
  call dump16

  # M2: rep movsb backward (DF=1) 16 bytes from buf+400 to buf+800.
  std
  lea buf+400(%rip), %rsi
  lea buf+800(%rip), %rdi
  movq $16, %rcx
  rep movsb
  cld
  lea buf+784(%rip), %rdi
  call dump16

  movq $EXIT, %rax
  xorl %edi, %edi
  syscall

# pr3r: prints "R=" + 24 hex digits (slots: rdi, rcx, rax) + "\n" without
# reloading: used right after slot stores.
pr3r:
  lea hex_digits(%rip), %r10
  lea rbuf+2(%rip), %r11
  lea slots(%rip), %r9
  movq $3, %rbx
plr:
  movq (%r9), %rax
  movq $8, %rbp
pdr:
    movl %eax, %r8d
    andl $0xF, %r8d
    movzbl (%r10,%r8), %edx
    movb %dl, (%r11)
    incq %r11
    shrq $4, %rax
    decq %rbp
    jnz pdr
  addq $8, %r9
  decq %rbx
  jnz plr
  movq $WRITE, %rax
  movq $1, %rdi
  lea rbuf(%rip), %rsi
  movq $51, %rdx
  syscall
  ret

# pr3: prints "R=" + 48 hex digits (slots: rdi, rcx, rax) + "\n".
pr3:
  lea hex_digits(%rip), %r10
  lea rbuf+2(%rip), %r11
  lea slots(%rip), %r9
  movq $3, %rbx
pl:
  movq (%r9), %rax
  movq $8, %rbp
pd:
    movl %eax, %r8d
    andl $0xF, %r8d
    movzbl (%r10,%r8), %edx
    movb %dl, (%r11)
    incq %r11
    shrq $4, %rax
    decq %rbp
    jnz pd
  addq $8, %r9
  decq %rbx
  jnz pl
  movq $WRITE, %rax
  movq $1, %rdi
  lea rbuf(%rip), %rsi
  movq $51, %rdx
  syscall
  ret

# dump16(rdi): prints "X=" + 32 hex digits for 16 bytes at rdi + "\n".
dump16:
  lea hex_digits(%rip), %r10
  lea dbuf+2(%rip), %r11
  movq $16, %rcx
dlp:
    movzbl (%rdi), %eax
    movl %eax, %r8d
    shrl $4, %r8d
    movzbl (%r10,%r8), %r9d
    movb %r9b, (%r11)
    incq %r11
    movl %eax, %r8d
    andl $0xF, %r8d
    movzbl (%r10,%r8), %r9d
    movb %r9b, (%r11)
    incq %r11
    incq %rdi
    decq %rcx
    jnz dlp
  movq $WRITE, %rax
  movq $1, %rdi
  lea dbuf(%rip), %rsi
  movq $35, %rdx
  syscall
  ret

.data
.align 4096
buf:      .space 8192
slots:    .space 24
hex_digits: .asciz "0123456789abcdef"
rbuf: .ascii "R=000000000000000000000000000000000000000000000000\n"
dbuf: .ascii "X=00000000000000000000000000000000\n"
