#include "workarea.hpp"
#include <algorithm>

namespace lwm {
namespace {

// Half-open extent on one axis, widened because CARDINAL reservations reach UINT32_MAX.
struct Extent
{
    int64_t start, end;
};

// Pixels a reservation takes from the near (or far) end of the monitor's axis.
int64_t inset(EdgeReservation edge, Extent root, Extent monitor, Extent cross, bool far)
{
    if (!edge.depth || edge.start > edge.end || cross.end <= edge.start || cross.start > edge.end
        || monitor.end <= root.start || monitor.start >= root.end)
        return 0;
    int64_t depth = std::min<int64_t>(edge.depth, root.end - root.start);
    int64_t amount = far ? monitor.end - (root.end - depth) : root.start + depth - monitor.start;
    return std::clamp<int64_t>(amount, 0, monitor.end - monitor.start);
}

} // namespace

Geometry working_area(Geometry monitor, Geometry root, std::span<DockStrut const> docks)
{
    auto horizontal = [](Geometry g) { return Extent{ g.x, int64_t{ g.x } + g.width }; };
    auto vertical = [](Geometry g) { return Extent{ g.y, int64_t{ g.y } + g.height }; };
    auto shrink = [&](auto near, auto far, auto axis, auto across, int16_t& origin, uint16_t& extent)
    {
        int64_t before = 0, after = 0;
        for (auto const& dock : docks)
        {
            before = std::max(before, inset(dock.*near, axis(root), axis(monitor), across(monitor), false));
            after = std::max(after, inset(dock.*far, axis(root), axis(monitor), across(monitor), true));
        }
        if (before + after < extent)
            origin = geometry_coordinate(origin + before);
        extent = geometry_extent(extent - before - after);
    };
    auto area = monitor;
    shrink(&DockStrut::left, &DockStrut::right, horizontal, vertical, area.x, area.width);
    shrink(&DockStrut::top, &DockStrut::bottom, vertical, horizontal, area.y, area.height);
    return area;
}

} // namespace lwm
