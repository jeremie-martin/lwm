#include "layout.hpp"
#include <algorithm>
#include <cmath>

namespace lwm {

// Split indices follow successive cuts: master/stack, then each stack slot.
// Padding surrounds the frames and separates neighbours.
Arrangement arrange(size_t count, Geometry area, Workspace const& workspace, uint32_t padding, double default_ratio)
{
    auto gap = static_cast<int32_t>(padding);
    area = { geometry_coordinate(area.x + gap),
             geometry_coordinate(area.y + gap),
             geometry_extent(area.width - 2 * int64_t{ gap }),
             geometry_extent(area.height - 2 * int64_t{ gap }) };
    if (count == 0 || workspace.layout_strategy == LayoutStrategy::Monocle)
        return { std::vector(count, area), { } };
    Arrangement result;
    result.slots.reserve(count);
    result.splits.reserve(count - 1);
    for (uint32_t i = 0; i + 1 < count; ++i)
    {
        bool horizontal = i == 0;
        double ratio = workspace.ratio(i, horizontal ? default_ratio : 1.0 / static_cast<double>(count - i));
        auto& origin = horizontal ? area.x : area.y;
        auto& extent = horizontal ? area.width : area.height;
        int32_t cross = horizontal ? area.y : area.x;
        int32_t available = std::max(0, extent - gap);
        auto first = static_cast<int32_t>(std::floor(available * ratio));
        result.splits.push_back(
            { i, ratio, available, origin + first + gap / 2, cross, cross + (horizontal ? area.height : area.width) }
        );
        auto& slot = result.slots.emplace_back(area);
        (horizontal ? slot.width : slot.height) = geometry_extent(first);
        origin = geometry_coordinate(origin + first + gap);
        extent = geometry_extent(available - first);
    }
    result.slots.push_back(area);
    return result;
}

size_t Arrangement::slot_at(int16_t x, int16_t y) const
{
    auto distance = [&](Geometry slot)
    {
        int64_t dx = std::max({ slot.x - x, x - (slot.x + slot.width), 0 });
        int64_t dy = std::max({ slot.y - y, y - (slot.y + slot.height), 0 });
        return dx * dx + dy * dy;
    };
    return static_cast<size_t>(std::ranges::min_element(slots, { }, distance) - slots.begin());
}

std::optional<Split> Arrangement::split_at(int16_t x, int16_t y, int32_t reach) const
{
    std::optional<Split> best;
    for (auto const& split : splits)
    {
        int32_t distance = std::abs((split.horizontal() ? x : y) - split.position);
        int32_t cross = split.horizontal() ? y : x;
        if (cross >= split.cross_min && cross <= split.cross_max && distance <= reach)
        {
            best = split;
            reach = distance - 1;
        }
    }
    return best;
}

} // namespace lwm
