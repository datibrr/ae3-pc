#pragma once
#if defined(_M_X64) && !defined(_M_X86)
#define _M_X86 1
#endif
#if defined(_MSC_VER) && !defined(__SSE4_1__) && !defined(__AVX__)
#define __SSE4_1__ 1
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include "common/Pcsx2Defs.h"
#include "common/Assertions.h"
using uint = unsigned int;
