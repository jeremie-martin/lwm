#pragma once

#include "lwm/core/types.hpp"
#include <optional>
#include <vector>

namespace lwm {

// The gap one cut leaves between a slot and the windows after it. Split 0 divides
// master and stack; split i > 0 divides stack slot i from the remaining slots. An
// index keeps its identity when the window count changes.
struct Split
{
    uint32_t index;
    double ratio;
    int32_t extent;   ///< Pixels the ratio divides
    int32_t position; ///< Centre of the gap along the divided axis
    int32_t cross_min, cross_max;

    bool horizontal() const { return index == 0; }
};

// One subdivision of the workarea into frames separated by padding, shared by
// arranging, dropping and resizing. Monocle slots coincide and have no splits.
struct Arrangement
{
    std::vector<Geometry> slots;
    std::vector<Split> splits;

    // The slot containing or closest to a point; the first when several are.
    size_t slot_at(int16_t x, int16_t y) const;
    // The closest split within `reach` pixels, if any.
    std::optional<Split> split_at(int16_t x, int16_t y, int32_t reach) const;
};

Arrangement
arrange(size_t count, Geometry area, Workspace const& workspace, uint32_t padding = 0, double default_ratio = 0.5);

} // namespace lwm
