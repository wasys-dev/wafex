# SPDX-License-Identifier: MIT
# Exercises i386 inotify_add_watch with a 32-bit guest pathname. The watch is
# on a directory so creating a child verifies the returned name as well as the
# watch descriptor and mask.
# Build with: clang-18 -m32 -nostdlib -static -Wl,-m,elf_i386 -Wl,-e,_start \
#   test/fixtures/elf-x32-inotify-watch.S -o /tmp/elf-x32-inotify-watch

.section .text
.global _start
.type _start,@function
_start:
  mov $20, %eax                    # i386 __NR_getpid
  int $0x80
  mov %eax, %edi
  mov $10, %esi
  lea inotify_dir+26, %ebx
  mov $10, %ecx
.Lformat_pid:
  mov %edi, %eax
  xor %edx, %edx
  div %esi
  add $'0', %dl
  mov %dl, (%ebx)
  mov %eax, %edi
  dec %ebx
  loop .Lformat_pid

  mov $39, %eax                    # mkdir(path, 0700)
  mov $inotify_dir, %ebx
  mov $0700, %ecx
  int $0x80
  test %eax, %eax
  js fail_mkdir

  mov $295, %eax                   # openat(AT_FDCWD, path, O_DIRECTORY|O_CLOEXEC)
  mov $-100, %ebx
  mov $inotify_dir, %ecx
  mov $0x90000, %edx               # O_DIRECTORY | O_CLOEXEC
  xor %esi, %esi
  int $0x80
  test %eax, %eax
  js fail_open_dir
  mov %eax, dir_fd

  mov $332, %eax                   # inotify_init1(IN_CLOEXEC|IN_NONBLOCK)
  mov $0x80800, %ebx
  int $0x80
  test %eax, %eax
  js fail_inotify_init
  mov %eax, inotify_fd
  mov %eax, poll_fd

  mov $292, %eax                   # inotify_add_watch(fd, path, IN_CREATE)
  mov inotify_fd, %ebx
  mov $inotify_dir, %ecx
  mov $0x100, %edx
  int $0x80
  test %eax, %eax
  js fail_add_watch
  mov %eax, watch_descriptor

  mov $295, %eax                   # openat(dirfd, "entry", O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC)
  mov dir_fd, %ebx
  mov $child_name, %ecx
  mov $0x800c1, %edx
  mov $0600, %esi
  int $0x80
  test %eax, %eax
  js fail_create
  mov %eax, child_fd
  mov $6, %eax                     # close(childfd)
  mov child_fd, %ebx
  int $0x80
  test %eax, %eax
  js fail_close_child

  mov $168, %eax                   # poll(inotify fd, POLLIN, 2000 ms)
  mov $poll_fd, %ebx
  mov $1, %ecx
  mov $2000, %edx
  int $0x80
  cmp $1, %eax
  jne fail_poll
  cmpw $1, poll_fd+6
  jne fail_poll_events

  mov $3, %eax                     # read(inotify fd, event buffer, 128)
  mov inotify_fd, %ebx
  mov $event_buffer, %ecx
  mov $128, %edx
  int $0x80
  cmp $32, %eax                    # 16-byte header plus 16-byte padded name
  jne fail_read
  mov watch_descriptor, %edx
  cmp %edx, event_buffer
  jne fail_wd
  cmpl $0x100, event_buffer+4      # IN_CREATE
  jne fail_mask
  cmpl $0, event_buffer+8          # cookie
  jne fail_cookie
  cmpl $16, event_buffer+12        # name storage length
  jne fail_name_length
  cmpl $0x72746e65, event_buffer+16 # "entr"
  jne fail_name
  cmpl $0x00000079, event_buffer+20 # "y\0\0\0"
  jne fail_name

  mov $293, %eax                   # inotify_rm_watch(fd, wd)
  mov inotify_fd, %ebx
  mov watch_descriptor, %ecx
  int $0x80
  test %eax, %eax
  js fail_remove_watch

  mov $301, %eax                   # unlinkat(dirfd, "entry", 0)
  mov dir_fd, %ebx
  mov $child_name, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax
  js fail_unlink

  mov $6, %eax                     # close(inotify fd)
  mov inotify_fd, %ebx
  int $0x80
  mov $6, %eax                     # close(directory fd)
  mov dir_fd, %ebx
  int $0x80
  mov $40, %eax                    # rmdir(path)
  mov $inotify_dir, %ebx
  int $0x80
  test %eax, %eax
  js fail_rmdir

  mov $4, %eax                     # write success token
  mov $1, %ebx
  mov $success_token, %ecx
  mov $(success_token_end-success_token), %edx
  int $0x80
  cmp $(success_token_end-success_token), %eax
  jne fail_token
  mov $1, %eax                     # exit(7)
  mov $7, %ebx
  int $0x80

fail_mkdir:          mov $31, %ebx; jmp fail
fail_open_dir:       mov $32, %ebx; jmp fail
fail_inotify_init:   mov $33, %ebx; jmp fail
fail_add_watch:      mov $34, %ebx; jmp fail
fail_create:         mov $35, %ebx; jmp fail
fail_close_child:    mov $36, %ebx; jmp fail
fail_poll:           mov $37, %ebx; jmp fail
fail_poll_events:    mov $38, %ebx; jmp fail
fail_read:           mov $39, %ebx; jmp fail
fail_wd:             mov $40, %ebx; jmp fail
fail_mask:           mov $41, %ebx; jmp fail
fail_cookie:         mov $42, %ebx; jmp fail
fail_name_length:    mov $43, %ebx; jmp fail
fail_name:           mov $44, %ebx; jmp fail
fail_remove_watch:   mov $45, %ebx; jmp fail
fail_unlink:         mov $46, %ebx; jmp fail
fail_rmdir:          mov $47, %ebx; jmp fail
fail_token:          mov $48, %ebx
fail:
  mov $1, %eax
  int $0x80
.size _start, .-_start

.section .rodata
child_name:
  .asciz "entry"
success_token:
  .ascii "X32_INOTIFY_WATCH_OK\n"
success_token_end:

.section .data
.balign 4
inotify_dir:
  .ascii "/tmp/fex-inotify-0000000000\0"
dir_fd:
  .long -1
inotify_fd:
  .long -1
watch_descriptor:
  .long -1
child_fd:
  .long -1
poll_fd:
  .long -1
  .short 1
  .short 0

.section .bss
.balign 4
event_buffer:
  .zero 128

.section .note.GNU-stack,"",@progbits
