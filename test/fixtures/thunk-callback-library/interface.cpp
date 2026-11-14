// SPDX-License-Identifier: MIT
#include <common/GeneratorInterface.h>

#include "api.h"

template<auto>
struct fex_gen_config {};

template<>
struct fex_gen_config<ApplyCallback> {};
