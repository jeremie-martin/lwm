#pragma once
#include "types.hpp"
#include <span>

namespace lwm {
// The monitor rectangle less the deepest root-relative reservation on each edge.
// Oversized reservations consume the extent without shifting the origin.
Geometry working_area(Geometry monitor, Geometry root, std::span<DockStrut const> docks);
} // namespace lwm
