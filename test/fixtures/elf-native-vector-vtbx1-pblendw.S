# SPDX-License-Identifier: MIT
# Native x86 reference for the nontrivial PBLENDW selector that lowers through VTBX1.
# clang --target=x86_64-unknown-linux-gnu -msse4.1 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-native-vector-vtbx1-pblendw.S \
#   -o /tmp/elf-vector-vtbx1-pblendw && /tmp/elf-vector-vtbx1-pblendw
.text
.global _start

_start:
  movdqu lhs(%rip), %xmm0
  movdqu rhs(%rip), %xmm1
  pblendw $0xa5, %xmm1, %xmm0
  movdqu expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
lhs:
  .word 0x0101, 0x0202, 0x0303, 0x0404, 0x0505, 0x0606, 0x0707, 0x0808
rhs:
  .word 0x1111, 0x1212, 0x1313, 0x1414, 0x1515, 0x1616, 0x1717, 0x1818
expected:
  .word 0x1111, 0x0202, 0x1313, 0x0404, 0x0505, 0x1616, 0x0707, 0x1818

.section .note.GNU-stack,"",@progbits
