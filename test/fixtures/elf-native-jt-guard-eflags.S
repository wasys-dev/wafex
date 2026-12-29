# SPDX-License-Identifier: MIT
# WasmIRProbe-compatible x86-64 oracle for guarded indirect jump-table
# dispatch (cmp idx, 4; ja default; mov (%rbx,%rax,8), %rcx; jmp *%rcx)
# checking both in-bounds targets (0..3), out-of-range fallback (4..5),
# and preserved guard-compare RFLAGS (OF/SF/ZF/CF).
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
  xor %r15d, %r15d
.Lloop:
  cmp $6, %r15
  jae .Ldone
  mov %r15, %rax
  lea jt_guard(%rip), %rbx
  cmp $4, %rax
  jae .Ldefault
  mov (%rbx,%rax,8), %rcx
  jmp *%rcx
.Lt0:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  mov $0x11, %rdx
  jmp .Lcheck_in
.Lt1:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  mov $0x22, %rdx
  jmp .Lcheck_in
.Lt2:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  mov $0x33, %rdx
  jmp .Lcheck_in
.Lt3:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  mov $0x44, %rdx
.Lcheck_in:
  CHECK_CASE 1, %r11, 0x081
  mov %r15, %rax
  inc %rax
  imul $0x11, %rax, %rax
  mov %r15, %r12
  add $10, %r12
  mov %rdx, %r13
  mov %rax, %r14
  cmp %r14, %r13
  jne .Lfail
  inc %r15
  jmp .Lloop

.Ldefault:
  pushfq
  pop %r11
  and $EFL_MASK, %r11
  cmp $4, %r15
  jne .Ldef5
  CHECK_CASE 4, %r11, 0x040 # 4 == 4 -> ZF=1
  jmp .Ldef_next
.Ldef5:
  CHECK_CASE 5, %r11, 0x000 # 5 > 4 -> CF=ZF=SF=OF=0
.Ldef_next:
  inc %r15
  jmp .Lloop

.Ldone:
  mov $WRITE, %eax
  mov $1, %edi
  lea ok_msg(%rip), %rsi
  mov $19, %edx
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
jt_guard:
  .quad .Lt0
  .quad .Lt1
  .quad .Lt2
  .quad .Lt3

.data
.align 16
fail_buf:
  .ascii "FAIL case=0000000000000000 got=0000000000000000 exp=0000000000000000\n"
hex_digits:
  .ascii "0123456789abcdef"
ok_msg:
  .ascii "JT_GUARD_EFLAGS_OK\n"
