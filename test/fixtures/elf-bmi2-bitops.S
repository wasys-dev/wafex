# SPDX-License-Identifier: MIT
# Standalone x86-64 BMI2 PEXT/PDEP guest fixture. The binary checks CPUID.7.0:EBX[8]
# before executing BMI2 instructions and exits 77 when the host/guest lacks BMI2.
# Build with: cc -mbmi2 -nostdlib -static -no-pie -Wl,--build-id=none \
#   test/fixtures/elf-bmi2-bitops.S -o /tmp/elf-bmi2-bitops
# Run: /tmp/elf-bmi2-bitops (exit 0 with BMI2, exit 77 without it)

.global _start
.text
_start:
  # BMI2 is CPUID.(EAX=7,ECX=0):EBX[8]. Never execute PEXT/PDEP first.
  xorl %eax, %eax
  cpuid
  cmpl $7, %eax
  jb unsupported
  movl $7, %eax
  xorl %ecx, %ecx
  cpuid
  btl $8, %ebx
  jnc unsupported

  # Sparse 64-bit mask spanning bit 63. The selected source bits pack to 1101b.
  movabsq $0x8000000000000202, %rax
  movabsq $0x8000000000000212, %rbx
  pextq %rbx, %rax, %rcx
  cmpq $13, %rcx
  jne fail

  # Deposit 1101b into the same sparse mask: positions 1, 9 and 63 are set.
  movq $13, %rax
  movabsq $0x8000000000000212, %rbx
  pdepq %rbx, %rax, %rcx
  movabsq $0x8000000000000202, %r10
  cmpq %r10, %rcx
  jne fail

  # Empty masks return zero for both operations.
  movabsq $-1, %rax
  xorq %rbx, %rbx
  pextq %rbx, %rax, %rcx
  testq %rcx, %rcx
  jne fail
  pdepq %rbx, %rax, %rcx
  testq %rcx, %rcx
  jne fail

  # Full-width masks preserve every input bit, including bit 63.
  movabsq $0x9123456789abcdef, %rax
  movabsq $-1, %rbx
  pextq %rbx, %rax, %rcx
  cmpq %rax, %rcx
  jne fail
  pdepq %rbx, %rax, %rcx
  cmpq %rax, %rcx
  jne fail

  # A highest-bit-only mask maps bit 63 to/from packed bit zero.
  movabsq $0x8000000000000000, %rax
  movabsq $0x8000000000000000, %rbx
  pextq %rbx, %rax, %rcx
  cmpq $1, %rcx
  jne fail
  movq $1, %rax
  pdepq %rbx, %rax, %rcx
  movabsq $0x8000000000000000, %r10
  cmpq %r10, %rcx
  jne fail

  # Destination aliases input, then aliases mask.
  movabsq $0x8000000000000202, %rax
  movabsq $0x8000000000000212, %rbx
  pextq %rbx, %rax, %rax
  cmpq $13, %rax
  jne fail
  movq $13, %rax
  movabsq $0x8000000000000212, %rcx
  pdepq %rcx, %rax, %rcx
  movabsq $0x8000000000000202, %r10
  cmpq %r10, %rcx
  jne fail

  # Same source and mask (also destination) exercises the identical-input case.
  movabsq $0x8000000000000003, %rax
  pextq %rax, %rax, %rax
  cmpq $7, %rax
  jne fail
  movabsq $0x8000000000000003, %rax
  pdepq %rax, %rax, %rax
  cmpq $3, %rax
  jne fail

  # 32-bit PEXT/PDEP ignore incoming upper halves and zero-extend the result.
  movabsq $0xffffffff80000000, %rax
  movabsq $0xffffffffffffffff, %rbx
  movabsq $0xdeadbeef00000000, %rcx
  pextl %ebx, %eax, %ecx
  movl $0x80000000, %r10d
  cmpq %r10, %rcx
  jne fail
  movabsq $0xffffffffffffffff, %rax
  movl $0x80000000, %ebx
  movabsq $0xdeadbeef00000000, %rcx
  pdepl %ebx, %eax, %ecx
  movl $0x80000000, %r10d
  cmpq %r10, %rcx
  jne fail

  xorl %edi, %edi
  jmp exit

unsupported:
  movl $77, %edi
  jmp exit
fail:
  movl $1, %edi
exit:
  movl $60, %eax
  syscall

.section .note.GNU-stack,"",@progbits
