// SPDX-License-Identifier: MIT
// Private init wrapper that supplies a known guest environment for the RELRO
// static-PIE fixture while retaining the regular Linux FEX launcher path.

#define main LegacyLinuxFexLauncherMain
#include "../linux-fex-launch.c"
#undef main

int main(int Argc, char** Argv) {
  if (setenv("RELRO_CASE_VALUE", "static-pie-check", 1) != 0) {
    FailWithErrorAndPark("set RELRO test environment", errno);
  }
  return LegacyLinuxFexLauncherMain(Argc, Argv);
}
