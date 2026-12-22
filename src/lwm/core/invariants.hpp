#pragma once

#include "command.hpp"
#include "log.hpp"
#include "state.hpp"
#include <cstdlib>
#include <optional>
#include <unordered_set>

namespace lwm::invariants {

struct Violation
{
    char const* message;
    xcb_window_t window = XCB_NONE;
};

// Persistent ownership is checked before external observations can filter or
// normalize it. Runtime checks use this same graph, then add live-only facts.
// Reports the first violation; later checks tolerate what earlier ones reject.
inline std::optional<Violation> validate(restart::Snapshot const& graph, uint64_t rank_limit = UINT64_MAX)
{
    std::optional<Violation> violation;
    auto check = [&](bool valid, char const* message, xcb_window_t window = XCB_NONE)
    {
        if (!valid && !violation)
            violation = Violation{ message, window };
    };
    auto valid_geometry = [](Geometry rectangle) { return rectangle.width && rectangle.height; };
    std::unordered_set<std::string> outputs;
    for (auto const& monitor : graph.monitors)
    {
        auto count = monitor.workspaces.size();
        check(
            !monitor.name.empty() && valid_geometry(monitor.geometry) && outputs.insert(monitor.name).second
                && monitor.current_workspace < count && monitor.previous_workspace < count,
            "Monitor geometry, identity or workspace selection is invalid"
        );
        for (auto const& workspace : monitor.workspaces)
            for (double ratio : workspace.split_ratios | std::views::values)
                check(ratio > 0 && ratio < 1, "Workspace ratio is invalid");
    }
    check(graph.focused_monitor < std::max<size_t>(1, graph.monitors.size()), "Focused monitor is invalid");
    std::unordered_set<xcb_window_t> registered;
    std::unordered_set<uint64_t> ranks, recencies, claims;
    auto check_registration = [&](auto const& window)
    {
        check(
            window.id != XCB_NONE && registered.insert(window.id).second && window.order < rank_limit
                && ranks.insert(window.order).second,
            "Window identity or registration rank is invalid or duplicated",
            window.id
        );
    };
    for (auto const& fixture : graph.fixtures)
    {
        check_registration(fixture);
        check(
            fixture.role == WindowRole::Dock || fixture.role == WindowRole::Desktop,
            "Fixture role is invalid",
            fixture.id
        );
    }
    // Zero ranks mean never focused and not fullscreen.
    auto valid_rank = [&](uint64_t rank, auto& seen)
    { return !rank || (rank < rank_limit && seen.insert(rank).second); };
    std::unordered_map<xcb_window_t, ClientIntent const*> clients;
    for (auto const& client : graph.clients)
    {
        check_registration(client);
        check(
            client.monitor < graph.monitors.size()
                && client.workspace < graph.monitors[client.monitor].workspaces.size(),
            "Client has invalid monitor or workspace placement",
            client.id
        );
        check(valid_rank(client.mru_order, recencies), "Client focus recency is invalid or duplicated", client.id);
        check(
            valid_rank(client.fullscreen_claim, claims),
            "Client fullscreen claim is invalid or duplicated",
            client.id
        );
        auto const* floating = std::get_if<FloatingMode>(&client.mode);
        auto frame = floating ? floating->geometry : std::get<TiledMode>(client.mode).floating;
        check(!frame || valid_geometry(*frame), "Client frame has an empty extent", client.id);
        check(
            !floating || !floating->tile_slot || !floating->tile_slot->output.empty(),
            "Tile return slot has no output identity",
            client.id
        );
        clients.emplace(client.id, &client);
    }
    std::unordered_set<xcb_window_t> tiled;
    for (auto const& [m, monitor] : graph.monitors | std::views::enumerate)
        for (auto const& [w, workspace] : monitor.workspaces | std::views::enumerate)
        {
            for (auto id : workspace.windows)
            {
                auto it = clients.find(id);
                check(
                    it != clients.end() && std::cmp_equal(it->second->monitor, m)
                        && std::cmp_equal(it->second->workspace, w)
                        && std::holds_alternative<TiledMode>(it->second->mode) && tiled.insert(id).second,
                    "Tiled membership is missing, duplicated or misplaced",
                    id
                );
            }
            auto preferred = clients.find(workspace.preferred_tile);
            check(
                workspace.preferred_tile == XCB_NONE
                    || (workspace.find_window(workspace.preferred_tile) != workspace.windows.end()
                        && preferred != clients.end() && !preferred->second->iconic),
                "Workspace tile preference is absent from tiled membership or iconic",
                workspace.preferred_tile
            );
        }
    std::unordered_set<xcb_window_t> claimed;
    std::unordered_set<std::string> names;
    auto check_claim = [&](xcb_window_t id)
    { check(clients.contains(id) && claimed.insert(id).second, "Scratchpad ownership is missing or duplicated", id); };
    for (auto const& slot : graph.named_scratchpads)
    {
        check(
            command::valid_scratchpad_name(slot.name) && names.insert(slot.name).second,
            "Named scratchpad identity is unaddressable or duplicated"
        );
        if (slot.window)
            check_claim(*slot.window);
    }
    for (auto id : graph.pool) check_claim(id);
    for (auto const& client : graph.clients)
    {
        check(
            !std::holds_alternative<TiledMode>(client.mode) || tiled.contains(client.id),
            "Tiled client is absent from workspace membership",
            client.id
        );
        check(!client.iconic || claimed.contains(client.id), "Iconic client has no scratchpad owner", client.id);
    }
    check(graph.active == XCB_NONE || clients.contains(graph.active), "Active window is unmanaged", graph.active);
    return violation;
}

inline std::optional<Violation> validate(State const& state)
{
    if (auto violation = validate(state.snapshot()))
        return violation;
    for (auto const& monitor : state.monitors())
        for (auto const& workspace : monitor.workspaces)
            for (double ratio : workspace.split_ratios | std::views::values)
                if (!state.config().layout.accepts_ratio(ratio))
                    return Violation{ "Workspace ratio exceeds configured bounds" };
    for (auto const& [id, client] : state.clients())
    {
        if (id != client.id || client.order >= state.next_order() || client.mru_order >= state.next_recency()
            || client.fullscreen_claim >= state.next_claim())
            return Violation{ "Client registry identity is inconsistent or a rank exceeds its bound", id };
        if (client.fullscreen() && (client.maximized_horz || client.maximized_vert))
            return Violation{ "Fullscreen client is maximized", id };
    }
    for (auto const& [id, fixture] : state.fixtures())
        if (id != fixture.id || fixture.order >= state.next_order())
            return Violation{ "Fixture registry identity or order is inconsistent", id };
    if (auto const* active = state.find(state.active_window()); active && !state.focusable(*active))
        return Violation{ "Active window cannot hold focus", active->id };
    return std::nullopt;
}

} // namespace lwm::invariants

#ifdef NDEBUG
#    define LWM_ASSERT_INVARIANTS(state) ((void)0)
#else
#    define LWM_ASSERT_INVARIANTS(state)                                                                 \
        do                                                                                               \
        {                                                                                                \
            if (auto violation = lwm::invariants::validate(state))                                       \
            {                                                                                            \
                LWM_LOG_ERROR("INVARIANT VIOLATION: {} ({:#x})", violation->message, violation->window); \
                std::abort();                                                                            \
            }                                                                                            \
        } while (0)
#endif
