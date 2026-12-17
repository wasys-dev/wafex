// SPDX-License-Identifier: MIT
/*
$info$
tags: protosubset|fextl
desc: Merge note: this header is a standalone-prototype alias of FEXCore's fextl.
When merging into FEX, delete the whole unittests/Shims/FEXCore/fextl directory of this
project and rely on FEX's own fextl headers -- include paths are identical.
$end_info$
*/
#pragma once
#include <vector>

namespace fextl {
template<class T>
using vector = std::vector<T>;
}
