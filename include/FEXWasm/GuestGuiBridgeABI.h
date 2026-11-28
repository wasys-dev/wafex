// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Private x86-64 -> FEX-Wasm GUI/GPU bridge syscall numbers (high non-Linux range).
#define FEX_SYS_DISP_SURFACE_CREATE  0x5F4400ULL
#define FEX_SYS_DISP_SURFACE_DESTROY 0x5F4401ULL
#define FEX_SYS_DISP_SURFACE_PRESENT 0x5F4402ULL
#define FEX_SYS_DISP_POLL_EVENTS     0x5F4403ULL
#define FEX_SYS_GPU_CONTEXT_CREATE   0x5F4404ULL
#define FEX_SYS_GPU_CONTEXT_DESTROY  0x5F4405ULL
#define FEX_SYS_GPU_SUBMIT           0x5F4406ULL

#ifdef __cplusplus
}
#endif
