// SPDX-License-Identifier: MIT
#include "FEXWasm/DisplayBridgeABI.h"

#include <cassert>
#include <cstdint>

int main() {
  static_assert(sizeof(FEXDispPresentRect) == 24);
  static_assert(sizeof(FexDispEvent) == 32);
  static_assert(sizeof(FexDispEventRing) == 16 + FEX_DISP_EVENT_RING_CAPACITY * 32);

  FexDispEventRing Ring {};
  fex_disp_event_ring_init(&Ring, 4);
  assert(Ring.capacity == 4);
  assert(fex_disp_event_ring_available(&Ring) == 0);

  FexDispEvent Out {};
  assert(fex_disp_event_ring_pop(&Ring, &Out) == 0);

  for (uint32_t i = 0; i < 4; ++i) {
    FexDispEvent Ev {};
    Ev.type = FEX_DISP_EVENT_KEY_DOWN;
    Ev.timestamp_ms = 1000u + i;
    Ev.key_or_button = static_cast<int32_t>(65 + i);
    Ev.modifiers = FEX_DISP_MOD_SHIFT;
    Ev.x = static_cast<int32_t>(i * 10);
    Ev.y = static_cast<int32_t>(i * 20);
    assert(fex_disp_event_ring_push(&Ring, &Ev) == 1);
  }
  assert(fex_disp_event_ring_available(&Ring) == 4);

  FexDispEvent OverflowEv {};
  OverflowEv.type = FEX_DISP_EVENT_KEY_UP;
  assert(fex_disp_event_ring_push(&Ring, &OverflowEv) == 0);

  assert(fex_disp_event_ring_pop(&Ring, &Out) == 1);
  assert(Out.type == FEX_DISP_EVENT_KEY_DOWN);
  assert(Out.key_or_button == 65);
  assert(Out.timestamp_ms == 1000u);

  assert(fex_disp_event_ring_pop(&Ring, &Out) == 1);
  assert(Out.key_or_button == 66);
  assert(fex_disp_event_ring_available(&Ring) == 2);

  for (uint32_t i = 4; i < 6; ++i) {
    FexDispEvent Ev {};
    Ev.type = FEX_DISP_EVENT_MOUSE_MOTION;
    Ev.x = static_cast<int32_t>(i);
    Ev.y = static_cast<int32_t>(i * 2);
    Ev.key_or_button = static_cast<int32_t>(i);
    assert(fex_disp_event_ring_push(&Ring, &Ev) == 1);
  }
  assert(fex_disp_event_ring_available(&Ring) == 4);

  for (uint32_t i = 2; i < 6; ++i) {
    assert(fex_disp_event_ring_pop(&Ring, &Out) == 1);
    assert(Out.key_or_button == static_cast<int32_t>(i < 4 ? 65 + i : i));
  }
  assert(fex_disp_event_ring_available(&Ring) == 0);
  assert(fex_disp_event_ring_pop(&Ring, &Out) == 0);

  return 0;
}
