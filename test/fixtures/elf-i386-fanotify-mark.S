// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-fanotify-mark.S \
//     -o /tmp/elf-i386-fanotify-mark
// Exercise the six-register i386 fanotify_mark ABI and read a real FAN_OPEN event.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_getpid, 20
.equ SYS_poll, 168
.equ SYS_openat, 295
.equ SYS_unlinkat, 301
.equ SYS_fanotify_init, 338
.equ SYS_fanotify_mark, 339

.equ AT_FDCWD, -100
.equ O_RDONLY, 0
.equ O_WRONLY, 1
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ O_LARGEFILE, 0x8000
.equ FAN_CLOEXEC, 0x1
.equ FAN_NONBLOCK, 0x2
.equ FAN_MARK_ADD, 0x1
.equ FAN_OPEN, 0x20
.equ FANOTIFY_METADATA_VERSION, 3
.equ FAN_EVENT_METADATA_SIZE, 24
.equ POLLIN, 1
.equ PATH_PREFIX_LEN, 23
.equ PAYLOAD_LEN, 1
.equ SUCCESS_LEN, 17

.section .text
.global _start
.type _start,@function
_start:
  cld

  // Build a private path using the current PID, avoiding shared test names.
  mov eax, SYS_getpid
  int 0x80
  test eax, eax
  js .Lfail_getpid
  lea edi, pid_digits_end-1
  mov BYTE PTR [edi], 0
  mov ecx, 10
.Lpid_to_ascii:
  dec edi
  xor edx, edx
  div ecx
  add dl, '0'
  mov BYTE PTR [edi], dl
  test eax, eax
  jnz .Lpid_to_ascii
  mov DWORD PTR [pid_start], edi
  mov eax, OFFSET pid_digits_end-1
  sub eax, edi
  mov DWORD PTR [pid_length], eax
  lea esi, path_prefix
  lea edi, watched_path
  mov ecx, PATH_PREFIX_LEN
  rep movsb
  mov esi, DWORD PTR [pid_start]
  mov ecx, DWORD PTR [pid_length]
  rep movsb
  mov BYTE PTR [edi], 0

  // Create the watched file before installing its inode mark.
  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET watched_path
  mov edx, (O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC)
  mov esi, 0600
  int 0x80
  test eax, eax
  js .Lfail_create_file
  mov DWORD PTR [target_fd], eax
  mov DWORD PTR [file_created], 1
  mov eax, SYS_write
  mov ebx, DWORD PTR [target_fd]
  mov ecx, OFFSET payload
  mov edx, PAYLOAD_LEN
  int 0x80
  cmp eax, PAYLOAD_LEN
  jne .Lfail_write_file
  mov eax, SYS_close
  mov ebx, DWORD PTR [target_fd]
  int 0x80
  test eax, eax
  jne .Lfail_close_file
  mov DWORD PTR [target_fd], -1

  // FANOTIFY_CLASS_NOTIF needs no response; no permission failure is skipped.
  mov eax, SYS_fanotify_init
  mov ebx, (FAN_CLOEXEC | FAN_NONBLOCK)
  mov ecx, (O_RDONLY | O_LARGEFILE)
  int 0x80
  test eax, eax
  js .Lfail_init
  mov DWORD PTR [fan_fd], eax

  // i386 splits the u64 mask across registers 3 and 4, before dirfd/path.
  mov eax, SYS_fanotify_mark
  mov ebx, DWORD PTR [fan_fd]
  mov ecx, FAN_MARK_ADD
  mov edx, FAN_OPEN
  xor esi, esi
  mov edi, AT_FDCWD
  mov ebp, OFFSET watched_path
  int 0x80
  test eax, eax
  jne .Lfail_mark

  // Opening the marked file must produce an event with an owned event FD.
  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET watched_path
  mov edx, (O_RDONLY | O_CLOEXEC)
  xor esi, esi
  int 0x80
  test eax, eax
  js .Lfail_open_trigger
  mov DWORD PTR [target_fd], eax

  mov eax, DWORD PTR [fan_fd]
  mov DWORD PTR [poll_descriptor], eax
  mov WORD PTR [poll_descriptor+4], POLLIN
  mov WORD PTR [poll_descriptor+6], 0
  mov eax, SYS_poll
  mov ebx, OFFSET poll_descriptor
  mov ecx, 1
  mov edx, 5000
  int 0x80
  cmp eax, 1
  jne .Lfail_poll
  mov ax, WORD PTR [poll_descriptor+6]
  test ax, POLLIN
  jz .Lfail_poll

  mov eax, SYS_read
  mov ebx, DWORD PTR [fan_fd]
  mov ecx, OFFSET event_metadata
  mov edx, FAN_EVENT_METADATA_SIZE
  int 0x80
  cmp eax, FAN_EVENT_METADATA_SIZE
  jne .Lfail_read_event
  cmp BYTE PTR [event_metadata+4], FANOTIFY_METADATA_VERSION
  jne .Lfail_metadata
  cmp WORD PTR [event_metadata+6], FAN_EVENT_METADATA_SIZE
  jne .Lfail_metadata
  cmp DWORD PTR [event_metadata], FAN_EVENT_METADATA_SIZE
  jne .Lfail_metadata
  cmp DWORD PTR [event_metadata+8], FAN_OPEN
  jne .Lfail_metadata
  cmp DWORD PTR [event_metadata+12], 0
  jne .Lfail_metadata
  mov eax, DWORD PTR [event_metadata+16]
  test eax, eax
  js .Lfail_metadata
  mov DWORD PTR [event_fd], eax

  mov eax, SYS_read
  mov ebx, DWORD PTR [event_fd]
  mov ecx, OFFSET readback
  mov edx, PAYLOAD_LEN
  int 0x80
  cmp eax, PAYLOAD_LEN
  jne .Lfail_read_payload
  mov al, BYTE PTR [readback]
  cmp al, BYTE PTR [payload]
  jne .Lfail_read_payload

  mov eax, SYS_close
  mov ebx, DWORD PTR [event_fd]
  int 0x80
  test eax, eax
  jne .Lfail_cleanup
  mov DWORD PTR [event_fd], -1
  mov eax, SYS_close
  mov ebx, DWORD PTR [target_fd]
  int 0x80
  test eax, eax
  jne .Lfail_cleanup
  mov DWORD PTR [target_fd], -1
  mov eax, SYS_close
  mov ebx, DWORD PTR [fan_fd]
  int 0x80
  test eax, eax
  jne .Lfail_cleanup
  mov DWORD PTR [fan_fd], -1
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET watched_path
  xor edx, edx
  int 0x80
  test eax, eax
  jne .Lfail_cleanup
  mov DWORD PTR [file_created], 0

  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, SUCCESS_LEN
  int 0x80
  cmp eax, SUCCESS_LEN
  jne .Lfail_write_success
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_getpid:         mov ebx, 1; jmp .Lcleanup
.Lfail_create_file:    mov ebx, 2; jmp .Lcleanup
.Lfail_write_file:     mov ebx, 3; jmp .Lcleanup
.Lfail_close_file:     mov ebx, 4; jmp .Lcleanup
.Lfail_init:            mov ebx, 5; jmp .Lcleanup
.Lfail_mark:            mov ebx, 6; jmp .Lcleanup
.Lfail_open_trigger:   mov ebx, 7; jmp .Lcleanup
.Lfail_poll:            mov ebx, 8; jmp .Lcleanup
.Lfail_read_event:      mov ebx, 9; jmp .Lcleanup
.Lfail_metadata:        mov ebx, 10; jmp .Lcleanup
.Lfail_read_payload:    mov ebx, 11; jmp .Lcleanup
.Lfail_cleanup:         mov ebx, 12; jmp .Lexit
.Lfail_write_success:   mov ebx, 13; jmp .Lexit
.Lcleanup:
  mov DWORD PTR [failure_code], ebx
  cmp DWORD PTR [event_fd], -1
  je .Lcleanup_target
  mov eax, SYS_close
  mov ebx, DWORD PTR [event_fd]
  int 0x80
.Lcleanup_target:
  cmp DWORD PTR [target_fd], -1
  je .Lcleanup_fan
  mov eax, SYS_close
  mov ebx, DWORD PTR [target_fd]
  int 0x80
.Lcleanup_fan:
  cmp DWORD PTR [fan_fd], -1
  je .Lcleanup_unlink
  mov eax, SYS_close
  mov ebx, DWORD PTR [fan_fd]
  int 0x80
.Lcleanup_unlink:
  cmp DWORD PTR [file_created], 0
  je .Lexit_saved
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET watched_path
  xor edx, edx
  int 0x80
.Lexit_saved:
  mov ebx, DWORD PTR [failure_code]
.Lexit:
  mov eax, SYS_exit
  int 0x80
.size _start, .-_start

.section .rodata
path_prefix:
  .ascii "/tmp/fex-fanotify-i386-"
payload:
  .ascii "F"
success:
  .ascii "FANOTIFY_I386_OK\n"

.section .data
.balign 4
pid_start:
  .long 0
pid_length:
  .long 0
fan_fd:
  .long -1
target_fd:
  .long -1
event_fd:
  .long -1
file_created:
  .long 0
failure_code:
  .long 0
watched_path:
  .zero 64
poll_descriptor:
  .long -1
  .word 0
  .word 0
event_metadata:
  .zero FAN_EVENT_METADATA_SIZE
readback:
  .zero PAYLOAD_LEN
pid_digits:
  .zero 16
pid_digits_end:
  .byte 0

.section .note.GNU-stack,"",@progbits
