// SPDX-License-Identifier: MIT
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*CallbackFunction)(int Left, int Right);

int ApplyCallback(CallbackFunction Callback, int Left, int Right);

#ifdef __cplusplus
}
#endif
