#include "layout.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace lwm {

namespace {
// Split indices follow successive cuts: master/stack, then each stack slot.
// Padding surrounds the frames and separates neighbours.
void visit_layout(Layout const& layout, size_t count, Geometry area, Workspace const& workspace, auto visit)
{
    int32_t gap = static_cast<int32_t>(layout.padding);
    area = { geometry_coordinate(area.x + gap),
             geometry_coordinate(area.y + gap),
             geometry_extent(area.width - 2 * int64_t{ gap }),
             geometry_extent(area.height - 2 * int64_t{ gap }) };
    for (size_t i = 0; i < count; ++i)
    {
        if (workspace.layout_strategy == LayoutStrategy::Monocle || i + 1 == count)
        {
            visit(i, area, nullptr);
            continue;
        }
        bool horizontal = i == 0;
        SplitAddress address{ static_cast<uint32_t>(i) };
        double fallback = horizontal ? layout.config.default_ratio : 1.0 / static_cast<double>(count - i);
        double ratio = workspace.ratio(address, fallback);
        auto& origin = horizontal ? area.x : area.y;
        auto& extent = horizontal ? area.width : area.height;
        int32_t cross = horizontal ? area.y : area.x;
        int32_t available = std::max(0, extent - gap);
        int32_t first = static_cast<int32_t>(std::floor(available * ratio));
        SplitHitResult split{ address,
                              horizontal ? SplitDirection::Horizontal : SplitDirection::Vertical,
                              ratio,
                              origin + first + gap / 2,
                              available,
                              cross,
                              cross + (horizontal ? area.height : area.width) };
        Geometry allocated = area;
        (horizontal ? allocated.width : allocated.height) = geometry_extent(first);
        origin = geometry_coordinate(origin + first + gap);
        extent = geometry_extent(available - first);
        visit(i, allocated, &split);
    }
}

} // namespace

std::vector<Geometry> Layout::arrange(size_t count, Geometry area, Workspace const& workspace) const
{
    std::vector<Geometry> slots(count);
    auto store = [&](size_t i, Geometry frame, SplitHitResult const*) { slots[i] = frame; };
    visit_layout(*this, count, area, workspace, store);
    return slots;
}

size_t Layout::drop_target_index(size_t count, Geometry area, Workspace const& workspace, int16_t x, int16_t y) const
{
    if (count == 0 || workspace.layout_strategy == LayoutStrategy::Monocle)
        return 0;
    size_t best = 0;
    int64_t distance = std::numeric_limits<int64_t>::max();
    auto consider = [&](size_t i, Geometry slot, SplitHitResult const*)
    {
        int64_t dx = std::max({ slot.x - x, x - (slot.x + slot.width), 0 });
        int64_t dy = std::max({ slot.y - y, y - (slot.y + slot.height), 0 });
        if (auto d = dx * dx + dy * dy; d < distance)
        {
            distance = d;
            best = i;
        }
    };
    visit_layout(*this, count, area, workspace, consider);
    return best;
}

std::optional<SplitHitResult>
Layout::hit_test(size_t count, Geometry area, Workspace const& workspace, int16_t x, int16_t y) const
{
    if (count < 2 || workspace.layout_strategy == LayoutStrategy::Monocle)
        return std::nullopt;
    std::optional<SplitHitResult> best;
    int32_t distance = static_cast<int32_t>(config.resize_grab_threshold) + 1;
    auto consider = [&](size_t, Geometry, SplitHitResult const* split)
    {
        if (!split)
            return;
        bool horizontal = split->direction == SplitDirection::Horizontal;
        int32_t cross = horizontal ? y : x;
        int32_t d = std::abs((horizontal ? x : y) - split->split_pixel_pos);
        if (cross >= split->cross_min && cross <= split->cross_max && d < distance)
        {
            distance = d;
            best = *split;
        }
    };
    visit_layout(*this, count, area, workspace, consider);
    return best;
}

} // namespace lwm
