#include "state.hpp"
#include "floating.hpp"
#include <algorithm>
#include <cassert>
#include <inplace_vector>

namespace lwm {

// Current workspace first, then sticky tiles in workspace order.
template <typename Eligible>
std::vector<xcb_window_t> State::workspace_tiles(size_t monitor, size_t workspace, Eligible eligible) const
{
    auto const& workspaces = monitors_[monitor].workspaces;
    std::vector<xcb_window_t> windows;
    windows.reserve(workspaces[workspace].windows.size());
    for (auto id : workspaces[workspace].windows)
        if (eligible(require(id)))
            windows.push_back(id);
    for (auto const& other : workspaces)
        if (&other != &workspaces[workspace])
            for (auto id : other.windows)
                if (auto const& client = require(id); client.sticky && eligible(client))
                    windows.push_back(id);
    return windows;
}

std::vector<xcb_window_t> State::View::tiles() const
{
    return state.workspace_tiles(
        monitor,
        state.monitors_[monitor].current_workspace,
        [&](Client const& client) { return !client.fullscreen() && visible(client); }
    );
}

Arrangement State::arrange(size_t count, Monitor const& monitor, Workspace const& workspace) const
{
    return lwm::arrange(
        count, working_area(monitor), workspace, config_.appearance.padding, config_.layout.default_ratio
    );
}

Arrangement State::arrangement(size_t monitor) const
{
    return arrange(view(monitor).tiles().size(), monitors_[monitor], monitors_[monitor].current());
}

std::vector<State::Projected> State::project() const
{
    std::vector<Projected> result;
    result.reserve(clients_.size());
    std::vector<View> views;
    for (size_t m = 0; m < monitors_.size(); ++m)
    {
        auto const& monitor = monitors_[m];
        auto windows = views.emplace_back(view(m)).tiles();
        auto slots = arrange(windows.size(), monitor, monitor.current()).slots;
        for (size_t i = 0; i < windows.size(); ++i)
        {
            auto const& client = require(windows[i]);
            result.push_back({ &client, presentation(client, drag_preview(client).value_or(slots[i])) });
        }
    }
    for (auto const& client : clients_ | std::views::values)
    {
        if (!views[client.monitor].visible(client))
            result.push_back({ &client, std::nullopt });
        else if (client.fullscreen() || floating_mode(client))
            result.push_back({ &client, presentation(client) });
    }
    std::ranges::sort(result, { }, [](auto const& projected) { return projected.client->order; });
    return result;
}

State::Presentation State::presentation(Client const& client) const { return presentation(client, frame(client)); }

State::Presentation State::presentation(Client const& client, Geometry frame) const
{
    auto border = client.fullscreen() ? 0 : this->border(client, frame);
    return { inset(frame, border), border };
}

uint32_t State::border(Client const& client, Geometry frame) const
{
    return client.borderless ? 0 : std::min(config_.appearance.border_width, (std::min(frame.width, frame.height) - 1U) / 2);
}

// Position-only and unchanged size requests preserve the frame. New window
// sizes use the configured border; omitted sizes retain the current X extent.
Geometry State::resize_frame(Client const& client, Geometry frame, std::optional<uint16_t> width, std::optional<uint16_t> height) const
{
    auto window = inset(frame, border(client, frame));
    if (width.value_or(window.width) == window.width && height.value_or(window.height) == window.height)
        return frame;
    window.width = width.value_or(window.width);
    window.height = height.value_or(window.height);
    return outset(window, border(client));
}

uint32_t State::border_color(Client const& client) const
{
    if (client.id == active_window_)
        return config_.appearance.border_color;
    return client.urgency.active() ? config_.appearance.urgent_border_color : 0;
}

Geometry State::normal_geometry(Client const& client) const
{
    if (auto const* floating = floating_mode(client))
        return floating->geometry;
    auto const& monitor = monitors_[client.monitor];
    auto workspace = client.sticky ? monitor.current_workspace : client.workspace;
    // A hidden tile takes the slot it would occupy without fullscreen occlusion.
    auto candidates = view(client.monitor);
    auto windows = !client.fullscreen() && candidates.visible(client)
        ? candidates.tiles()
        : workspace_tiles(
              client.monitor,
              workspace,
              [&](Client const& tile) { return !dismissed(tile) || tile.id == client.id; }
          );
    auto position = std::ranges::find(windows, client.id);
    assert(position != windows.end());
    auto slots = arrange(windows.size(), monitor, monitor.workspaces[workspace]).slots;
    return slots[static_cast<size_t>(position - windows.begin())];
}

// _NET_WM_FULLSCREEN_MONITORS spans the bounds of its existing edge heads.
Geometry State::fullscreen_geometry(Client const& client) const
{
    std::inplace_vector<Geometry, 4> edges;
    if (auto const& spec = client.fullscreen_monitors)
        for (auto index : *spec)
            if (index < topology_.outputs.size())
                edges.push_back(topology_.outputs[index].geometry);
    return bounds(edges).value_or(monitors_[client.monitor].geometry);
}

Geometry State::frame(Client const& client) const
{
    if (auto preview = drag_preview(client))
        return *preview;
    if (client.fullscreen())
        return fullscreen_geometry(client);
    if (auto const* floating = floating_mode(client))
        return floating::presentation_geometry(
            floating->geometry, working_area(monitors_[client.monitor]), floating->maximized_horz, floating->maximized_vert
        );
    return normal_geometry(client);
}

void State::request_geometry(xcb_window_t id, Geometry rectangle)
{
    geometry(id, rectangle);
    auto const& client = require(id);
    if (auto const* floating = floating_mode(client))
        if (auto monitor = monitor_at(monitors_, floating->geometry); monitor && *monitor != client.monitor)
            relocate(id, *monitor, monitors_[*monitor].current_workspace).value();
}

} // namespace lwm
