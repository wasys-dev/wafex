# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -nostdlib -no-pie -Wl,--build-id=none test/fixtures/elf-vector-gather.S -o /tmp/elf-vector-gather && /tmp/elf-vector-gather
.global _start
.type _start,@function

.macro CHECK32 address, value
  cmpl $\value, \address(%rip)
  jne fail
.endm

.macro CHECK64 address, value
  mov \address(%rip), %rax
  movabs $\value, %rdx
  cmp %rdx, %rax
  jne fail
.endm

.section .text
_start:
  # Signed dword VSIB indices, two active lanes and two masked-off invalid
  # addresses. The inactive destination lanes must retain their old values.
  vmovdqu indices32(%rip), %xmm0
  vmovdqu mask32(%rip), %xmm1
  vmovdqu initial32(%rip), %xmm2
  lea data32+4(%rip), %rax
  vpgatherdd %xmm1, (%rax,%xmm0,4), %xmm2
  vmovdqu %xmm2, result32(%rip)
  vmovdqu %xmm1, result_mask32(%rip)
  CHECK32 result32 + 0, 0x11223344
  CHECK32 result32 + 4, 0xaaaa0001
  CHECK32 result32 + 8, 0xbbbb0002
  CHECK32 result32 + 12, 0xddeeff00
  CHECK32 result_mask32 + 0, 0
  CHECK32 result_mask32 + 4, 0
  CHECK32 result_mask32 + 8, 0
  CHECK32 result_mask32 + 12, 0

  # Dword indices gather qword elements; the negative active index checks
  # sign extension before the scaled address calculation.
  vmovdqu indices_dq(%rip), %xmm0
  vmovdqu mask64(%rip), %xmm1
  vmovdqu initial64(%rip), %xmm2
  lea data64+8(%rip), %rax
  vpgatherdq %xmm1, (%rax,%xmm0,8), %xmm2
  vmovdqu %xmm2, result64_dq(%rip)
  CHECK64 result64_dq + 0, 0x0123456789abcdef
  CHECK64 result64_dq + 8, 0xaaaaaaaa55555555

  # Qword indices with dword data exercise the distinct QPS IR operation.
  # The second index is intentionally offscreen and masked out.
  vmovdqu indices_qps(%rip), %xmm0
  vmovdqu mask_qps(%rip), %xmm1
  vmovdqu initial_qps(%rip), %xmm2
  lea data32+4(%rip), %rax
  vgatherqps %xmm1, (%rax,%xmm0,4), %xmm2
  vmovdqu %xmm2, result_qps(%rip)
  CHECK32 result_qps + 0, 0x11223344
  CHECK32 result_qps + 4, 0xcccc0001
  CHECK32 result_qps + 8, 0
  CHECK32 result_qps + 12, 0

  # Qword VSIB indices and qword data exercise the ordinary 64/64 case.
  vmovdqu indices_qq(%rip), %xmm0
  vmovdqu mask64(%rip), %xmm1
  vmovdqu initial64(%rip), %xmm2
  lea data64+8(%rip), %rax
  vpgatherqq %xmm1, (%rax,%xmm0,8), %xmm2
  vmovdqu %xmm2, result64_qq(%rip)
  CHECK64 result64_qq + 0, 0x0123456789abcdef
  CHECK64 result64_qq + 8, 0xaaaaaaaa55555555

  # Address-size 32 wraps the effective address before the memory64 load.
  vmovdqu indices32(%rip), %xmm0
  vmovdqu mask32(%rip), %xmm1
  vmovdqu initial32(%rip), %xmm2
  lea data32+4(%rip), %rax
  addr32 vpgatherdd %xmm1, (%eax,%xmm0,4), %xmm2
  vmovdqu %xmm2, result32_addr32(%rip)
  CHECK32 result32_addr32 + 0, 0x11223344
  CHECK32 result32_addr32 + 4, 0xaaaa0001
  CHECK32 result32_addr32 + 8, 0xbbbb0002
  CHECK32 result32_addr32 + 12, 0xddeeff00

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .data
.balign 16
data32:
  .long 0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00
data64:
  .quad 0x0123456789abcdef, 0xfedcba9876543210, 0x1111222233334444
indices32:
  .long -1, 0x7fffffff, 0x7fffffff, 2
mask32:
  .long 0xffffffff, 0, 0, 0xffffffff
initial32:
  .long 0xdead0000, 0xaaaa0001, 0xbbbb0002, 0xdead0003
indices_dq:
  .long -1, 0x7fffffff, 1, 2
mask64:
  .quad 0xffffffffffffffff, 0
initial64:
  .quad 0xdeadbeefdeadbeef, 0xaaaaaaaa55555555
indices_qps:
  .quad -1, 0x7fffffffffffffff
mask_qps:
  .long 0xffffffff, 0, 0, 0
initial_qps:
  .long 0xdead0000, 0xcccc0001, 0xdead0002, 0xdead0003
indices_qq:
  .quad -1, 0x7fffffffffffffff
result32: .zero 16
result_mask32: .zero 16
result64_dq: .zero 16
result_qps: .zero 16
result64_qq: .zero 16
result32_addr32: .zero 16

.section .note.GNU-stack,"",@progbits
