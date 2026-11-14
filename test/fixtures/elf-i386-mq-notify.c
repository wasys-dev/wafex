// SPDX-License-Identifier: MIT
// Native i386 kernel-ABI fixture for mq_notify registration, delivery,
// sigval preservation, and NULL-event unregister behavior. Uses raw int80
// calls so it can be built as a freestanding 32-bit static executable.
typedef unsigned int u32;
typedef signed int s32;

typedef struct {
  u32 Value;
  s32 Signal;
  s32 Notify;
  u32 Union[13];
} Sigevent32;

_Static_assert(sizeof(Sigevent32) == 64, "i386 sigevent must be 64 bytes");
_Static_assert(__builtin_offsetof(Sigevent32, Value) == 0, "i386 sigevent value offset");
_Static_assert(__builtin_offsetof(Sigevent32, Signal) == 4, "i386 sigevent signal offset");
_Static_assert(__builtin_offsetof(Sigevent32, Notify) == 8, "i386 sigevent notify offset");
_Static_assert(__builtin_offsetof(Sigevent32, Union) == 12, "i386 sigevent union offset");

static inline s32 Syscall5(u32 Number, u32 A1, u32 A2, u32 A3, u32 A4, u32 A5) {
  s32 Result;
  __asm__ volatile("int $0x80" : "=a"(Result) : "0"(Number), "b"(A1), "c"(A2), "d"(A3), "S"(A4), "D"(A5) : "cc", "memory");
  return Result;
}

static inline s32 Call(u32 Number, u32 A1, u32 A2, u32 A3, u32 A4) {
  return Syscall5(Number, A1, A2, A3, A4, 0);
}

static inline s32 Call2(u32 Number, u32 A1, u32 A2) {
  return Syscall5(Number, A1, A2, 0, 0, 0);
}

// The raw mq_open syscall expects the POSIX-leading slash to have been
// stripped by libc's mq_open wrapper.
static const char Prefix[] = "fex-i386-mq-notify-";
static const char Success[] = "MQ_NOTIFY_I386_OK\n";
static const char Failure[] = "MQ_NOTIFY_I386_FAIL\n";
static char Name[80];
static char Message[8];
static Sigevent32 Event;
static u32 SignalSet[2];
static u32 SignalInfo[32];
static s32 Queue = -1;
static u32 QueueOwned;

static void WriteText(const char* Text, u32 Length) {
  (void)Call(4, 1, (u32)Text, Length, 0);
}

static void Finish(s32 Status) {
  (void)Call2(1, (u32)Status, 0);
  __builtin_unreachable();
}

static void Fail(void) {
  if (Queue >= 0) {
    (void)Call2(6, (u32)Queue, 0);
    Queue = -1;
  }
  if (QueueOwned && Name[0] != 0) {
    (void)Call2(278, (u32)Name, 0);
    QueueOwned = 0;
  }
  WriteText(Failure, sizeof(Failure) - 1);
  Finish(1);
}

static void SetName(u32 PID, u32 Attempt) {
  u32 Out = 0;
  for (u32 I = 0; Prefix[I] != 0; ++I) {
    Name[Out++] = Prefix[I];
  }
  char Digits[16];
  u32 Count = 0;
  do {
    Digits[Count++] = (char)('0' + PID % 10);
    PID /= 10;
  } while (PID != 0);
  while (Count != 0) {
    Name[Out++] = Digits[--Count];
  }
  Name[Out++] = '-';
  Name[Out++] = (char)('0' + Attempt / 10);
  Name[Out++] = (char)('0' + Attempt % 10);
  Name[Out] = 0;
}

static s32 WaitForSignal(u32 TimeoutSeconds) {
  // x86 kernel siginfo_t is 128 bytes; si_signo/code occupy the first
  // three words, and SI_MESGQ's sigval is the fifth word.
  for (u32 I = 0; I != 32; ++I) {
    SignalInfo[I] = 0;
  }
  u32 Timeout[2] = {TimeoutSeconds, 0};
  return Syscall5(177, (u32)SignalSet, (u32)SignalInfo, (u32)Timeout, 8, 0);
}

static s32 Run(void) {
  const s32 PID = Call2(20, 0, 0);
  if (PID <= 0) {
    Fail();
  }

  // x86 mq_attr is eight 32-bit words; only the first four are inputs.
  u32 Attr[8] = {0, 4, 8, 0, 0, 0, 0, 0};
  for (u32 Attempt = 0; Attempt != 16; ++Attempt) {
    SetName((u32)PID, Attempt);
    Queue = Call(277, (u32)Name, 0xC2, 0600, (u32)Attr);
    if (Queue >= 0) {
      QueueOwned = 1;
      break;
    }
    if (Queue != -17) { // EEXIST: retry another unique name only.
      Fail();
    }
  }
  if (Queue < 0) {
    Fail();
  }

  // SIGUSR1 is bit 9 in the 8-byte kernel sigset_t.
  SignalSet[0] = 1u << (10 - 1);
  SignalSet[1] = 0;
  if (Call(175, 0, (u32)SignalSet, 0, 8) != 0) { // SIG_BLOCK
    Fail();
  }

  Event.Value = 0xf6543210u; // The high bit catches accidental sign extension.
  Event.Signal = 10;         // SIGUSR1
  Event.Notify = 0;          // SIGEV_SIGNAL
  if (Call2(281, (u32)Queue, (u32)&Event) != 0) {
    Fail();
  }
  Message[0] = 'a';
  if (Syscall5(279, (u32)Queue, (u32)Message, 1, 0, 0) != 0) {
    Fail();
  }
  if (WaitForSignal(2) != 10 || SignalInfo[0] != 10 || SignalInfo[2] != (u32)-3 || SignalInfo[5] != 0xf6543210u) {
    Fail();
  }
  if (Syscall5(280, (u32)Queue, (u32)Message, sizeof(Message), 0, 0) != 1 || Message[0] != 'a') {
    Fail();
  }

  if (Call2(281, (u32)Queue, (u32)&Event) != 0 || Call2(281, (u32)Queue, 0) != 0) {
    Fail();
  }
  Message[0] = 'b';
  if (Syscall5(279, (u32)Queue, (u32)Message, 1, 0, 0) != 0) {
    Fail();
  }
  if (WaitForSignal(0) != -11) { // EAGAIN means NULL unregister took effect.
    Fail();
  }
  if (Syscall5(280, (u32)Queue, (u32)Message, sizeof(Message), 0, 0) != 1 || Message[0] != 'b') {
    Fail();
  }

  if (Call2(6, (u32)Queue, 0) != 0) {
    Fail();
  }
  Queue = -1;
  if (Call2(278, (u32)Name, 0) != 0) {
    Fail();
  }
  QueueOwned = 0;
  Name[0] = 0;
  WriteText(Success, sizeof(Success) - 1);
  return 0;
}

void _start(void) {
  Finish(Run());
}
