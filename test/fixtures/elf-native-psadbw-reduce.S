# SPDX-License-Identifier: MIT
# Native SSE2 reference for PSADBW's independent 8-byte reductions.
# Build and run:
#   cc -nostdlib -static -Wl,--build-id=none -Wl,-e,_start \
#     test/fixtures/elf-native-psadbw-reduce.S -o /tmp/elf-native-psadbw-reduce && \
#     /tmp/elf-native-psadbw-reduce
.global _start
.text
_start:
  # MMX maximum absolute byte difference: eight times 255 = 2040.
  movq mmx_zero(%rip), %mm0
  movq mmx_ones(%rip), %mm1
  psadbw %mm1, %mm0
  movq %mm0, %rax
  cmp $2040, %rax
  jne .Lfail

  # Aliased MMX operands must reduce to zero.
  psadbw %mm0, %mm0
  movq %mm0, %rax
  test %rax, %rax
  jne .Lfail
  emms

  # XMM lower half is maximum and upper half is eight; verify both qwords.
  movdqa xmm_zero(%rip), %xmm0
  movdqa xmm_low_max(%rip), %xmm1
  psadbw %xmm1, %xmm0
  movq %xmm0, %rax
  cmp $2040, %rax
  jne .Lfail
  psrldq $8, %xmm0
  movq %xmm0, %rax
  cmp $8, %rax
  jne .Lfail

  # Reverse the independent half results: lower eight, upper maximum.
  movdqa xmm_zero(%rip), %xmm0
  movdqa xmm_high_max(%rip), %xmm1
  psadbw %xmm1, %xmm0
  movq %xmm0, %rax
  cmp $8, %rax
  jne .Lfail
  psrldq $8, %xmm0
  movq %xmm0, %rax
  cmp $2040, %rax
  jne .Lfail

  # Aliased XMM operands must clear both output qwords.
  movdqa xmm_low_max(%rip), %xmm0
  psadbw %xmm0, %xmm0
  pxor %xmm1, %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  mov $1, %edi
  lea .Lok(%rip), %rsi
  mov $17, %edx
  mov $1, %eax
  syscall
  cmp $17, %rax
  jne .Lfail
  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 8
mmx_zero:
  .quad 0
mmx_ones:
  .quad 0xffffffffffffffff

.balign 16
xmm_zero:
  .quad 0, 0
xmm_low_max:
  .byte 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 1, 1, 1, 1, 1, 1, 1, 1
xmm_high_max:
  .byte 1, 1, 1, 1, 1, 1, 1, 1, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff

.section .rodata
.Lok:
  .ascii "PSADBW_REDUCE_OK\n"

.section .note.GNU-stack,"",@progbits
