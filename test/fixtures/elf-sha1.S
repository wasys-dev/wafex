# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  # SHA1NEXTE updates the high dword with Src + ROL30(Dest[3]).
  movdqu nexte_state(%rip), %xmm0
  movdqu nexte_src(%rip), %xmm1
  sha1nexte %xmm1, %xmm0
  movdqu nexte_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  # Exercise SHA1MSG1's cross-register schedule words.
  movdqu msg1_dest(%rip), %xmm0
  movdqu msg1_src(%rip), %xmm1
  sha1msg1 %xmm1, %xmm0
  movdqu msg1_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  # Exercise the SHA1MSG2 schedule update (IR VSha1SU1).
  movdqu msg2_dest(%rip), %xmm0
  movdqu msg2_src(%rip), %xmm1
  sha1msg2 %xmm1, %xmm0
  movdqu msg2_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  # SHA1RNDS4 selects choose, parity, majority, and parity round groups.
  movdqu rounds_state(%rip), %xmm1
  movdqu rounds_message(%rip), %xmm2
  sha1rnds4 $0, %xmm2, %xmm1
  movdqu rounds_ch_expected(%rip), %xmm3
  pcmpeqd %xmm3, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne fail

  movdqu rounds_state(%rip), %xmm1
  movdqu rounds_message(%rip), %xmm2
  sha1rnds4 $1, %xmm2, %xmm1
  movdqu rounds_parity_expected(%rip), %xmm3
  pcmpeqd %xmm3, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne fail

  movdqu rounds_state(%rip), %xmm1
  movdqu rounds_message(%rip), %xmm2
  sha1rnds4 $2, %xmm2, %xmm1
  movdqu rounds_majority_expected(%rip), %xmm3
  pcmpeqd %xmm3, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne fail

  movdqu rounds_state(%rip), %xmm1
  movdqu rounds_message(%rip), %xmm2
  sha1rnds4 $3, %xmm2, %xmm1
  movdqu rounds_parity3_expected(%rip), %xmm3
  pcmpeqd %xmm3, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne fail

  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall

.section .rodata
.balign 16
nexte_state:
  .long 0x11111111, 0x22222222, 0x33333333, 0x44444444
nexte_src:
  .long 0x01020304, 0x11121314, 0x21222324, 0x31323334
nexte_expected:
  .long 0x01020304, 0x11121314, 0x21222324, 0x42434445

msg1_dest:
  .long 0x11111111, 0x22222222, 0x33333333, 0x44444444
msg1_src:
  .long 0xaaaa0000, 0xbbbb1111, 0xcccc2222, 0xdddd3333
msg1_expected:
  .long 0xdddd3333, 0xffff1111, 0x22222222, 0x66666666

msg2_dest:
  .long 0x11111111, 0x22222222, 0x33333333, 0x44444444
msg2_src:
  .long 0xaaaa0000, 0xbbbb1111, 0xcccc2222, 0xdddd3333
msg2_expected:
  .long 0x0003bbb8, 0x11104445, 0x11104445, 0x1110cccd

rounds_state:
  .long 0x44444444, 0x33333333, 0x22222222, 0x11111111
rounds_message:
  .long 0xdddd0003, 0xcccc0002, 0xbbbb0001, 0xaaaa0000
rounds_ch_expected:
  .long 0x636d4088, 0x4cd1090c, 0xc712bb7c, 0x0a83b200
rounds_parity_expected:
  .long 0x243ed8c6, 0x8e3c0f68, 0xe91882f1, 0x50da7389
rounds_majority_expected:
  .long 0x1f828048, 0x585b0d90, 0x08a9b83d, 0x4ffc5148
rounds_parity3_expected:
  .long 0x7b210e53, 0x8164f6a0, 0x9d263acc, 0x10863489
.section .note.GNU-stack,"",@progbits
