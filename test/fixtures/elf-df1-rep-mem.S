# SPDX-License-Identifier: MIT
# Real x86-64 ELF trigger for DF=1 backward REP STOS*/REP MOVS* semantics
# (baseline x86-64 only). Emits deterministic relative offsets, RCX, DF
# before/after CLD, and sentinel-bracketed memory bytes to stdout.
.global _start
.text

emit_slice:
  mov $1, %edi
  mov $1, %eax
  syscall
  cmp %rdx, %rax
  jne fail
  ret

emit_state:
  lea state_rec(%rip), %rsi
  mov %r12, 0(%rsi)
  mov %r13, 8(%rsi)
  mov %r14, 16(%rsi)
  mov %r15, 24(%rsi)
  mov $32, %edx
  jmp emit_slice

_start:
  cld

  # 1. DF=1 REP STOSB with RCX=0 (must write nothing, preserve RDI/DF)
  lea buf_stos0(%rip), %r8
  lea 32(%r8), %rdi
  mov $0x55, %eax
  xor %ecx, %ecx
  std
  rep stosb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  pushfq
  pop %r11
  shr $9, %r11
  and $2, %r11
  or %r11, %r15
  mov %rdi, %r12
  sub %r8, %r12
  xor %r13, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_stos0(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 2. DF=1 REP STOSB with RCX=1 (writes single byte at [buf+32])
  lea buf_stos1(%rip), %r8
  lea 32(%r8), %rdi
  mov $0x42, %eax
  mov $1, %ecx
  std
  rep stosb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  xor %r13, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_stos1(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 3. DF=1 REP STOSB odd size RCX=19 -> fills [16..34]
  lea buf_stosb(%rip), %r8
  lea 34(%r8), %rdi
  mov $0x5a, %eax
  mov $19, %ecx
  std
  rep stosb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  xor %r13, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_stosb(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 4. DF=1 REP STOSW RCX=11 -> fills [16..37]
  lea buf_stosw(%rip), %r8
  lea 36(%r8), %rdi
  mov $0x1234, %eax
  mov $11, %ecx
  std
  rep stosw
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  xor %r13, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_stosw(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 5. DF=1 REP STOSD RCX=7 -> fills [16..43]
  lea buf_stosd(%rip), %r8
  lea 40(%r8), %rdi
  mov $0x12345678, %eax
  mov $7, %ecx
  std
  rep stosl
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  xor %r13, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_stosd(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 6. DF=1 REP STOSQ RCX=5 -> fills [16..55]
  lea buf_stosq(%rip), %r8
  lea 48(%r8), %rdi
  movabs $0x0123456789abcdef, %rax
  mov $5, %ecx
  std
  rep stosq
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  xor %r13, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_stosq(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 7. DF=1 large REP STOSQ RCX=64 (512 bytes) -> hits bulk lowering
  lea buf_stosq_big(%rip), %r8
  lea 520(%r8), %rdi
  movabs $0xfedcba9876543210, %rax
  mov $64, %ecx
  std
  rep stosq
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  xor %r13, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_stosq_big(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_stosq_big+480(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 8. DF=1 cross-4KiB-page REP STOSB RCX=33 -> fills [4080..4112]
  lea page_stos(%rip), %r8
  lea 4112(%r8), %rdi
  mov $0x3c, %eax
  mov $33, %ecx
  std
  rep stosb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  xor %r13, %r13
  mov %rcx, %r14
  call emit_state
  lea page_stos+4064(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 9. DF=1 REP MOVSB RCX=0 (no write, preserves RDI/RSI/DF)
  lea src_bytes(%rip), %r9
  lea buf_movs0(%rip), %r8
  lea 32(%r9), %rsi
  lea 32(%r8), %rdi
  xor %ecx, %ecx
  std
  rep movsb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r9, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_movs0(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 10. DF=1 REP MOVSB RCX=1 -> copies [src+16] to [dst+32]
  lea src_bytes(%rip), %r9
  lea buf_movs1(%rip), %r8
  lea 16(%r9), %rsi
  lea 32(%r8), %rdi
  mov $1, %ecx
  std
  rep movsb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r9, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_movs1(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 11. DF=1 REP MOVSB RCX=17 -> copies src[0..16] to dst[16..32]
  lea src_bytes(%rip), %r9
  lea buf_movsb(%rip), %r8
  lea 16(%r9), %rsi
  lea 32(%r8), %rdi
  mov $17, %ecx
  std
  rep movsb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r9, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_movsb(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 12. DF=1 REP MOVSW RCX=9 -> copies 18B src[0..17] to dst[16..33]
  lea src_bytes(%rip), %r9
  lea buf_movsw(%rip), %r8
  lea 16(%r9), %rsi
  lea 32(%r8), %rdi
  mov $9, %ecx
  std
  rep movsw
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r9, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_movsw(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 13. DF=1 REP MOVSD RCX=6 -> copies 24B src[0..23] to dst[16..39]
  lea src_bytes(%rip), %r9
  lea buf_movsd(%rip), %r8
  lea 20(%r9), %rsi
  lea 36(%r8), %rdi
  mov $6, %ecx
  std
  rep movsl
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r9, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_movsd(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 14. DF=1 REP MOVSQ RCX=4 -> copies 32B src[0..31] to dst[16..47]
  lea src_bytes(%rip), %r9
  lea buf_movsq(%rip), %r8
  lea 24(%r9), %rsi
  lea 40(%r8), %rdi
  mov $4, %ecx
  std
  rep movsq
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r9, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_movsq(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 15. DF=1 large REP MOVSQ RCX=64 (512B) -> hits bulk lowering
  lea src_big(%rip), %r9
  lea buf_movsq_big(%rip), %r8
  lea 504(%r9), %rsi
  lea 520(%r8), %rdi
  mov $64, %ecx
  std
  rep movsq
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r9, %r13
  mov %rcx, %r14
  call emit_state
  lea buf_movsq_big(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_movsq_big+480(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 16. DF=1 backward overlapping REP MOVSB (memmove dst > src)
  lea ovl_b(%rip), %r8
  lea 34(%r8), %rsi
  lea 39(%r8), %rdi
  mov $19, %ecx
  std
  rep movsb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea ovl_b(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 17. DF=1 backward overlapping REP MOVSQ (dst > src)
  lea ovl_q(%rip), %r8
  lea 48(%r8), %rsi
  lea 56(%r8), %rdi
  mov $5, %ecx
  std
  rep movsq
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea ovl_q(%rip), %rsi
  mov $80, %edx
  call emit_slice

  # 18. DF=1 cross-4KiB-page REP MOVSB RCX=35
  lea page_src(%rip), %r9
  lea page_dst(%rip), %r8
  lea 4112(%r9), %rsi
  lea 4113(%r8), %rdi
  mov $35, %ecx
  std
  rep movsb
  pushfq
  pop %r15
  cld
  shr $10, %r15
  and $1, %r15
  mov %rdi, %r12
  sub %r8, %r12
  mov %rsi, %r13
  sub %r9, %r13
  mov %rcx, %r14
  call emit_state
  lea page_dst+4064(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # Deterministic trailer verifying DF=0 and complete run
  pushfq
  pop %r15
  shr $10, %r15
  and $1, %r15
  movabs $0xdeadbeefcafebabe, %r12
  xor %r13, %r13
  xor %r14, %r14
  call emit_state

  xor %edi, %edi
  mov $60, %eax
  syscall

fail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
state_rec:
  .zero 32

src_bytes:
  .byte 0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17
  .byte 0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f
  .byte 0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27
  .byte 0x28,0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f
  .byte 0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37
  .byte 0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f

.balign 16
src_big:
  .fill 128, 1, 0x11
  .fill 128, 1, 0x22
  .fill 128, 1, 0x33
  .fill 128, 1, 0x44

.balign 16
buf_stos0: .fill 64, 1, 0xa5
buf_stos1: .fill 64, 1, 0xa5
buf_stosb: .fill 64, 1, 0xa5
buf_stosw: .fill 64, 1, 0xa5
buf_stosd: .fill 64, 1, 0xa5
buf_stosq: .fill 64, 1, 0xa5
buf_stosq_big: .fill 544, 1, 0xa5
buf_movs0: .fill 64, 1, 0xa5
buf_movs1: .fill 64, 1, 0xa5
buf_movsb: .fill 64, 1, 0xa5
buf_movsw: .fill 64, 1, 0xa5
buf_movsd: .fill 64, 1, 0xa5
buf_movsq: .fill 64, 1, 0xa5
buf_movsq_big: .fill 544, 1, 0xa5

.balign 16
ovl_b:
  .fill 16, 1, 0xa5
  .byte 0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08
  .byte 0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10
  .byte 0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18
  .fill 24, 1, 0xa5

.balign 16
ovl_q:
  .fill 16, 1, 0xa5
  .quad 0x1111111111111111, 0x2222222222222222
  .quad 0x3333333333333333, 0x4444444444444444
  .quad 0x5555555555555555, 0x6666666666666666
  .fill 16, 1, 0xa5

.balign 4096
page_stos:
  .fill 8192, 1, 0xa5

.balign 4096
page_src:
  .fill 4096, 1, 0x6b
  .fill 4096, 1, 0x94

.balign 4096
page_dst:
  .fill 8192, 1, 0xa5

.section .note.GNU-stack,"",@progbits
