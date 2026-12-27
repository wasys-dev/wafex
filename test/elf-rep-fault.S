# SPDX-License-Identifier: MIT
# REP STOSB whose first store lands beyond the probe memory window: the
# harness must observe a precise #PF with RIP retained at the REP instruction
# and the pending element state committed (RCX/RSI/RDI untouched by any
# partial store). Run with run-elf.mjs --expect-fault=11,14,1,<rep rip>.
.global _start
.text
.equ EXIT, 60
_start:
  movabsq $0x10000000, %rdi       # far beyond the small probe window
  movq $64, %rcx
  movl $0x55, %eax
  rep stosb                       # faults on the pending first element
  movq $EXIT, %rax                # unreached: the fault must surface first
  xorl %edi, %edi
  syscall
