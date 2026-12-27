# SPDX-License-Identifier: MIT
# Differential REP string-op and stack-boundary parity fixture.
# Freestanding x86-64 using only write(1) and exit(60): a native run and a
# wafex run of this same ELF must print byte-identical output.
.global _start
.text
.equ WRITE, 1
.equ EXIT, 60

_start:
  # Save the initial ABI stack for later restore.
  movq %rsp, stack_top(%rip)

  # Fill src_buf with a recognizable 0x31..0x7E sawtooth pattern.
  lea src_buf(%rip), %rdi
  movq $4096, %rcx
  movl $0x30, %r8d
  fill_src:
    incl %r8d
    cmpl $0x7F, %r8d
    jne fill_skip
    movl $0x30, %r8d
  fill_skip:
    movl %r8d, %eax
    stosb
    decq %rcx
    jnz fill_src

  # Zero dst5 and scan ranges (bss is already zero; keep explicit for parity).

  # Stage 1: REP MOVSB forward (DF=0), unaligned across a page boundary.
  lea src_buf+131(%rip), %rsi
  lea dst_buf+253(%rip), %rdi
  movq $247, %rcx
  rep movsb
  lea dst_buf+253(%rip), %rdi
  movq $247, %rcx
  call fold_span

  # Stage 2: REP MOVSB backward (DF=1) across the same boundary.
  lea dst_buf+253+246(%rip), %rsi
  lea dst2_buf+253+246(%rip), %rdi
  std
  movq $247, %rcx
  rep movsb
  cld
  lea dst2_buf+253(%rip), %rdi
  movq $247, %rcx
  call fold_span

  # Stage 3: REP MOVSW / MOVSD / MOVSQ forward across pages.
  lea src_buf+131(%rip), %rsi
  lea dst3_buf+255(%rip), %rdi
  movw $80, %cx                   # 160 bytes ending at dst3_buf+415
  rep movsw
  lea src_buf+79(%rip), %rsi
  lea dst3_buf+399(%rip), %rdi
  movl $25, %ecx                  # 200 bytes, unaligned qword writes
  rep movsd
  lea src_buf+17(%rip), %rsi
  lea dst3_buf+191(%rip), %rdi
  movq $13, %rcx                  # 104 bytes
  rep movsq
  lea dst3_buf+191(%rip), %rdi
  movq $264, %rcx
  call fold_span

  # Stage 4: REP STOSB descending (DF=1) across a page boundary.
  lea dst4_buf+255(%rip), %rdi
  movl $0x41, %eax
  movq $300, %rcx                 # descends across the boundary below +255
  rep stosb
  lea dst4_buf(%rip), %rdi
  movq $300, %rcx
  call fold_span

  # Stage 5: REP STOSQ forward, unaligned start.
  lea dst5_buf+248(%rip), %rdi
  movabsq $0x1122334455667788, %rax
  movq $62, %rcx                  # 496 bytes across the boundary
  rep stosq
  lea dst5_buf+248(%rip), %rdi
  movq $496, %rcx
  call fold_span

  # Stage 6: REPNE SCASB (strlen pattern) crossing the page boundary.
  lea scan_buf+600(%rip), %rdi
  movl $0x7E, %eax
  stosb                           # plant the match byte past scan_buf+384
  lea scan_buf+384(%rip), %rdi
  movl $0x7E, %eax                # the match byte is planted above
  movq $256, %rcx
  repne scasb
  jne .Lfail
  movq %rcx, %rsi
  call fold_pair                  # folds final rdi and rcx

  # Stage 7: REPE CMPSB across the boundary: equal then unequal spans.
  lea dst_buf+253(%rip), %rsi
  lea dst2_buf+253(%rip), %rdi
  movq $247, %rcx
  repe cmpsb                      # identical stage-2 copy: equal
  jne .Lfail
  lea src_buf+131(%rip), %rsi
  lea scan_buf(%rip), %rdi
  movq $130, %rcx
  repe cmpsb                      # scan_buf is zero here: unequal at once
  je .Lfail
  movq %rsi, %rdi
  movq %rcx, %rsi
  call fold_pair

  # Stage 8: REP LODSB over a span (functional parity of consumed bytes).
  lea src_buf+120(%rip), %rsi
  xorl %ebx, %ebx
  movq $30, %rcx
  lodloop:
    lodsb
    addl %eax, %ebx
    loop lodloop
  movl %ebx, %edi
  movq $30, %rsi
  call fold_pair

  # Stage 9: PUSH/POP with RSP straddling a page boundary.
  lea guard_end(%rip), %rax
  addq $0xFFF, %rax
  andq $-4096, %rax               # first page boundary at/after guard_end
  subq $4, %rax                   # an 8-byte push straddles the boundary
  movq %rax, %rsp
  movl $0xCAFEBABE, %eax
  pushq %rax
  movq %rsp, %rdi                 # RSP after the straddling push
  popq %rbx
  movq stack_top(%rip), %rsp
  cmpl $0xCAFEBABE, %ebx
  jne .Lfail
  movq %rbx, %rdi
  movq $9, %rsi
  call fold_pair

  # Stage 10: CALL/RET with a straddling RSP.
  lea guard_end(%rip), %rax
  addq $0xFFF, %rax
  andq $-4096, %rax
  subq $4, %rax
  movq %rax, %rsp
  call straddle_probe
  movq stack_top(%rip), %rsp
  movq %rbx, %rdi
  movq $10, %rsi
  call fold_pair

  # Print the digest and exit 0.
  movl digest(%rip), %esi
  call print_hex32
  movq $EXIT, %rax
  xorl %edi, %edi
  syscall

.Lfail:
  movq $EXIT, %rax
  movq $7, %rdi
  syscall

# straddle_probe runs with RSP straddling the page boundary; the return
# address and its own push/pop both cross the boundary.
straddle_probe:
  pushq %rbp
  movq %rsp, %rbp
  movabsq $0x1234567890ABCDEF, %rax
  pushq %rax
  popq %rax
  movabsq $0xA5A5A5A55A5A5A5A, %rbx
  xorq %rax, %rbx
  leave
  ret

# fold_span: FNV-1a over rcx bytes at rdi; updates digest.
fold_span:
  movl digest(%rip), %r8d
  fnv_span:
    movzbl (%rdi), %r9d
    xorl %r9d, %r8d
    imull $16777619, %r8d, %r8d
    incq %rdi
    decq %rcx
    jnz fnv_span
  movl %r8d, digest(%rip)
  ret

# fold_pair: folds the low 8 bytes of rdi then rsi into the digest.
fold_pair:
  movl digest(%rip), %r8d
  movq %rdi, %r10
  movq $8, %r11
  fnv_rdi:
    movzbl %r10b, %r9d
    xorl %r9d, %r8d
    imull $16777619, %r8d, %r8d
    shrq $8, %r10
    decq %r11
    jnz fnv_rdi
  movq %rsi, %r10
  movq $8, %r11
  fnv_rsi:
    movzbl %r10b, %r9d
    xorl %r9d, %r8d
    imull $16777619, %r8d, %r8d
    shrq $8, %r10
    decq %r11
    jnz fnv_rsi
  movl %r8d, digest(%rip)
  ret

# print_hex32(esi=value): writes "CS=xxxxxxxx\n" to stdout.
print_hex32:
  lea hex_digits(%rip), %r10
  lea out_line+10(%rip), %r11     # last hex char slot
  movl $8, %ecx
  print_loop:
    movl %esi, %eax
    andl $0xF, %eax
    movb (%r10,%rax), %al
    movb %al, (%r11)
    decq %r11
    shrl $4, %esi
    decl %ecx
    jnz print_loop
  movq $WRITE, %rax
  movq $1, %rdi
  lea out_line(%rip), %rsi
  movq $12, %rdx
  syscall
  ret

.data
.align 4096
src_buf:    .space 4096
dst_buf:    .space 4096
dst2_buf:   .space 4096
dst3_buf:   .space 4096
dst4_buf:   .space 4096
dst5_buf:   .space 4096
scan_buf:   .space 4096
guard_end:  .space 64
digest:     .long 0x811c9dc5
out_line:   .ascii "CS=00000000\n"
hex_digits: .asciz "0123456789abcdef"
stack_top:  .quad 0
