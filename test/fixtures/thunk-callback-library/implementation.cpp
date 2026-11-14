// SPDX-License-Identifier: MIT
#include "api.h"

extern "C" int ApplyCallback(CallbackFunction Callback, int Left, int Right) {
  const int CallbackResult = Callback(Left, Right);
  return CallbackResult * 3 + Left - (Right * 2);
}
