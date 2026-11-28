// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "FEXWasm/DisplayBridgeABI.h"
#include "FEXWasm/GpuBridgeABI.h"
#include "FEXWasm/GuestGuiBridgeABI.h"

static inline long fex_syscall6(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
  long ret;
  register uint64_t r10 __asm__("r10") = a3;
  register uint64_t r8 __asm__("r8") = a4;
  register uint64_t r9 __asm__("r9") = a5;
  __asm__ volatile("syscall"
                   : "=a"(ret)
                   : "a"(nr), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory");
  return ret;
}

int main(void) {
  enum { W = 64, H = 64 };
  static uint32_t fb[W * H];
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      uint8_t r = (uint8_t)(x * 4);
      uint8_t g = (uint8_t)(y * 4);
      uint8_t b = 0x80u;
      uint8_t a = 0xFFu;
      // ABGR8888 ((a<<24)|(b<<16)|(g<<8)|r) -> [r, g, b, a] bytes in memory
      fb[y * W + x] = ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;
    }
  }

  long disp = fex_syscall6(FEX_SYS_DISP_SURFACE_CREATE, W, H, FEX_DISP_FORMAT_ABGR8888,
                           (uint64_t)(uintptr_t)fb, W * 4, 0);
  if (disp < 1) {
    printf("FAIL disp_create=%ld\n", disp);
    return 1;
  }

  long pres = fex_syscall6(FEX_SYS_DISP_SURFACE_PRESENT, (uint64_t)disp, 0, 0, W, H,
                           FEX_DISP_PRESENT_VSYNC | FEX_DISP_PRESENT_FULL);
  if (pres != 0) {
    printf("FAIL disp_present=%ld\n", pres);
    return 1;
  }

  static FexDispEventRing ev_ring;
  memset(&ev_ring, 0, sizeof(ev_ring));
  ev_ring.capacity = FEX_DISP_EVENT_RING_CAPACITY;
  long polled = fex_syscall6(FEX_SYS_DISP_POLL_EVENTS, (uint64_t)disp,
                             (uint64_t)(uintptr_t)&ev_ring, FEX_DISP_EVENT_RING_CAPACITY,
                             0, 0, 0);
  if (polled < 0) {
    printf("FAIL disp_poll=%ld\n", polled);
    return 1;
  }
  printf("GUI_SMOKE_DISP_OK handle=%ld present=%ld poll=%ld\n", disp, pres, polled);

  static uint8_t cmd_ring_buf[1024];
  static uint8_t staging_buf[1024];
  memset(cmd_ring_buf, 0, sizeof(cmd_ring_buf));
  FexGpuCmdRingHeader* hdr = (FexGpuCmdRingHeader*)cmd_ring_buf;
  hdr->magic = FEX_GPU_RING_MAGIC;
  hdr->version = FEX_GPU_ABI_VERSION;
  hdr->data_offset = sizeof(FexGpuCmdRingHeader);
  hdr->data_bytes = sizeof(cmd_ring_buf) - sizeof(FexGpuCmdRingHeader);

  long gpu = fex_syscall6(FEX_SYS_GPU_CONTEXT_CREATE, (uint64_t)disp,
                          (uint64_t)(uintptr_t)cmd_ring_buf, sizeof(cmd_ring_buf),
                          (uint64_t)(uintptr_t)staging_buf, sizeof(staging_buf), 0);
  if (gpu < 1) {
    printf("FAIL gpu_create=%ld\n", gpu);
    return 1;
  }

  uint32_t off = 0;
  uint8_t* data = cmd_ring_buf + hdr->data_offset;

  FexGpuCmdViewport vp = {{FEX_GPU_CMD_VIEWPORT, 0, sizeof(FexGpuCmdViewport)}, 0, 0, W, H};
  memcpy(data + off, &vp, sizeof(vp));
  off += sizeof(vp);

  FexGpuCmdClearColor cc = {{FEX_GPU_CMD_CLEAR_COLOR, 0, sizeof(FexGpuCmdClearColor)}, 0.1f, 0.2f, 0.3f, 1.0f};
  memcpy(data + off, &cc, sizeof(cc));
  off += sizeof(cc);

  FexGpuCmdClear cl = {{FEX_GPU_CMD_CLEAR, 0, sizeof(FexGpuCmdClear)}, 0x4000u, 0};
  memcpy(data + off, &cl, sizeof(cl));
  off += sizeof(cl);

  FexGpuCmdDrawArrays da = {{FEX_GPU_CMD_DRAW_ARRAYS, 0, sizeof(FexGpuCmdDrawArrays)}, 4u, 0, 3u, 0};
  memcpy(data + off, &da, sizeof(da));
  off += sizeof(da);

  FexGpuCmdSwapBuffers sb = {{FEX_GPU_CMD_SWAP_BUFFERS, 0, sizeof(FexGpuCmdSwapBuffers)}, (int32_t)disp, 1u};
  memcpy(data + off, &sb, sizeof(sb));
  off += sizeof(sb);

  long sub = fex_syscall6(FEX_SYS_GPU_SUBMIT, (uint64_t)gpu, off,
                          FEX_GPU_SUBMIT_PRESENT | FEX_GPU_SUBMIT_SYNC, 0, 0, 0);
  if (sub != 0) {
    printf("FAIL gpu_submit=%ld\n", sub);
    return 1;
  }
  printf("GUI_SMOKE_GPU_OK ctx=%ld submit=%ld seq=%u\n", gpu, sub, hdr->submit_seq);

  fex_syscall6(FEX_SYS_GPU_CONTEXT_DESTROY, (uint64_t)gpu, 0, 0, 0, 0, 0);
  fex_syscall6(FEX_SYS_DISP_SURFACE_DESTROY, (uint64_t)disp, 0, 0, 0, 0, 0);

  printf("::vm-test::pass\n");
  fflush(stdout);
  return 0;
}
