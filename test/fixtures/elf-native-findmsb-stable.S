# SPDX-License-Identifier: MIT
# Native x86-64 BSR oracle for the FindMSB lowering.
# Build/run: cc -nostdlib -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-native-findmsb-stable.S -o /tmp/elf-findmsb-stable && /tmp/elf-findmsb-stable
.global _start
.text
_start:
  # BSR sets ZF on zero, but its destination is architecturally undefined.
  # Only check ZF here; never use the destination as a zero-input oracle.
  movabs $0xdeadbeef12340000, %rdx
  mov $0x5aa5, %eax
  bsrw %dx, %ax
  jz .Lzero16
  jmp fail
.Lzero16:
  movabs $0xdeadbeef00000000, %rdx
  mov $0x5aa5, %eax
  bsrl %edx, %eax
  jz .Lzero32
  jmp fail
.Lzero32:
  xorq %rdx, %rdx
  movabs $0x5aa55aa55aa55aa5, %rax
  bsrq %rdx, %rax
  jz .Lzero64
  jmp fail
.Lzero64:

  # Narrow BSR operands ignore nonzero bits above their operand width.
  movabs $0xdeadbeef12348001, %rdx
  bsrw %dx, %ax
  cmpw $15, %ax
  jne fail

  movabs $0xdeadbeef80000001, %rdx
  bsrl %edx, %eax
  cmpl $31, %eax
  jne fail

  movabs $0x8000000000000001, %rdx
  bsrq %rdx, %rax
  cmpq $63, %rax
  jne fail

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
