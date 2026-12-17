// SPDX-License-Identifier: MIT
/*
$info$
tags: protosubset|fextl
desc: See fextl/vector.h merge note.
$end_info$
*/
#pragma once
#include <utility>

namespace fextl {
template<class T1, class T2>
using pair = std::pair<T1, T2>;
}
