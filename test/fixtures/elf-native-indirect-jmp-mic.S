# SPDX-License-Identifier: MIT
# Native-verified regression fixture for Z2 W481:
#   1) Single-target indirect jump (`xchg %r9, %r8; jmp *%r8`, always target A)
#   2) Dual-target alternating indirect jump (exercises 2-way LRU private-global MIC)
#   3) 3-target cycling indirect jump (exercises >2-target eviction/miss path)
#   4) Mixed constant branch + dual-target alternating indirect jump
#      (exercises FallbackDynMicBase + FallbackDynMicWay1Base + ConstMicSlots)
#   5) Dual-target indirect jump preserving RFLAGS.CF and GPRs across every hop
#   6) Same-page data-address lea(%rip) alongside real code target jmp *%r8
#      (speculative candidate filter must ignore data bytes safely)
#   7) Runtime jump to unbundled cross-page target (4 KiB-separated code page)
#      verifying fallback through MIC/TailCache

.text
.global _start

.section .rodata
msg_pass:
  .ascii "PASS\n"
.equ msg_pass_len, 5

hex_digits:
  .ascii "0123456789abcdef"

.align 8
c3_table:
  .quad c3_t0
  .quad c3_t1
  .quad c3_t2

.text
.align 16
samepage_data_blob:
  .byte 0xcc, 0xf4, 0x00, 0x00
  .align 8
samepage_data_magic:
  .quad 0xdeadbeefcafebabe

.text
.type write_hex16, @function
write_hex16:
  # %rdi = value, %rsi = 16-byte output buffer
  lea hex_digits(%rip), %r11
  movl $15, %ecx
.Lhex_loop:
  movq %rdi, %rax
  andl $0xf, %eax
  movzbl (%r11,%rax,1), %eax
  movb %al, (%rsi,%rcx,1)
  shrq $4, %rdi
  decl %ecx
  jns .Lhex_loop
  ret

.type fail_case, @function
fail_case:
  # %r12d = case, %r13 = got, %r14 = exp
  # Formats 69-byte message:
  # "FAIL: indirect-jmp case=XX got=XXXXXXXXXXXXXXXX exp=XXXXXXXXXXXXXXXX\n"
  subq $128, %rsp
  movq %rsp, %rbx
  movq %rbx, %rdi
  movb $'F', 0(%rdi)
  movb $'A', 1(%rdi)
  movb $'I', 2(%rdi)
  movb $'L', 3(%rdi)
  movb $':', 4(%rdi)
  movb $' ', 5(%rdi)
  movb $'i', 6(%rdi)
  movb $'n', 7(%rdi)
  movb $'d', 8(%rdi)
  movb $'i', 9(%rdi)
  movb $'r', 10(%rdi)
  movb $'e', 11(%rdi)
  movb $'c', 12(%rdi)
  movb $'t', 13(%rdi)
  movb $'-', 14(%rdi)
  movb $'j', 15(%rdi)
  movb $'m', 16(%rdi)
  movb $'p', 17(%rdi)
  movb $' ', 18(%rdi)
  movb $'c', 19(%rdi)
  movb $'a', 20(%rdi)
  movb $'s', 21(%rdi)
  movb $'e', 22(%rdi)
  movb $'=', 23(%rdi)
  movl %r12d, %eax
  xorl %edx, %edx
  movl $10, %ecx
  divl %ecx
  addb $'0', %al
  addb $'0', %dl
  movb %al, 24(%rdi)
  movb %dl, 25(%rdi)
  movb $' ', 26(%rdi)
  movb $'g', 27(%rdi)
  movb $'o', 28(%rdi)
  movb $'t', 29(%rdi)
  movb $'=', 30(%rdi)
  movq %r13, %rdi
  leaq 31(%rbx), %rsi
  call write_hex16
  movq %rbx, %rdi
  movb $' ', 47(%rdi)
  movb $'e', 48(%rdi)
  movb $'x', 49(%rdi)
  movb $'p', 50(%rdi)
  movb $'=', 51(%rdi)
  movq %r14, %rdi
  leaq 52(%rbx), %rsi
  call write_hex16
  movb $'\n', 68(%rbx)

  movl $1, %eax
  movl $2, %edi
  movq %rbx, %rsi
  movl $69, %edx
  syscall

  movl $60, %eax
  movl $1, %edi
  syscall

check_eq:
  cmpq %r14, %r13
  jne fail_case
  ret

_start:
  # Case 1: single-target indirect jump (1000 iters, exp = 7000)
  movl $1, %r12d
  xorl %eax, %eax
  movl $1000, %edi
  lea .Lc1_a(%rip), %r8
  lea .Lc1_a(%rip), %r9
.Lc1_loop:
  xchgq %r9, %r8
  jmp *%r8
.Lc1_a:
  addl $7, %eax
  decl %edi
  jne .Lc1_loop
  movq %rax, %r13
  movq $7000, %r14
  call check_eq

  # Case 2: dual-target alternating indirect jump (1000 iters, exp = 16000)
  movl $2, %r12d
  xorl %eax, %eax
  movl $1000, %edi
  lea .Lc2_a(%rip), %r8
  lea .Lc2_b(%rip), %r9
.Lc2_loop:
  xchgq %r9, %r8
  jmp *%r8
.Lc2_a:
  addl $7, %eax
  jmp .Lc2_next
.Lc2_b:
  xorl $0x1f, %eax
.Lc2_next:
  decl %edi
  jne .Lc2_loop
  movq %rax, %r13
  movq $16000, %r14
  call check_eq

  # Case 3: 3-target cycling indirect jump (300 iters, exp = 1900)
  movl $3, %r12d
  xorl %eax, %eax
  xorl %esi, %esi
  movl $300, %edi
  lea c3_table(%rip), %rbx
.Lc3_loop:
  movq (%rbx,%rsi,8), %r8
  incl %esi
  cmpl $3, %esi
  jne .Lc3_go
  xorl %esi, %esi
.Lc3_go:
  jmp *%r8
c3_t0:
  addl $3, %eax
  jmp .Lc3_next
c3_t1:
  addl $5, %eax
  jmp .Lc3_next
c3_t2:
  addl $11, %eax
.Lc3_next:
  decl %edi
  jne .Lc3_loop
  movq %rax, %r13
  movq $1900, %r14
  call check_eq

  # Case 4: mixed direct const branch + dual-target indirect jump (200 iters, exp = 3200)
  movl $4, %r12d
  xorl %eax, %eax
  movl $200, %edi
  lea .Lc4_a(%rip), %r8
  lea .Lc4_b(%rip), %r9
.Lc4_loop:
  testl $1, %edi
  jne .Lc4_direct
  xchgq %r9, %r8
  jmp *%r8
.Lc4_direct:
  addl $13, %eax
  jmp .Lc4_next
.Lc4_a:
  addl $7, %eax
  jmp .Lc4_next
.Lc4_b:
  xorl $0x1f, %eax
.Lc4_next:
  decl %edi
  jne .Lc4_loop
  movq %rax, %r13
  movq $3200, %r14
  call check_eq

  # Case 5: dual-target indirect jump preserving CF=1 and GPRs (100 iters, exp = 400)
  movl $5, %r12d
  xorl %eax, %eax
  movl $100, %edi
  movq $0x1122334455667788, %r10
  movq $0x8877665544332211, %r11
  lea .Lc5_a(%rip), %r8
  lea .Lc5_b(%rip), %r9
.Lc5_loop:
  stc
  xchgq %r9, %r8
  jmp *%r8
.Lc5_a:
  adcl $2, %eax
  jmp .Lc5_next
.Lc5_b:
  adcl $4, %eax
.Lc5_next:
  decl %edi
  jne .Lc5_loop
  movq %rax, %r13
  movq $400, %r14
  call check_eq
  movl $6, %r12d
  movq %r10, %r13
  movq $0x1122334455667788, %r14
  call check_eq
  movl $7, %r12d
  movq %r11, %r13
  movq $0x8877665544332211, %r14
  call check_eq

  # Case 8: same-page data-address lea(%rip) mixed with real code target jmp *%r8
  # (500 iters, exp = 5000, data magic intact)
  movl $8, %r12d
  xorl %eax, %eax
  movl $500, %edi
  lea samepage_data_blob(%rip), %r15
  lea .Lc8_a(%rip), %r8
  lea .Lc8_a(%rip), %r9
.Lc8_loop:
  xchgq %r9, %r8
  jmp *%r8
.Lc8_a:
  addl $10, %eax
  decl %edi
  jne .Lc8_loop
  movq %rax, %r13
  movq $5000, %r14
  call check_eq
  movl $9, %r12d
  movq 8(%r15), %r13
  movq $0xdeadbeefcafebabe, %r14
  call check_eq

  # Case 10: runtime jump to unbundled cross-page target (separate 4 KiB page)
  # (300 iters, exp = 900)
  movl $10, %r12d
  xorl %eax, %eax
  movl $300, %edi
  lea .Lc10_same(%rip), %r8
  lea c10_ext_target(%rip), %r9
.Lc10_loop:
  xchgq %r9, %r8
  jmp *%r8
.Lc10_same:
  addl $2, %eax
  jmp .Lc10_next
.Lc10_back:
  addl $0, %eax
.Lc10_next:
  decl %edi
  jne .Lc10_loop
  movq %rax, %r13
  movq $900, %r14
  call check_eq

  # All cases passed.
  movl $1, %eax
  movl $1, %edi
  lea msg_pass(%rip), %rsi
  movl $msg_pass_len, %edx
  syscall

  movl $60, %eax
  xorl %edi, %edi
  syscall

.p2align 12
c10_ext_target:
  addl $4, %eax
  jmp .Lc10_back
