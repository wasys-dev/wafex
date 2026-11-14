# SPDX-License-Identifier: MIT
# Minimal i386 SysV semaphore exercise for the x32 IPC multiplexor.

.section .text
.globl _start
.type _start,@function
_start:
  # semid = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600)
  movl $393, %eax
  xorl %ebx, %ebx
  movl $1, %ecx
  movl $0x380, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_semget
  movl %eax, semid

  # The newly created semaphore starts at zero. Increment and decrement it
  # through the IPC multiplexor, then wait for its value to be zero.
  movl $117, %eax
  movl $1, %ebx                 # OP_SEMOP
  movl semid, %ecx
  movl $1, %edx                 # nsops
  xorl %esi, %esi
  movl $op_increment, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_increment

  movl $117, %eax
  movl $1, %ebx                 # OP_SEMOP
  movl semid, %ecx
  movl $1, %edx
  xorl %esi, %esi
  movl $op_decrement, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_decrement

  movl $117, %eax
  movl $1, %ebx                 # OP_SEMOP
  movl semid, %ecx
  movl $1, %edx
  xorl %esi, %esi
  movl $op_zero, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_zero_wait

  # A decrement on zero must time out with EAGAIN using the 32-bit timespec
  # carried in the fifth IPC argument.
  movl $117, %eax
  movl $4, %ebx                 # OP_SEMTIMEDOP
  movl semid, %ecx
  movl $1, %edx
  xorl %esi, %esi
  movl $op_decrement, %edi
  movl $timeout32, %ebp
  int $0x80
  cmpl $-11, %eax               # -EAGAIN
  jne .Lfail_timed_wait

  # Exercise the direct time64 syscall route with its 16-byte timeout wire.
  movl $420, %eax               # semtimedop_time64
  movl semid, %ebx
  movl $op_decrement, %ecx
  movl $1, %edx
  movl $timeout64, %esi
  int $0x80
  cmpl $-11, %eax
  jne .Lfail_time64_wait

  # IPC_RMID is scalar: the kernel does not dereference the union argument.
  # Use the direct semctl syscall for cleanup; this path does not marshal the
  # semaphore operation array or timeout pointers under test above.
  movl $394, %eax               # semctl
  movl semid, %ebx
  xorl %ecx, %ecx               # semnum
  xorl %edx, %edx               # IPC_RMID
  xorl %esi, %esi               # ignored union value
  int $0x80
  testl %eax, %eax
  js .Lfail_remove

  movl $4, %eax                 # write(1, success, success_len)
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80

  movl $1, %eax                 # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_semget:
  movl $11, %ebx
  jmp .Lexit_failure
.Lfail_increment:
  movl $12, %ebx
  jmp .Lremove_then_fail
.Lfail_decrement:
  movl $13, %ebx
  jmp .Lremove_then_fail
.Lfail_zero_wait:
  movl $14, %ebx
  jmp .Lremove_then_fail
.Lfail_timed_wait:
  movl $15, %ebx
  jmp .Lremove_then_fail
.Lfail_time64_wait:
  movl $17, %ebx
  jmp .Lremove_then_fail
.Lfail_remove:
  movl $16, %ebx
  jmp .Lexit_failure

.Lremove_then_fail:
  pushl %ebx
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  int $0x80
  popl %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .rodata
success:
  .ascii "SYSV_SEMAPHORE_OK\n"
.set success_len, . - success

.section .data
.align 4
semid:
  .long -1

# struct sembuf { uint16_t sem_num; int16_t sem_op; int16_t sem_flg; }
op_increment:
  .short 0, 1, 0
op_decrement:
  .short 0, -1, 0
op_zero:
  .short 0, 0, 0

# i386 time32 struct timespec: two signed 32-bit fields.
timeout32:
  .long 0, 1000000
timeout64:
  .quad 0, 1000000

.section .note.GNU-stack,"",@progbits
