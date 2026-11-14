// SPDX-License-Identifier: MIT
/*
$info$
tags: protosubset|fextl
desc: See fextl/vector.h merge note.
$end_info$
*/
#pragma once
#include <map>
#include <unordered_map>

namespace fextl {
template<class Key, class T>
using map = std::map<Key, T>;
template<class Key, class T>
using unordered_map = std::unordered_map<Key, T>;
}
