#include "lwm/core/floating.hpp"
#include <algorithm>

namespace lwm::floating {

Geometry drag_geometry(Geometry start, int32_t dx, int32_t dy, ResizeEdge edges)
{
    if (edges == ResizeEdge::None)
        return { geometry_coordinate(int64_t{ start.x } + dx),
                 geometry_coordinate(int64_t{ start.y } + dy),
                 start.width,
                 start.height };
    auto has = [edges](ResizeEdge edge) { return (static_cast<uint8_t>(edges) & static_cast<uint8_t>(edge)) != 0; };
    auto resize_axis = [](int16_t& origin, uint16_t& extent, int64_t delta, bool leading, bool trailing)
    {
        if (leading)
        {
            int64_t far_edge = int64_t{ origin } + extent;
            // Bound the moving edge by both wire ranges and the fixed opposite edge.
            int64_t lower = std::max<int64_t>(-32768, far_edge - 65535);
            int64_t upper = std::min<int64_t>(32767, far_edge - 1);
            origin = static_cast<int16_t>(std::clamp(origin + delta, lower, upper));
            extent = static_cast<uint16_t>(far_edge - origin);
        }
        else if (trailing)
            extent = geometry_extent(extent + delta);
    };
    resize_axis(start.x, start.width, dx, has(ResizeEdge::Left), has(ResizeEdge::Right));
    resize_axis(start.y, start.height, dy, has(ResizeEdge::Top), has(ResizeEdge::Bottom));
    return start;
}

Geometry clamp_to_area(Geometry area, Geometry geometry)
{
    auto fit = [](int32_t target, int32_t start, int32_t room)
    { return geometry_coordinate(std::clamp(target, start, start + std::max(room, 0))); };
    geometry.x = fit(geometry.x, area.x, area.width - geometry.width);
    geometry.y = fit(geometry.y, area.y, area.height - geometry.height);
    return geometry;
}

Geometry place_floating(Geometry area, uint16_t width, uint16_t height, std::optional<Geometry> parent)
{
    auto const& anchor = parent ? *parent : area;
    auto x = geometry_coordinate(anchor.x + (anchor.width - width) / 2);
    auto y = geometry_coordinate(anchor.y + (anchor.height - height) / 2);
    return clamp_to_area(area, { x, y, width, height });
}

Geometry presentation_geometry(Geometry normal, Geometry area, bool horizontal, bool vertical)
{
    return { horizontal ? area.x : normal.x,
             vertical ? area.y : normal.y,
             horizontal ? area.width : normal.width,
             vertical ? area.height : normal.height };
}

Geometry recover_to_area(Geometry area, Geometry geometry)
{
    auto overlaps = [](int32_t start, int32_t extent, int32_t area_start, int32_t area_extent)
    { return start < area_start + area_extent && area_start < start + extent; };
    if (overlaps(geometry.x, geometry.width, area.x, area.width)
        && overlaps(geometry.y, geometry.height, area.y, area.height))
        return geometry;
    return place_floating(area, geometry.width, geometry.height, std::nullopt);
}

Geometry translate_to_area(Geometry geometry, Geometry source_area, Geometry target_area)
{
    geometry.x = geometry_coordinate(target_area.x + geometry.x - source_area.x);
    geometry.y = geometry_coordinate(target_area.y + geometry.y - source_area.y);
    return clamp_to_area(target_area, geometry);
}

} // namespace lwm::floating
