#pragma once

// Builds domain states through State's own operations, so unit tests start
// from states the WM can actually reach.

#include "lwm/core/state.hpp"
#include <algorithm>
#include <stdexcept>
#include <string>

namespace lwm::test {

inline Monitor monitor(std::string name, int16_t x = 0, size_t workspaces = 3)
{
    Monitor monitor;
    monitor.name = std::move(name);
    monitor.geometry.x = x;
    monitor.geometry.width = 1000;
    monitor.geometry.height = 800;
    monitor.workspaces.assign(workspaces, Workspace{ });
    return monitor;
}

// Installs a configuration edited from the current one through State's own reload path.
template <typename Edit> void configure(State& state, Edit edit)
{
    auto config = state.config();
    edit(config);
    state.configure(std::move(config));
}

inline Topology::Output output(std::string name, int16_t x = 0)
{
    return { std::move(name), { x, 0, 1000, 800 } };
}

// The screen spans every output from the root origin, as RandR reports it.
inline void outputs(State& state, std::vector<Topology::Output> outputs)
{
    Geometry screen;
    for (auto const& output : outputs)
    {
        screen.width = std::max<uint16_t>(screen.width, geometry_extent(output.geometry.x + output.geometry.width));
        screen.height = std::max<uint16_t>(screen.height, geometry_extent(output.geometry.y + output.geometry.height));
    }
    state.replace_topology({ std::move(outputs), screen });
}

// Numeric workspace names, as many as the workspace count.
inline std::vector<std::string> names(size_t count)
{
    std::vector<std::string> result;
    for (size_t i = 1; i <= count; ++i) result.push_back(std::to_string(i));
    return result;
}

inline State state(size_t monitors = 1, size_t workspaces = 3)
{
    State state;
    configure(state, [&](Config& config) { config.workspaces = names(workspaces); });
    std::vector<Topology::Output> discovered;
    for (size_t i = 0; i < monitors; ++i) discovered.push_back(output("M" + std::to_string(i), static_cast<int16_t>(i * 1000)));
    outputs(state, std::move(discovered));
    return state;
}

inline void focus(State& state, xcb_window_t id)
{
    state.focus(id);
    state.settle();
}

// Hiding is reachable only through scratchpad ownership, including fullscreen
// clients.
inline void iconic(State& state, xcb_window_t id, bool enabled)
{
    if (enabled && !state.is_scratchpad(id))
        state.stash(id);
    state.iconic(id, enabled);
}

// A pooled window that is showing.
inline void pool(State& state, xcb_window_t id)
{
    if (state.is_scratchpad(id))
        return;
    state.stash(id);
    state.iconic(id, false);
}
inline bool pooled(State const& state, xcb_window_t id) { return std::ranges::contains(state.scratchpad_pool(), id); }

// The window a scratchpad name holds, if any, and whether it waits for a launch.
inline xcb_window_t claimed(State const& state, std::string_view name)
{
    auto it = state.scratchpads().find(name);
    return it == state.scratchpads().end() ? xcb_window_t{ XCB_NONE } : it->second.window;
}
inline bool waiting(State const& state, std::string_view name)
{
    return state.scratchpads().contains(name) && claimed(state, name) == XCB_NONE;
}

// One changed application property, as its notification delivers it.
template <typename Edit> void describe(State& state, xcb_window_t id, Edit edit)
{
    WindowProperties properties = state.require(id);
    edit(properties);
    state.describe(id, std::move(properties));
}
inline void title(State& state, xcb_window_t id, std::string value)
{
    describe(state, id, [&](auto& properties) { properties.name = std::move(value); });
}
inline void window_class(State& state, xcb_window_t id, std::string instance, std::string name)
{
    describe(state, id, [&](auto& p) { p.wm_class_name = std::move(instance), p.wm_class = std::move(name); });
}
inline void window_type(State& state, xcb_window_t id, WindowType type)
{
    describe(state, id, [&](auto& properties) { properties.type = type; });
}
inline void transient(State& state, xcb_window_t id, xcb_window_t parent)
{
    describe(state, id, [&](auto& properties) { properties.transient_for = parent; });
}
inline void focus_hints(State& state, xcb_window_t id, bool input, bool take_focus)
{
    describe(state, id, [&](auto& p) { p.accepts_input = input, p.supports_take_focus = take_focus; });
}

// Holds a window as a mouse binding would, at a point, by some edges or none to move it.
inline void hold(State& state, xcb_window_t id, int16_t x, int16_t y, floating::ResizeEdge edges = floating::ResizeEdge::None)
{
    state.begin_drag({ State::WindowDrag{ id, edges, state.frame(state.require(id)) }, x, y, 1 });
}

// Application observations for restart tests carry no private WM intent.
inline WindowObservation observe(Client const& client, std::optional<uint32_t> desktop = std::nullopt)
{
    WindowObservation window{
        .id = client.id,
        .properties = client,
        .desktop = desktop,
        .urgent = client.urgency.app,
        .fullscreen_monitors = client.fullscreen_monitors,
    };
    window.states.set(WindowState::Fullscreen, client.fullscreen());
    window.states.set(WindowState::Hidden, client.iconic);
    window.states.set(WindowState::Sticky, client.sticky);
    auto const* floating = floating_mode(client);
    window.states.set(WindowState::MaximizedHorz, floating && floating->maximized_horz);
    window.states.set(WindowState::MaximizedVert, floating && floating->maximized_vert);
    window.states.set(WindowState::Modal, client.modal);
    return window;
}

struct ClientSpec
{
    size_t monitor = 0;
    size_t workspace = 0;
    bool floating = false;
    Geometry geometry{ 10, 10, 200, 100 };
};

inline Client const& add(State& state, xcb_window_t id, ClientSpec spec = { })
{
    Client client;
    client.id = id;
    client.monitor = spec.monitor;
    client.workspace = spec.workspace;
    client.order = state.next_order();
    client.mru_order = state.next_recency();
    if (spec.floating)
        client.mode = FloatingMode{ spec.geometry };
    else
        client.mode = TiledMode{ };
    state.insert(std::move(client));
    return state.require(id);
}

inline Client const& add_floating(State& state, xcb_window_t id, size_t monitor = 0, size_t workspace = 0)
{
    return add(state, id, { .monitor = monitor, .workspace = workspace, .floating = true });
}

} // namespace lwm::test
