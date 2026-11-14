// SPDX-License-Identifier: MIT
// Build with the host C compiler's default static-PIE RELRO settings.

#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char RelroString[] = "static-pie-relocation-ok";
__attribute__((used)) static const char* const RelroPointer = RelroString;

static sigjmp_buf FaultJump;
static volatile sig_atomic_t FaultSignal;

static void HandleSegv(int Signal) {
  FaultSignal = Signal;
  siglongjmp(FaultJump, 1);
}

static int CheckArgumentsAndEnvironment(int Argc, char** Argv) {
  if (Argc != 2) {
    return 41;
  }
  if (Argv == NULL || Argv[0] == NULL) {
    return 42;
  }
  if (Argv[1] == NULL || strcmp(Argv[1], "relro-check") != 0) {
    return 43;
  }

  const char* const Marker = getenv("RELRO_CASE_VALUE");
  if (Marker == NULL) {
    return 44;
  }
  return strcmp(Marker, "static-pie-check") == 0 ? 0 : 45;
}

int main(int Argc, char** Argv) {
  const int ArgumentEnvironmentError = CheckArgumentsAndEnvironment(Argc, Argv);
  if (ArgumentEnvironmentError != 0) {
    return ArgumentEnvironmentError;
  }

  char* const Allocation = calloc(32, sizeof(*Allocation));
  if (Allocation == NULL) {
    return 22;
  }
  for (size_t Index = 0; Index < 32; ++Index) {
    if (Allocation[Index] != 0) {
      free(Allocation);
      return 23;
    }
  }
  Allocation[0] = 'x';
  free(Allocation);

  if (RelroPointer != RelroString || strcmp(RelroPointer, "static-pie-relocation-ok") != 0) {
    return 24;
  }
  if (printf("RELRO_GLIBC_OK:%s:%s\n", Argv[1], getenv("RELRO_CASE_VALUE")) < 0) {
    return 25;
  }

  struct sigaction Action = {0};
  Action.sa_handler = HandleSegv;
  if (sigemptyset(&Action.sa_mask) != 0 || sigaction(SIGSEGV, &Action, NULL) != 0) {
    return 26;
  }

  FaultSignal = 0;
  if (sigsetjmp(FaultJump, 1) == 0) {
    volatile uintptr_t* const RelroWord = (volatile uintptr_t*)(uintptr_t)&RelroPointer;
    *RelroWord = 0;
    return 27;
  }

  if (FaultSignal != SIGSEGV || RelroPointer != RelroString) {
    return 28;
  }
  if (printf("RELRO_READONLY_OK\n") < 0) {
    return 29;
  }
  return 7;
}
