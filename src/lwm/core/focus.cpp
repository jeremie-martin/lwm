#include "lwm/core/focus.hpp"
#include <algorithm>
#include <tuple>

namespace lwm::focus {

namespace {

bool newer(Client const& a, Client const& b)
{
    return std::tie(a.mru_order, a.order, a.id) > std::tie(b.mru_order, b.order, b.id);
}

// Resolve fullscreen ancestry once per selection.
auto eligible_on(State const& state, size_t monitor, State::FullscreenVisibility const& fullscreen)
{
    return [&, monitor](Client const& client) { return client.monitor == monitor && state.focusable(client, fullscreen); };
}

}

xcb_window_t tile(State const& state, size_t monitor, State::FullscreenVisibility const& fullscreen)
{
    auto const& monitors = state.monitors();
    if (monitor >= monitors.size())
        return XCB_NONE;
    auto eligible = eligible_on(state, monitor, fullscreen);
    auto const& current = monitors[monitor].current();
    if (current.preferred_tile != XCB_NONE && eligible(state.require(current.preferred_tile)))
        return current.preferred_tile;
    Client const* best = nullptr;
    for (auto id : current.windows | std::views::reverse)
    {
        auto const& client = state.require(id);
        if (eligible(client) && (!best || client.mru_order > best->mru_order))
            best = &client;
    }
    return best ? best->id : XCB_NONE;
}

xcb_window_t fallback(State const& state, size_t monitor, State::FullscreenVisibility const& fullscreen)
{
    auto const& monitors = state.monitors();
    if (monitor >= monitors.size())
        return XCB_NONE;
    auto eligible = eligible_on(state, monitor, fullscreen);
    if (auto window = tile(state, monitor, fullscreen); window != XCB_NONE)
        return window;
    // Sticky tiles use reverse workspace order, then reverse membership order.
    for (auto const& workspace : monitors[monitor].workspaces | std::views::reverse)
        if (&workspace != &monitors[monitor].current())
            for (auto id : workspace.windows | std::views::reverse)
                if (eligible(state.require(id)))
                    return id;
    Client const* best = nullptr;
    for (auto const& [id, client] : state.clients())
        if (!client.tiled() && eligible(client) && (!best || newer(client, *best)))
            best = &client;
    return best ? best->id : XCB_NONE;
}

std::vector<xcb_window_t> recent_order(State const& state)
{
    std::vector<Client const*> clients;
    clients.reserve(state.clients().size());
    for (auto const& [id, client] : state.clients()) clients.push_back(&client);
    std::ranges::sort(clients, [](auto const* a, auto const* b) { return newer(*a, *b); });
    return std::ranges::to<std::vector>(clients | std::views::transform(&Client::id));
}

xcb_window_t
cycle_target(std::span<xcb_window_t const> order, State const& state, size_t monitor, xcb_window_t current, bool forward)
{
    if (order.empty() || monitor >= state.monitors().size())
        return XCB_NONE;
    auto fullscreen = state.fullscreen_visibility();
    auto eligible = eligible_on(state, monitor, fullscreen);
    auto it = std::ranges::find(order, current);
    size_t index = it == order.end() ? (forward ? order.size() - 1 : 0) : static_cast<size_t>(it - order.begin());
    for (size_t visited = 0; visited < order.size(); ++visited)
    {
        index = forward ? (index + 1) % order.size() : (index + order.size() - 1) % order.size();
        if (auto const* client = state.find(order[index]); client && eligible(*client))
            return client->id;
    }
    return XCB_NONE;
}

} // namespace lwm::focus
