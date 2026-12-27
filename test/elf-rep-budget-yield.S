# SPDX-License-Identifier: MIT
# A single repne scasb over a large mapped span must hand the cooperative
# dispatch budget back to the dispatcher repeatedly instead of running the
# whole RCX inside one block. Run with run-elf.mjs --expect-cooperative-yield.
.global _start
.text
.equ EXIT, 60
_start:
  lea scan_span+4096(%rip), %rdi
  movl $0xFF, %eax                # never present in the zeroed span
  movq $0x80000, %rcx             # 512 KiB of iterations
  repne scasb                     # runs to rcx==0 without a match
  je .Lbad
  movq $EXIT, %rax
  xorl %edi, %edi
  syscall
.Lbad:
  movq $EXIT, %rax
  movq $7, %rdi
  syscall
.bss
.align 4096
scan_span: .space 0x90000
