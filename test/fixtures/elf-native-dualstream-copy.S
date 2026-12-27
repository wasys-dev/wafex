# SPDX-License-Identifier: MIT
# Real x86-64 SSE2 ELF trigger for dual-stream vector copy loops
# (baseline x86-64 + SSE2 only). Covers forward/backward strides (+48/+64,
# -48/-64), aligned movdqa, overlapping forward/backward copies, signed +16/-16
# base offsets, cross-4KiB-page src/dst, +1B/+8B unaligned offsets, and RCX=0/1.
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
  mov $24, %edx
  jmp emit_slice

_start:
  # 1. Forward 4x16B movdqu, stride +64, RCX=12 (768B)
  lea src_fwd(%rip), %r9
  lea dst_fwd64(%rip), %r8
  mov %r9, %rsi
  lea 32(%r8), %rdi
  mov $12, %ecx
.balign 16
loop_fwd64:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_fwd64
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_fwd64(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea dst_fwd64+768(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 2. Forward 4x16B aligned movdqa, stride +64, RCX=10 (640B)
  lea src_fwd(%rip), %r9
  lea dst_dqa64(%rip), %r8
  mov %r9, %rsi
  lea 32(%r8), %rdi
  mov $10, %ecx
.balign 16
loop_dqa64:
  movdqa 0(%rsi), %xmm0
  movdqa 16(%rsi), %xmm1
  movdqa 32(%rsi), %xmm2
  movdqa 48(%rsi), %xmm3
  movdqa %xmm0, 0(%rdi)
  movdqa %xmm1, 16(%rdi)
  movdqa %xmm2, 32(%rdi)
  movdqa %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_dqa64
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_dqa64(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea dst_dqa64+640(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 3. Forward 3x16B movdqu, stride +48, RCX=10 (480B)
  lea src_fwd(%rip), %r9
  lea dst_fwd48(%rip), %r8
  mov %r9, %rsi
  lea 32(%r8), %rdi
  mov $10, %ecx
.balign 16
loop_fwd48:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  add $48, %rsi
  add $48, %rdi
  dec %rcx
  jne loop_fwd48
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_fwd48(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea dst_fwd48+480(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 4. Backward 4x16B movdqu, stride -64, RCX=8 (512B)
  #    Start at +512-64 = +448 (src) and +32+448 = +480 (dst)
  lea src_fwd(%rip), %r9
  lea dst_bwd64(%rip), %r8
  lea 448(%r9), %rsi
  lea 480(%r8), %rdi
  mov $8, %ecx
.balign 16
loop_bwd64:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  sub $64, %rsi
  sub $64, %rdi
  dec %rcx
  jne loop_bwd64
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_bwd64(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea dst_bwd64+512(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 5. Backward 3x16B movdqu, stride -48, RCX=8 (384B)
  #    Start at +384-48 = +336 (src) and +32+336 = +368 (dst)
  lea src_fwd(%rip), %r9
  lea dst_bwd48(%rip), %r8
  lea 336(%r9), %rsi
  lea 368(%r8), %rdi
  mov $8, %ecx
.balign 16
loop_bwd48:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  sub $48, %rsi
  sub $48, %rdi
  dec %rcx
  jne loop_bwd48
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_bwd48(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea dst_bwd48+384(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 6. Forward overlapping copy (dst < src): src=ovl_fwd+64, dst=ovl_fwd+32, RCX=4 (256B)
  lea ovl_fwd(%rip), %r8
  lea 64(%r8), %rsi
  lea 32(%r8), %rdi
  mov $4, %ecx
.balign 16
loop_ovl_fwd:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_ovl_fwd
  mov %rsi, %r12
  sub %r8, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea ovl_fwd(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea ovl_fwd+256(%rip), %rsi
  mov $96, %edx
  call emit_slice

  # 7. Backward overlapping copy (dst > src): src=ovl_bwd+32..288, dst=ovl_bwd+64..320, RCX=4
  lea ovl_bwd(%rip), %r8
  lea 224(%r8), %rsi
  lea 256(%r8), %rdi
  mov $4, %ecx
.balign 16
loop_ovl_bwd:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  sub $64, %rsi
  sub $64, %rdi
  dec %rcx
  jne loop_ovl_bwd
  mov %rsi, %r12
  sub %r8, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea ovl_bwd(%rip), %rsi
  mov $96, %edx
  call emit_slice
  lea ovl_bwd+288(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 8. Signed +16 src / -16 dst base offsets, stride +64, RCX=6 (384B)
  #    src=src_fwd+16, +16 => starts at +32; dst=dst_off+48, -16 => starts at +32
  lea src_fwd(%rip), %r9
  lea dst_off(%rip), %r8
  lea 16(%r9), %rsi
  lea 48(%r8), %rdi
  mov $6, %ecx
.balign 16
loop_signed_off:
  movdqu 16(%rsi), %xmm0
  movdqu 32(%rsi), %xmm1
  movdqu 48(%rsi), %xmm2
  movdqu 64(%rsi), %xmm3
  movdqu %xmm0, -16(%rdi)
  movdqu %xmm1, 0(%rdi)
  movdqu %xmm2, 16(%rdi)
  movdqu %xmm3, 32(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_signed_off
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_off(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea dst_off+384(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 9. Cross-4KiB-page src AND dst, 4x16B movdqu, stride +64, RCX=8 (512B)
  #    Both start at +3968, crossing byte 4096 cleanly into [4096..4480)
  lea page_src(%rip), %r9
  lea page_dst(%rip), %r8
  lea 3968(%r9), %rsi
  lea 3968(%r8), %rdi
  mov $8, %ecx
.balign 16
loop_cross_page:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_cross_page
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea page_dst+3936(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea page_dst+4064(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea page_dst+4448(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 10. Unaligned +1B offset (src+1 -> dst+33), stride +64, RCX=4 (256B)
  lea src_fwd(%rip), %r9
  lea dst_unalign1(%rip), %r8
  lea 1(%r9), %rsi
  lea 33(%r8), %rdi
  mov $4, %ecx
.balign 16
loop_unalign1:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_unalign1
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_unalign1(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea dst_unalign1+256(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 11. Unaligned +8B offset (src+8 -> dst+40), stride +64, RCX=4 (256B)
  lea src_fwd(%rip), %r9
  lea dst_unalign8(%rip), %r8
  lea 8(%r9), %rsi
  lea 40(%r8), %rdi
  mov $4, %ecx
.balign 16
loop_unalign8:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_unalign8
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_unalign8(%rip), %rsi
  mov $64, %edx
  call emit_slice
  lea dst_unalign8+256(%rip), %rsi
  mov $64, %edx
  call emit_slice

  # 12. RCX=0 edge (must skip loop, leave sentinels intact)
  lea src_fwd(%rip), %r9
  lea dst_zero(%rip), %r8
  mov %r9, %rsi
  lea 32(%r8), %rdi
  xor %ecx, %ecx
  test %rcx, %rcx
  jz skip_zero
loop_zero:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_zero
skip_zero:
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_zero(%rip), %rsi
  mov $128, %edx
  call emit_slice

  # 13. RCX=1 edge (copies exactly 64B)
  lea src_fwd(%rip), %r9
  lea dst_one(%rip), %r8
  mov %r9, %rsi
  lea 32(%r8), %rdi
  mov $1, %ecx
.balign 16
loop_one:
  movdqu 0(%rsi), %xmm0
  movdqu 16(%rsi), %xmm1
  movdqu 32(%rsi), %xmm2
  movdqu 48(%rsi), %xmm3
  movdqu %xmm0, 0(%rdi)
  movdqu %xmm1, 16(%rdi)
  movdqu %xmm2, 32(%rdi)
  movdqu %xmm3, 48(%rdi)
  add $64, %rsi
  add $64, %rdi
  dec %rcx
  jne loop_one
  mov %rsi, %r12
  sub %r9, %r12
  mov %rdi, %r13
  sub %r8, %r13
  mov %rcx, %r14
  call emit_state
  lea dst_one(%rip), %rsi
  mov $128, %edx
  call emit_slice

  # Deterministic trailer
  movabs $0xa11c0d35e2c0ffee, %r12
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
state_rec: .zero 24

.balign 16
src_fwd:
  .fill 128, 1, 0x11
  .fill 128, 1, 0x22
  .fill 128, 1, 0x33
  .fill 128, 1, 0x44
  .fill 128, 1, 0x55
  .fill 128, 1, 0x66

.balign 16
dst_fwd64:    .fill 832, 1, 0xa5
.balign 16
dst_dqa64:    .fill 704, 1, 0xa5
.balign 16
dst_fwd48:    .fill 544, 1, 0xa5
.balign 16
dst_bwd64:    .fill 576, 1, 0xa5
.balign 16
dst_bwd48:    .fill 448, 1, 0xa5

.balign 16
ovl_fwd:
  .fill 64, 1, 0xa5
  .fill 64, 1, 0x71
  .fill 64, 1, 0x72
  .fill 64, 1, 0x73
  .fill 64, 1, 0x74
  .fill 32, 1, 0xa5

.balign 16
ovl_bwd:
  .fill 32, 1, 0xa5
  .fill 64, 1, 0x81
  .fill 64, 1, 0x82
  .fill 64, 1, 0x83
  .fill 64, 1, 0x84
  .fill 64, 1, 0xa5

.balign 16
dst_off:      .fill 448, 1, 0xa5
.balign 16
dst_unalign1: .fill 320, 1, 0xa5
.balign 16
dst_unalign8: .fill 320, 1, 0xa5
.balign 16
dst_zero:     .fill 128, 1, 0xa5
.balign 16
dst_one:      .fill 128, 1, 0xa5

.balign 4096
page_src:
  .fill 4096, 1, 0x3a
  .fill 4096, 1, 0xc5

.balign 4096
page_dst:
  .fill 8192, 1, 0xa5

.section .note.GNU-stack,"",@progbits
