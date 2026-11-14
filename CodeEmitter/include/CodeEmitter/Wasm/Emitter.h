// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Unambiguous include entry for the private WebAssembly CodeEmitter.
$end_info$
*/

#pragma once

// Resolve relative to this file so FEX's existing CodeEmitter/Emitter.h
// (the AArch64 emitter) can never be selected by include-path order.
#include "../Emitter.h"
