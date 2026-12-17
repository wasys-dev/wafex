// SPDX-License-Identifier: MIT
/*
$info$
tags: protosubset|fextl
desc: See fextl/vector.h merge note.
$end_info$
*/
#pragma once
#include <memory>

namespace fextl {
template<class T>
using unique_ptr = std::unique_ptr<T>;
template<class T>
using shared_ptr = std::shared_ptr<T>;
using std::make_unique;
using std::make_shared;
}
