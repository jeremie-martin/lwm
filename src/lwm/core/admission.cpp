// Admission turns observations into registered windows: it classifies roles,
// restores a predecessor's graph, and places newcomers. Metadata updates reuse
// the same classification defaults, rules and pending scratchpad claims.

#include "classification.hpp"
#include "floating.hpp"
#include "log.hpp"
#include "state.hpp"
#include <algorithm>
#include <cassert>

namespace lwm {

// Established identity wins: a predecessor's fixtures keep their role and its
// clients stay clients. Only newcomers choose a role from current metadata.
WindowRole State::role(WindowObservation const& window) const
{
    if (auto const* fixture = find_fixture(window.id))
        return fixture->role;
    if (find(window.id))
        return WindowRole::Client;
    return classify_window_type(window.properties.type, window.properties.transient_for != XCB_NONE).role;
}

// Parents of managed clients form a forest: a link that would close a cycle is
// ignored, so walking up from any client ends. A cycle can only appear with the
// link of the client being registered or changed.
WindowProperties State::acyclic(xcb_window_t id, WindowProperties properties) const
{
    for (auto parent = properties.transient_for; parent != XCB_NONE;)
    {
        if (parent == id)
        {
            properties.transient_for = XCB_NONE;
            break;
        }
        auto const* client = find(parent);
        parent = client ? client->transient_for : xcb_window_t{ XCB_NONE };
    }
    return properties;
}

// The first matching rule supplies every action.
std::optional<RuleActions> State::matching_rule(Client const& client) const
{
    auto rule = std::ranges::find_if(config_.rules, [&](auto const& rule) { return rule.matches(client); });
    return rule == config_.rules.end() ? std::nullopt : std::optional{ rule->actions };
}

// Builds a newcomer on the desktop it asks for, else the focused monitor's.
ScratchpadConfig const* State::install(WindowObservation const& window, uint64_t order, bool live)
{
    ClientIntent intent{ .id = window.id,
                         .monitor = focused_monitor_,
                         .workspace = monitors_[focused_monitor_].current_workspace,
                         .fullscreen_monitors = window.fullscreen_monitors,
                         .order = order };
    Client client{ intent, acyclic(window.id, window.properties) };
    client.rule = matching_rule(client);
    auto natural = default_floating(client);
    // Live scratchpad matches start hidden and floating, so they neither tile
    // nor take focus before the slot is claimed.
    auto const* scratchpad = live ? match_scratchpad(client) : nullptr;
    client.iconic = scratchpad != nullptr;
    client.borderless = client.rule && client.rule->borderless.value_or(false);
    if (scratchpad || (client.rule && client.rule->floating ? *client.rule->floating : natural.value_or(false)))
        client.mode = FloatingMode{ outset(window.geometry.value_or(Geometry{ 0, 0, 300, 200 }), border(client)) };
    LWM_LOG_DEBUG(
        "Client observed: window={:#x} transient_for={:#x} natural={} resolved={} rules_matched={}",
        client.id,
        client.transient_for,
        natural ? (*natural ? "floating" : "tiled") : "retained",
        client_kind_str(client),
        client.rule.has_value()
    );
    auto states = window.states;
    if (window.urgent)
        states.set(WindowState::DemandsAttention);
    if (window.desktop == STICKY_DESKTOP)
        states.set(WindowState::Sticky);
    // A sticky client is on every desktop, so an index cannot also pin it.
    if (window.desktop && !states.has(WindowState::Sticky))
    {
        if (auto placement = desktop_placement(*window.desktop))
        {
            std::tie(client.monitor, client.workspace) = *placement;
            client.desktop_pinned = true;
        }
        else
            LWM_LOG_WARN("Ignoring out-of-range _NET_WM_DESKTOP: window={:#x} desktop={}", client.id, *window.desktop);
    }
    insert(std::move(client));
    request_states(window.id, StateChange::Add, states);
    return scratchpad;
}

void State::admit(WindowObservation const& window)
{
    if (auto role = this->role(window); role != WindowRole::Client)
    {
        if (role != WindowRole::Popup)
            insert_fixture(window.id, role, window.strut);
        return;
    }
    auto const* scratchpad = install(window, register_window(window.id), true);
    if (place(window.id, window.size_hints))
        recenter(window.id, window.parent_geometry);
    if (auto const& admitted = require(window.id); admitted.monitor == focused_monitor_ && focusable(admitted))
        select_focus(window.id);
    if (scratchpad)
        claim_scratchpad(window.id, *scratchpad);
}

// Private intent is installed whole; adopt() reconciles it with the outputs,
// configuration and windows that exist now.
void State::restore(restart::Snapshot const& snapshot)
{
    assert(clients_.empty() && fixtures_.empty());
    mutated();
    for (auto const& fixture : snapshot.fixtures)
    {
        fixtures_.emplace(fixture.id, Fixture{ fixture });
        next_order_ = std::max(next_order_, fixture.order + 1);
    }
    for (auto const& client : snapshot.clients)
    {
        clients_.try_emplace(client.id, client);
        next_order_ = std::max(next_order_, client.order + 1);
        next_recency_ = std::max(next_recency_, client.mru_order + 1);
        next_claim_ = std::max(next_claim_, client.fullscreen_claim + 1);
    }
    // Fullscreen monitor hints index the predecessor's server order.
    if (!std::ranges::equal(snapshot.heads, topology_.outputs, { }, { }, &Topology::Output::name))
        for (auto& client : clients_ | std::views::values) client.fullscreen_monitors.reset();
    monitors_ = snapshot.monitors;
    focused_monitor_ = snapshot.focused_monitor;
    active_window_ = snapshot.active;
    focus_released_ = snapshot.focus_released;
    named_scratchpads_ = snapshot.named_scratchpads;
    scratchpad_pool_ = snapshot.pool;
}

// Startup registers the complete scene before any placement, so every dock
// reservation shapes the workareas. A restored graph is rebound to the outputs and
// loses the windows that vanished; survivors take the application's current
// properties. Placement and rule effects establish the tiled scene before floating
// geometry is resolved in parent order. Each pass visits a newcomer at most once,
// even with malformed transient cycles.
void State::adopt(std::vector<WindowObservation> const& windows, std::optional<std::pair<int16_t, int16_t>> pointer)
{
    mutated();
    // Claims made from here on rank after every saved one.
    auto first_new_claim = next_claim_;
    // A restored window that is not observed again has vanished.
    std::unordered_set<xcb_window_t> vanished;
    for (auto id : clients_ | std::views::keys) vanished.insert(id);
    for (auto id : fixtures_ | std::views::keys) vanished.insert(id);
    std::vector<std::pair<WindowObservation const*, uint64_t>> newcomers;
    for (auto const& window : windows)
    {
        auto id = window.id;
        if (auto fixture = fixtures_.find(id); fixture != fixtures_.end())
            fixture->second.strut = window.strut;
        else if (find(id))
        {
            // Only these application properties supersede saved intent. Idempotent
            // fullscreen assignment retains a surviving claim's original priority.
            auto& client = edit(id);
            static_cast<WindowProperties&>(client) = acyclic(id, window.properties);
            client.rule = matching_rule(client);
            auto const& states = window.states;
            sticky(id, states.has(WindowState::Sticky) || window.desktop == STICKY_DESKTOP);
            modal(id, states.has(WindowState::Modal));
            fullscreen(id, states.has(WindowState::Fullscreen));
            maximize(id, states.has(WindowState::MaximizedHorz), states.has(WindowState::MaximizedVert));
        }
        else if (auto role = this->role(window); role == WindowRole::Client)
            newcomers.emplace_back(&window, register_window(id));
        else if (role != WindowRole::Popup)
            insert_fixture(id, role, window.strut);
        vanished.erase(id);
    }
    // Every dock reservation is known: rebind the restored graph to the outputs.
    for (auto& [id, client] : clients_) forget_missing_tile_slot(client);
    rebind();
    reconcile_scratchpads();
    // Erasing only after rebinding keeps a surviving workspace's preference ahead of
    // an incoming one, even when its target disappeared during exec.
    for (auto id : vanished) erase(id);
    std::unordered_map<xcb_window_t, WindowObservation const*> pending;
    for (auto [window, order] : newcomers)
    {
        install(*window, order, false);
        pending.emplace(window->id, window);
    }

    // Resolve every newcomer's placement and rule effects before deriving any
    // parent rectangle. Parents precede children in both passes; the complete
    // tiled scene therefore shapes even mixed-mode transient chains.
    std::vector<WindowObservation const*> unplaced, chain;
    for (auto* window : newcomers | std::views::keys)
    {
        chain.clear();
        for (auto next = window->id; auto node = pending.extract(next); next = node.mapped()->properties.transient_for)
            chain.push_back(node.mapped());
        for (auto* member : chain | std::views::reverse)
            if (place(member->id, member->size_hints))
                unplaced.push_back(member);
    }
    // Claims made during adoption, by applications or rules, rank in observation
    // order rather than dependency order, after every surviving claim.
    for (auto const& window : windows)
        if (auto const* client = find(window.id); client && client->fullscreen_claim >= first_new_claim)
            edit(window.id).fullscreen_claim = next_claim_++;
    for (auto const* window : unplaced) recenter(window->id, window->parent_geometry);

    if (pointer)
        focus_monitor(monitor_at(monitors_, pointer->first, pointer->second).value_or(0));
    // Startup always commits one explicit focus, even when it is the root. A
    // predecessor's selection survives while it can hold focus.
    if (auto const* active = find(active_window_); active && focusable(*active))
        select_focus(active->id, 0, false);
    else if (focus_released_)
        focus(XCB_NONE);
    else
        focus_fallback(focused_monitor_, false);
    // Pending launches claim only windows that mapped while the WM was absent; saved
    // clients keep the roles they had, as without a restart.
    for (auto* window : newcomers | std::views::keys) claim_pending_scratchpad(window->id);
}

// Joins a newcomer to its parent, then applies its hints and rule. Returns whether
// its frame still has to be centred, which waits until the whole scene is placed.
// Initial hints choose only a position; the size is the window's own: ICCCM 2.0 made
// the hint's width and height obsolete, and GTK 4 maps dialogs with a stale 1x1 there.
bool State::place(xcb_window_t id, SizeHints const& hints)
{
    auto const& client = require(id);
    if (auto const* parent = find(client.transient_for))
        relocate(id, parent->monitor, parent->workspace).value();
    bool unplaced = false;
    if (auto const* floating = floating_mode(client))
    {
        auto frame = at_hint(client, floating->geometry, hints);
        unplaced = !frame;
        if (frame)
            request_geometry(id, *frame);
    }
    return !apply_rule(id) && unplaced;
}

// Later size-only updates resize and keep the origin.
void State::size_hints(xcb_window_t id, SizeHints const& hints, std::optional<Geometry> parent_geometry)
{
    auto const& client = require(id);
    auto const* floating = floating_mode(client);
    if (!floating)
        return;
    auto frame = resize_frame(client, floating->geometry, hints.width, hints.height);
    if (hints.position(client.transient_for != XCB_NONE))
        frame = at_hint(client, frame, hints).value_or(centered(client, frame, parent_geometry));
    request_geometry(id, frame);
}

// The frame at its hinted position, if that is acceptable. Transient and
// client-pinned windows stay on their monitor; others may follow the hint.
std::optional<Geometry> State::at_hint(Client const& client, Geometry frame, SizeHints const& hints) const
{
    bool transient = client.transient_for != XCB_NONE;
    auto position = hints.position(transient);
    if (!position)
        return std::nullopt;
    std::tie(frame.x, frame.y) = *position;
    bool accepted = transient || client.desktop_pinned ? contains_center(monitors_[client.monitor].geometry, frame)
                                                       : monitor_at(monitors_, frame).has_value();
    return accepted ? std::optional{ frame } : std::nullopt;
}

// Centred on the parent's presentation, or on the workarea without one. An
// unmanaged parent is known only by its server rectangle.
Geometry State::centered(Client const& client, Geometry frame, std::optional<Geometry> parent_geometry) const
{
    if (auto const* parent = find(client.transient_for))
        parent_geometry = this->frame(*parent);
    auto area = working_area(monitors_[client.monitor]);
    return floating::place_floating(area, frame.width, frame.height, parent_geometry);
}

void State::recenter(xcb_window_t id, std::optional<Geometry> parent_geometry)
{
    auto& client = clients_.at(id);
    // A scratchpad rule can tile its initially floating candidate, which then remembers the frame.
    auto* floating = floating_mode(client);
    auto& frame = floating ? floating->geometry : std::get<TiledMode>(client.mode).floating.value();
    assign(frame, centered(client, frame, parent_geometry));
}

// Admission, metadata and reload apply a rule alike. Returns whether it chose the
// floating frame's position.
bool State::apply_rule(xcb_window_t id)
{
    auto& client = clients_.at(id);
    if (!client.rule)
        return false;
    auto const& rule = *client.rule;
    LWM_LOG_DEBUG("Applying matched rule: window={:#x}", id);
    if (rule.floating)
        floating(id, *rule.floating);

    bool placed = false;
    auto monitor = rule.monitor.and_then([&](auto const& selector) { return find_monitor(selector); });
    if (monitor || rule.workspace)
    {
        size_t target = monitor.value_or(client.monitor);
        size_t workspace = std::min(rule.workspace.value_or(client.workspace), monitors_[target].workspaces.size() - 1);
        placed = !client.tiled() && target != client.monitor;
        relocate(id, target, workspace, RelocationGeometry::Center).value();
    }

    assign(client.borderless, rule.borderless.value_or(client.borderless));
    if (rule.skip_taskbar)
        skip_taskbar(id, *rule.skip_taskbar);
    if (rule.skip_pager)
        skip_pager(id, *rule.skip_pager);
    if (rule.layer)
        layer(id, *rule.layer);
    sticky(id, rule.sticky.value_or(client.sticky));
    fullscreen(id, rule.fullscreen.value_or(client.fullscreen()));

    auto const* mode = floating_mode(client);
    if (!mode || !rule.geometry)
        return placed;
    auto const& [x, y, width, height] = *rule.geometry;
    auto frame = resize_frame(client, mode->geometry, width, height);
    auto area = working_area(monitors_[client.monitor]);
    if (x && y)
    {
        frame.x = geometry_coordinate(area.x + *x);
        frame.y = geometry_coordinate(area.y + *y);
    }
    else
        frame = floating::place_floating(area, frame.width, frame.height, std::nullopt);
    geometry(id, frame);
    return true;
}

// A selector names a current output, or is an index that may not exist yet.
std::optional<size_t> State::find_monitor(std::variant<size_t, std::string> const& selector) const
{
    auto const* name = std::get_if<std::string>(&selector);
    size_t index = name ? static_cast<size_t>(std::ranges::find(monitors_, *name, &Monitor::name) - monitors_.begin())
                        : std::get<size_t>(selector);
    return index < monitors_.size() ? std::optional{ index } : std::nullopt;
}

// Reload deliberately reapplies unchanged actions and does not claim pending launches.
void State::reapply_rules()
{
    for (auto const* client : clients_by_order())
    {
        assign(clients_.at(client->id).rule, matching_rule(*client));
        apply_rule(client->id);
    }
}

// Type and transient changes update classification defaults, a new managed parent
// attracts the client, and any metadata change can claim a pending launch or match
// another rule. A rule applies only when its actions change; losing a match keeps them.
void State::describe(xcb_window_t id, WindowProperties properties)
{
    auto& client = clients_.at(id);
    properties = acyclic(id, std::move(properties));
    bool reparented = properties.transient_for != client.transient_for;
    bool reclassified = reparented || properties.type != client.type;
    bool renamed = std::tie(properties.name, properties.wm_class, properties.wm_class_name)
        != std::tie(client.name, client.wm_class, client.wm_class_name);
    assign(static_cast<WindowProperties&>(client), std::move(properties));
    // The default mode applies unless the user chose one or a scratchpad owns the representation.
    if (auto floating = default_floating(client);
        reclassified && floating && !client.preferences.floating && !is_scratchpad(id))
        set_mode(id, *floating);
    if (auto const* parent = find(client.transient_for); parent && reparented)
    {
        relocate(id, parent->monitor, parent->workspace).value();
        if (!client.tiled())
            recenter(id);
    }
    if (!reclassified && !renamed)
        return;
    bool rematched = assign(client.rule, matching_rule(client));
    if (!claim_pending_scratchpad(id) && rematched)
        apply_rule(id);
}

} // namespace lwm
