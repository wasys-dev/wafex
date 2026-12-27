# SPDX-License-Identifier: MIT
# Real x86-64 SSE2 ELF trigger for signed negative & positive DstBaseOffset
# vector-fill burst loops (baseline x86-64 + SSE2 only). Emits deterministic
# sentinel-bracketed slices, relative final RDI, final RCX, and trailer.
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
  mov $16, %edx
  jmp emit_slice

_start:
  movdqu fill_pat0(%rip), %xmm0
  movdqu fill_pat1(%rip), %xmm1

  # 1. Negative DstBaseOffset = -16, stride 64 (4x movdqu), RCX=12 (768B)
  lea buf_neg16(%rip), %r8
  lea 48(%r8), %rdi
  mov $12, %ecx
.balign 16
loop_neg16:
  movdqu %xmm0, -16(%rdi)
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm0, 16(%rdi)
  movdqu %xmm0, 32(%rdi)
  add $64, %rdi
  dec %rcx
  jne loop_neg16
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_neg16(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_neg16+768(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 2. Negative DstBaseOffset = -16, stride 64 (4x aligned movdqa), RCX=10
  lea buf_dqa_neg16(%rip), %r8
  lea 48(%r8), %rdi
  mov $10, %ecx
.balign 16
loop_dqa_neg16:
  movdqa %xmm0, -16(%rdi)
  movdqa %xmm0, 0(%rdi)
  movdqa %xmm0, 16(%rdi)
  movdqa %xmm0, 32(%rdi)
  add $64, %rdi
  dec %rcx
  jne loop_dqa_neg16
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_dqa_neg16(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_dqa_neg16+640(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 3. Positive DstBaseOffset = +16, stride 64 (4x movdqu), RCX=12 (768B)
  lea buf_pos16(%rip), %r8
  lea 16(%r8), %rdi
  mov $12, %ecx
.balign 16
loop_pos16:
  movdqu %xmm0, 16(%rdi)
  movdqu %xmm0, 32(%rdi)
  movdqu %xmm0, 48(%rdi)
  movdqu %xmm0, 64(%rdi)
  add $64, %rdi
  dec %rcx
  jne loop_pos16
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_pos16(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_pos16+768(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 4. Unaligned positive DstBaseOffset = +8, stride 48 (3x movdqu), RCX=10
  lea buf_pos8_s48(%rip), %r8
  lea 24(%r8), %rdi
  mov $10, %ecx
.balign 16
loop_pos8_s48:
  movdqu %xmm1, 8(%rdi)
  movdqu %xmm1, 24(%rdi)
  movdqu %xmm1, 40(%rdi)
  add $48, %rdi
  dec %rcx
  jne loop_pos8_s48
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_pos8_s48(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_pos8_s48+480(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 5. Cross-4KiB-page fill: DstBaseOffset = -16, stride 64 (4x movdqu), RCX=8
  lea page_dst(%rip), %r8
  lea 3984(%r8), %rdi
  mov $8, %ecx
.balign 16
loop_cross_page:
  movdqu %xmm0, -16(%rdi)
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm0, 16(%rdi)
  movdqu %xmm0, 32(%rdi)
  add $64, %rdi
  dec %rcx
  jne loop_cross_page
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea page_dst+3952(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea page_dst+4064(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea page_dst+4448(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 6. Extreme negative DstBaseOffset = -128, stride 32 (2x movdqu), RCX=8
  lea buf_neg128(%rip), %r8
  lea 160(%r8), %rdi
  mov $8, %ecx
.balign 16
loop_neg128:
  movdqu %xmm1, -128(%rdi)
  movdqu %xmm1, -112(%rdi)
  add $32, %rdi
  dec %rcx
  jne loop_neg128
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_neg128(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_neg128+256(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 7. Extreme positive DstBaseOffset = +112, stride 32 (2x movdqu), RCX=8
  lea buf_pos112(%rip), %r8
  lea 16(%r8), %rdi
  mov $8, %ecx
.balign 16
loop_pos112:
  movdqu %xmm1, 112(%rdi)
  movdqu %xmm1, 128(%rdi)
  add $32, %rdi
  dec %rcx
  jne loop_pos112
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_pos112+96(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_pos112+352(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 8. Dual-register alternating zero-offset control, stride 64, RCX=6
  lea buf_dual(%rip), %r8
  lea 32(%r8), %rdi
  mov $6, %ecx
.balign 16
loop_dual:
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm0, 32(%rdi)
  movdqu %xmm1, 48(%rdi)
  add $64, %rdi
  dec %rcx
  jne loop_dual
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_dual(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_dual+384(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 9. Single-iteration edge (RCX=1), DstBaseOffset = -16, stride 64
  lea buf_one(%rip), %r8
  lea 48(%r8), %rdi
  mov $1, %ecx
.balign 16
loop_one:
  movdqu %xmm0, -16(%rdi)
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm0, 16(%rdi)
  movdqu %xmm0, 32(%rdi)
  add $64, %rdi
  dec %rcx
  jne loop_one
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_one(%rip), %rsi
  mov $128, %edx
  call emit_slice

  # 10. Misaligned (+1 byte) DstBaseOffset = +16, stride 64, RCX=4
  lea buf_misalign(%rip), %r8
  lea 17(%r8), %rdi
  mov $4, %ecx
.balign 16
loop_misalign:
  movdqu %xmm0, 16(%rdi)
  movdqu %xmm1, 32(%rdi)
  movdqu %xmm0, 48(%rdi)
  movdqu %xmm1, 64(%rdi)
  add $64, %rdi
  dec %rcx
  jne loop_misalign
  mov %rdi, %r12
  sub %r8, %r12
  mov %rcx, %r13
  call emit_state
  lea buf_misalign(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea buf_misalign+256(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # Deterministic trailer
  movabs $0xc0dec0de5a5aa5a5, %r12
  xor %r13, %r13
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
  .zero 16

.balign 16
fill_pat0:
  .quad 0x1122334455667788, 0x99aabbccddeeff00

.balign 16
fill_pat1:
  .quad 0x0f1e2d3c4b5a6978, 0x8796a5b4c3d2e1f0

.balign 16
buf_neg16:     .fill 832, 1, 0xa5
.balign 16
buf_dqa_neg16: .fill 704, 1, 0xa5
.balign 16
buf_pos16:     .fill 832, 1, 0xa5
.balign 16
buf_pos8_s48:  .fill 544, 1, 0xa5
.balign 16
buf_neg128:    .fill 320, 1, 0xa5
.balign 16
buf_pos112:    .fill 416, 1, 0xa5
.balign 16
buf_dual:      .fill 448, 1, 0xa5
.balign 16
buf_one:       .fill 128, 1, 0xa5
.balign 16
buf_misalign:  .fill 320, 1, 0xa5

.balign 4096
page_dst:      .fill 8192, 1, 0xa5

.section .note.GNU-stack,"",@progbits
