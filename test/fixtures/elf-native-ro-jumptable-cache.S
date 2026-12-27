# SPDX-License-Identifier: MIT
# WasmIRProbe-compatible x86-64 oracle for RO jump-table dispatch forms
# matching IRCompiler.cpp BlockDirectJumpTables (scale-8 indexed load and
# shift-left-3 add-shift load), preserving integer RFLAGS (OF/SF/ZF/CF).
# Uses strictly write(1/2) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming in scripts/check-elf-reference.sh.
.global _start
.text

.equ WRITE, 1
.equ EXIT, 60
.equ EFL_MASK, 0x8c1 # OF(11) | SF(7) | ZF(6) | CF(0)

.macro CHECK_CASE id, got_reg, exp_imm
  movq $\id, %r12
  movq \got_reg, %r13
  movq $\exp_imm, %r14
  cmpq %r14, %r13
  jne .Lfail
.endm

_start:
  # Cases 1..4: indexed scale-8 RO jump table load (cmp + mov (%rbx,%rax,8))
  xor %r15d, %r15d
.Lloop_scaled:
  mov %r15, %rax
  lea jt_scaled(%rip), %rbx
  cmp $4, %rax
  jae .Lloop_scaled_done
  mov (%rbx,%rax,8), %rcx
  jmp *%rcx
.Lt0:
  mov $0x101, %rdx
  jmp .Lchk_scaled
.Lt1:
  mov $0x202, %rdx
  jmp .Lchk_scaled
.Lt2:
  mov $0x303, %rdx
  jmp .Lchk_scaled
.Lt3:
  mov $0x404, %rdx
.Lchk_scaled:
  mov %r15, %rax
  inc %rax
  shl $8, %rax
  mov %r15, %rsi
  inc %rsi
  or %rsi, %rax
  mov %r15, %r12
  add $1, %r12
  mov %rdx, %r13
  mov %rax, %r14
  cmp %r14, %r13
  jne .Lfail
  inc %r15
  jmp .Lloop_scaled
.Lloop_scaled_done:

  # Cases 5..8: add-shift (shl $3; add base) RO jump table load + RFLAGS check
  xor %r15d, %r15d
.Lloop_shift:
  mov %r15, %rax
  cmp $4, %rax
  jae .Lloop_shift_done
  shl $3, %rax
  lea jt_shift(%rip), %rbx
  add %rax, %rbx
  mov $1, %eax
  cmp $2, %eax # CF=1, SF=1, ZF=0, OF=0 -> 0x081
  mov (%rbx), %rcx
  jmp *%rcx
.Ls0:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  mov $0x501, %rdx
  jmp .Lchk_shift
.Ls1:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  mov $0x602, %rdx
  jmp .Lchk_shift
.Ls2:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  mov $0x703, %rdx
  jmp .Lchk_shift
.Ls3:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  mov $0x804, %rdx
.Lchk_shift:
  CHECK_CASE 9, %r11, 0x081
  mov %r15, %rax
  add $5, %rax
  shl $8, %rax
  mov %r15, %rsi
  inc %rsi
  or %rsi, %rax
  mov %r15, %r12
  add $5, %r12
  mov %rdx, %r13
  mov %rax, %r14
  cmp %r14, %r13
  jne .Lfail
  inc %r15
  jmp .Lloop_shift
.Lloop_shift_done:

  mov $WRITE, %eax
  mov $1, %edi
  lea ok_msg(%rip), %rsi
  mov $22, %edx
  syscall
  mov $EXIT, %eax
  xor %edi, %edi
  syscall

.Lfail:
  lea fail_buf+10(%rip), %rdi
  mov %r12, %rax
  call .Lfmt_hex64
  lea fail_buf+31(%rip), %rdi
  mov %r13, %rax
  call .Lfmt_hex64
  lea fail_buf+52(%rip), %rdi
  mov %r14, %rax
  call .Lfmt_hex64
  mov $WRITE, %eax
  mov $2, %edi
  lea fail_buf(%rip), %rsi
  mov $69, %edx
  syscall
  mov $EXIT, %eax
  mov $2, %edi
  syscall

.Lfmt_hex64:
  lea hex_digits(%rip), %r8
  mov $16, %ecx
.Lfmt_loop:
  rol $4, %rax
  mov %rax, %r9
  and $0xf, %r9
  movb (%r8,%r9,1), %r9b
  movb %r9b, (%rdi)
  inc %rdi
  dec %ecx
  jne .Lfmt_loop
  ret

.section .rodata
.align 8
jt_scaled:
  .quad .Lt0
  .quad .Lt1
  .quad .Lt2
  .quad .Lt3
jt_shift:
  .quad .Ls0
  .quad .Ls1
  .quad .Ls2
  .quad .Ls3

.data
.align 16
fail_buf:
  .ascii "FAIL case=0000000000000000 got=0000000000000000 exp=0000000000000000\n"
hex_digits:
  .ascii "0123456789abcdef"
ok_msg:
  .ascii "RO_JUMPTABLE_CACHE_OK\n"
