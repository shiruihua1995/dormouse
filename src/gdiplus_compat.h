#pragma once

#include <algorithm>

// Windows SDK 17763 uses unqualified min/max in GDI+ even with NOMINMAX.
namespace Gdiplus {
using std::min;
using std::max;
}

#include <gdiplus.h>
