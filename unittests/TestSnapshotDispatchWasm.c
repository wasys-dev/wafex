// SPDX-License-Identifier: MIT
#include "Interface/Core/Dispatcher/SnapshotDispatch.h"
#include "Runtime/SnapshotFrame.h"

void* memcpy(void* Destination, const void* Source, __SIZE_TYPE__ Length) {
  volatile uint8_t* Out = (volatile uint8_t*)Destination;
  const volatile uint8_t* In = (const volatile uint8_t*)Source;
  for (__SIZE_TYPE__ I = 0; I < Length; ++I) Out[I] = In[I];
  return Destination;
}

void* memset(void* Destination, int Value, __SIZE_TYPE__ Length) {
  volatile uint8_t* Out = (volatile uint8_t*)Destination;
  for (__SIZE_TYPE__ I = 0; I < Length; ++I) Out[I] = (uint8_t)Value;
  return Destination;
}

struct Harness {
  _Alignas(4096) uint8_t Code[4096];
  uint32_t Mode;
  uint32_t IRQ;
  uint32_t IRQDuringInstall;
  uint32_t IRQAfterBlock;
  uint32_t CurrentCount;
  uint32_t Installs;
  uint32_t Releases;
  uint32_t Executions;
  uint32_t Limits[64];
};

enum { Sequential, TightLoop, RoundTrip };
static struct Harness* ActiveHarness;

static uint64_t ExecuteBlock(uint64_t FrameAddress) {
  uint8_t* Frame = (uint8_t*)(uintptr_t)FrameAddress;
  uint64_t RIP;
  __builtin_memcpy(&RIP, Frame + SnapshotRip, sizeof(RIP));
  if (ActiveHarness->Mode == Sequential) {
    RIP += ActiveHarness->CurrentCount;
    __builtin_memcpy(Frame + SnapshotRip, &RIP, sizeof(RIP));
  }
  const uint32_t Remaining = 0;
  __builtin_memcpy(Frame + SnapshotBudget, &Remaining, sizeof(Remaining));
  ++ActiveHarness->Executions;
  if (ActiveHarness->IRQAfterBlock == ActiveHarness->Executions) ActiveHarness->IRQ = 1;
  return 0;
}

static struct WafexPage Resolve(void* Opaque, uint64_t Address, enum WafexAccess Access,
                                uint64_t RIP, unsigned Completed) {
  (void)Address;
  (void)RIP;
  (void)Completed;
  struct Harness* H = (struct Harness*)Opaque;
  if (Access != WafexExecute) return (struct WafexPage){0};
  return (struct WafexPage){.base = H->Code, .present = 1, .writable = 0};
}

static enum WafexInstallStatus Install(uint64_t RIP, const unsigned char* Bytes, unsigned Length,
                                       unsigned Limit, struct WafexInstallation* Result) {
  (void)RIP;
  (void)Bytes;
  (void)Length;
  struct Harness* H = ActiveHarness;
  if (H->Installs >= 64) return WafexRejected;
  H->Limits[H->Installs++] = Limit;
  H->CurrentCount = H->Mode == TightLoop ? 1 : Limit;
  Result->block = ExecuteBlock;
  Result->count = H->CurrentCount;
  if (H->IRQDuringInstall) H->IRQ = 1;
  return WafexInstalled;
}

static void Release(void) {
  ++ActiveHarness->Releases;
}

static struct WafexRun MakeRun(struct Harness* H, uint64_t Budget, uint64_t* GPR,
                               uint64_t XMM[16][2], struct WafexX87 X87,
                               uint64_t RIP, uint64_t Flags) {
  return (struct WafexRun){
    .gpr = GPR,
    .xmm = XMM,
    .pc = RIP,
    .flags = Flags,
    .budget = Budget,
    .retired = 0,
    .fs_base = 0x123456789abcdef0ULL,
    .gs_base = 0xfedcba9876543210ULL,
    .mxcsr = 0x1f80,
    .x87 = X87,
    .irq = &H->IRQ,
    .opaque = H,
    .resolve = Resolve,
    .install = Install,
    .release = Release,
  };
}

static int TestBudgets(void) {
  const uint64_t Budgets[] = {1, 3, 32, 1000};
  for (unsigned B = 0; B < sizeof(Budgets) / sizeof(Budgets[0]); ++B) {
    struct Harness H = {0};
    H.Mode = Sequential;
    ActiveHarness = &H;
    uint64_t GPR[16] = {0};
    uint64_t XMM[16][2] = {{0}};
    uint64_t ST[8][2] = {{0}};
    struct WafexRun Run = MakeRun(&H, Budgets[B], GPR, XMM,
                                  (struct WafexX87){.st = ST}, 0x400000, 0x202);
    if (WafexDispatchSnapshots(&Run) != WafexSlice || Run.budget ||
        Run.retired != Budgets[B] || Run.pc != 0x400000 + Budgets[B]) return 10 + B;
    if (H.Installs != (Budgets[B] + 31) / 32 || H.Releases != H.Installs) return 20 + B;
    if (H.Limits[0] != (Budgets[B] < 32 ? Budgets[B] : 32)) return 30 + B;
    if (Budgets[B] == 1000 && H.Limits[H.Installs - 1] != 8) return 40;
  }
  return 0;
}

static int TestTightLoopIRQ(void) {
  struct Harness H = {0};
  H.Mode = TightLoop;
  H.IRQAfterBlock = 1;
  ActiveHarness = &H;
  uint64_t GPR[16] = {0};
  uint64_t XMM[16][2] = {{0}};
  uint64_t ST[8][2] = {{0}};
  struct WafexRun Run = MakeRun(&H, 1000, GPR, XMM,
                                (struct WafexX87){.st = ST}, 0x401000, 0x202);
  if (WafexDispatchSnapshots(&Run) != WafexInterrupted || H.Executions != 1 ||
      H.Installs != 1 || H.Releases != 1 || Run.pc != 0x401000 ||
      Run.retired != 1 || Run.budget != 999) return 50;
  return 0;
}

static int TestIRQPostedDuringCompile(void) {
  struct Harness H = {0};
  H.Mode = RoundTrip;
  H.IRQDuringInstall = 1;
  ActiveHarness = &H;
  uint64_t GPR[16] = {0};
  uint64_t XMM[16][2] = {{0}};
  uint64_t ST[8][2] = {{0}};
  struct WafexRun Run = MakeRun(&H, 100, GPR, XMM,
                                (struct WafexX87){.st = ST}, 0x402100, 0x202);
  if (WafexDispatchSnapshots(&Run) != WafexInterrupted || H.Installs != 1 ||
      H.Executions || H.Releases != 1 || Run.pc != 0x402100 ||
      Run.budget != 100 || Run.retired) return 55;
  return 0;
}

static int TestStateRoundTrip(void) {
  struct Harness H = {0};
  H.Mode = RoundTrip;
  ActiveHarness = &H;
  uint64_t GPR[16], ExpectedGPR[16];
  uint64_t XMM[16][2], ExpectedXMM[16][2];
  uint64_t ST[8][2] = {{0}};
  for (unsigned I = 0; I < 16; ++I) {
    GPR[I] = 0x1020304050607080ULL ^ ((uint64_t)I * 0x0101010101010101ULL);
    XMM[I][0] = 0x8877665544332211ULL + I;
    XMM[I][1] = 0x0123456789abcdefULL ^ I;
    ExpectedGPR[I] = GPR[I];
    ExpectedXMM[I][0] = XMM[I][0];
    ExpectedXMM[I][1] = XMM[I][1];
  }
  ST[0][0] = 0x8000000000000000ULL; ST[0][1] = 0x3fff;
  ST[2][0] = 1;
  ST[3][0] = 0x8000000000000000ULL; ST[3][1] = 0x4000;
  ST[4][0] = 0x9000000000000000ULL; ST[4][1] = 0x4001;
  ST[6][0] = 0xffffffffffffffffULL; ST[6][1] = 0x7fff;
  uint64_t ExpectedST[8][2];
  for (unsigned I = 0; I < 8; ++I) {
    ExpectedST[I][0] = ST[I][0];
    ExpectedST[I][1] = ST[I][1];
  }
  const struct WafexX87 X87 = {
    .st = ST,
    .instruction_pointer = 0x1234567890abcdefULL,
    .control = 0x077f,
    .status = 0xffff,
    .tag = 0xe4e4,
  };
  struct WafexRun Run = MakeRun(&H, 1, GPR, XMM, X87, 0x403000, 0x0ed7);
  if (WafexDispatchSnapshots(&Run) != WafexSlice || Run.pc != 0x403000 ||
      Run.flags != 0x0ed7 || Run.fs_base != 0x123456789abcdef0ULL ||
      Run.gs_base != 0xfedcba9876543210ULL || Run.mxcsr != 0x1f80) return 60;
  for (unsigned I = 0; I < 16; ++I) {
    if (GPR[I] != ExpectedGPR[I] || XMM[I][0] != ExpectedXMM[I][0] ||
        XMM[I][1] != ExpectedXMM[I][1]) return 61;
  }
  for (unsigned I = 0; I < 8; ++I) {
    if (ST[I][0] != ExpectedST[I][0] || ST[I][1] != ExpectedST[I][1]) return 62;
  }
  if (Run.x87.control != X87.control || Run.x87.status != X87.status ||
      Run.x87.tag != X87.tag || Run.x87.instruction_pointer != X87.instruction_pointer) return 63;
  return 0;
}

__attribute__((export_name("run_wafex_snapshot_tests")))
int run_wafex_snapshot_tests(void) {
  int Result = TestBudgets();
  if (Result) return Result;
  Result = TestTightLoopIRQ();
  if (Result) return Result;
  Result = TestIRQPostedDuringCompile();
  if (Result) return Result;
  return TestStateRoundTrip();
}
