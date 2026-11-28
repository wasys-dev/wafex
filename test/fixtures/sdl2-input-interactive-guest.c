// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>

#include "SDL2ThinABI.h"

int main(void) {
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0) {
    fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }

  SDL_Window* win = SDL_CreateWindow("SDL2 Interactive Input", 0, 0, 128, 128, SDL_WINDOW_SHOWN);
  if (!win) {
    fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
    SDL_Quit();
    return 1;
  }

  SDL_Renderer* ren = SDL_CreateRenderer(win, -1, 0);
  if (!ren) {
    fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 1;
  }

  // Initial BLUE frame (#102080).
  SDL_SetRenderDrawColor(ren, 0x10, 0x20, 0x80, 0xFF);
  SDL_RenderClear(ren);
  SDL_RenderPresent(ren);

  printf("SDL2_READY_FOR_INPUT\n");
  fflush(stdout);

  int mouse_clicks = 0;
  int key_downs = 0;
  int mouse_x = 64;
  int mouse_y = 64;
  const uint32_t start_ms = SDL_GetTicks();

  while ((SDL_GetTicks() - start_ms) < 6000u) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev) == 1) {
      if (ev.type == SDL_MOUSEBUTTONDOWN) {
        mouse_clicks++;
        mouse_x = ev.button.x;
        mouse_y = ev.button.y;
      } else if (ev.type == SDL_KEYDOWN) {
        key_downs++;
      } else if (ev.type == SDL_QUIT) {
        break;
      }
    }
    if (mouse_clicks >= 1 && key_downs >= 1) {
      break;
    }
    SDL_Delay(10);
  }

  if (mouse_clicks < 1 || key_downs < 1) {
    fprintf(stderr, "Timed out waiting for input: mouse=%d key=%d\n", mouse_clicks, key_downs);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 1;
  }

  // Reactive GREEN (#20C840) background + GOLD (#FFD020) filled square near click coords.
  SDL_SetRenderDrawColor(ren, 0x20, 0xC8, 0x40, 0xFF);
  SDL_RenderClear(ren);
  int rx = mouse_x - 12;
  int ry = mouse_y - 12;
  if (rx < 0) rx = 0;
  if (ry < 0) ry = 0;
  if (rx > 128 - 24) rx = 128 - 24;
  if (ry > 128 - 24) ry = 128 - 24;
  SDL_Rect marker = {rx, ry, 24, 24};
  SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 24, 24);
  if (tex) {
    uint32_t gold[24 * 24];
    for (int i = 0; i < 24 * 24; ++i) {
      gold[i] = 0xFFFFD020u;
    }
    SDL_UpdateTexture(tex, NULL, gold, 24 * 4);
    SDL_RenderCopy(ren, tex, NULL, &marker);
    SDL_DestroyTexture(tex);
  }
  SDL_RenderPresent(ren);

  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
  SDL_Quit();

  printf("SDL2_INTERACTIVE_OK mouse=%d key=%d\n", mouse_clicks, key_downs);
  fflush(stdout);
  return 0;
}
