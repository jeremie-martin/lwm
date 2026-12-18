// Admission turns observations into registered windows: it classifies roles,
// restores a predecessor's graph, and places newcomers. Metadata updates reuse
// the same classification defaults, rules and pending scratchpad claims.

#include "state.hpp"
#include "classification.hpp"
#include "floating.hpp"
#include "focus.hpp"
#include "log.hpp"
#include "window_rules.hpp"
#include <algorithm>
#include <cassert>

namespace lwm {

namespace {
// The frame around an observed window's current server rectangle.
Geometry observed_frame(WindowObservation const& window, uint32_t border)
{
    return outset(window.geometry.value_or(Geometry{ 0, 0, 300, 200 }), border);
}
}

// One temporary index serves both staged X reads and graph restoration.
State::Admission::Admission(restart::Snapshot const* saved)
    : snapshot(saved)
{
    if (!saved)
        return;
    for (auto const& client : saved->clients) clients.emplace(client.id, &client);
    for (auto const& fixture : saved->fixtures) fixtures.emplace(fixture.id, &fixture);
}

WindowRole State::Admission::role(WindowObservation const& window) const
{
    if (auto fixture = fixtures.find(window.id); fixture != fixtures.end())
        return fixture->second->role;
    if (clients.contains(window.id))
        return WindowRole::Client;
    return classify_window_type(window.type, window.transient_for != XCB_NONE).role;
}

// Registration order is reserved in observation order, before placement or
// restoration can reorder clients. Only newcomers need placement later.
std::optional<Client> State::classify(WindowObservation const& window, Admission const& admission)
{
    // Only docks are observed with a reservation.
    switch (auto role = admission.role(window))
    {
        case WindowRole::Dock:
        case WindowRole::Desktop:
            if (auto saved = admission.fixtures.find(window.id); saved != admission.fixtures.end())
                fixtures_.emplace(window.id, Fixture{ *saved->second, window.strut });
            else
                insert_fixture(window.id, role, window.strut);
            return std::nullopt;
        case WindowRole::Popup:
            return std::nullopt;
        case WindowRole::Client:
            break;
    }
    Client client;
    client.id = window.id;
    client.transient_for = window.transient_for;
    client.wm_class_name = window.wm_class_name;
    client.wm_class = window.wm_class;
    client.name = window.name;
    client.ewmh_type = window.type;
    auto const* rule = match_window_rules(config_.rules, client);
    if (rule)
        client.rule = *rule;
    auto const& states = window.states;
    client.sticky = states.has(WindowState::Sticky) || window.desktop == STICKY_DESKTOP;
    client.modal = states.has(WindowState::Modal);
    client.accepts_input = window.accepts_input;
    client.supports_take_focus = window.supports_take_focus;
    bool fullscreen = states.has(WindowState::Fullscreen);
    client.maximized_horz = !fullscreen && states.has(WindowState::MaximizedHorz);
    client.maximized_vert = !fullscreen && states.has(WindowState::MaximizedVert);

    // Restore private intent only. The application decides fullscreen, but a
    // surviving claim keeps its rank. Membership comes from the saved graph.
    if (auto saved = admission.clients.find(window.id); saved != admission.clients.end())
    {
        static_cast<ClientIntent&>(client) = *saved->second;
        if (!fullscreen)
            client.fullscreen_claim = 0;
        else if (!client.fullscreen())
            client.fullscreen_claim = next_claim_++;
        next_recency_ = std::max(next_recency_, client.mru_order + 1);
        clients_.emplace(window.id, std::move(client));
        return std::nullopt;
    }
    client.order = register_window(window.id);
    client.fullscreen_claim = fullscreen ? next_claim_++ : 0;
    auto natural = default_floating(client);
    // Mode and border shape the first frame; later rule actions refine its placement.
    client.borderless = rule && rule->borderless.value_or(false);
    if (rule && rule->floating ? *rule->floating : natural.value_or(false))
        client.mode = FloatingMode{ observed_frame(window, border(client)) };
    LWM_LOG_DEBUG(
        "Client observed: window={:#x} transient_for={:#x} natural={} resolved={} rules_matched={}",
        window.id,
        window.transient_for,
        natural ? (*natural ? "floating" : "tiled") : "retained",
        client_kind_str(client),
        rule != nullptr
    );
    // A sticky client is on every desktop, so an index cannot also pin it.
    client.monitor = focused_monitor_;
    client.workspace = monitors_[client.monitor].current_workspace;
    if (window.desktop && !client.sticky)
    {
        if (auto placement = desktop_placement(*window.desktop))
        {
            std::tie(client.monitor, client.workspace) = *placement;
            client.desktop_pinned = true;
        }
        else
            LWM_LOG_WARN("Ignoring out-of-range _NET_WM_DESKTOP: window={:#x} desktop={}", window.id, *window.desktop);
    }
    if (states.has(WindowState::Above) || states.has(WindowState::Below))
        client.preferences.layer = states.has(WindowState::Above) ? LayerHint::Above : LayerHint::Below;
    if (states.has(WindowState::SkipTaskbar))
        client.preferences.skip_taskbar = true;
    if (states.has(WindowState::SkipPager))
        client.preferences.skip_pager = true;
    client.urgency.app = states.has(WindowState::DemandsAttention) || window.urgent;
    client.fullscreen_monitors = window.fullscreen_monitors;
    return client;
}

// A live map: placement, rules and focus follow registration. An unrequested
// scratchpad match starts hidden and floating, so it neither tiles nor takes
// focus before its claim.
void State::admit(WindowObservation const& window)
{
    auto candidate = classify(window, nullptr);
    if (!candidate)
        return;
    auto const* scratchpad = match_scratchpad(*candidate);
    if (scratchpad)
    {
        candidate->iconic = true;
        if (!floating_mode(*candidate))
            candidate->mode = FloatingMode{ observed_frame(window, border(*candidate)) };
    }
    insert_registered(std::move(*candidate));
    if (auto placement = prepare_placement(window.id, window.size_hints))
        finish_placement(window.id, *placement, window.unmanaged_parent);
    if (auto const& admitted = require(window.id); admitted.monitor == focused_monitor_ && focusable(admitted))
        select_focus(window.id);
    if (scratchpad)
        claim_scratchpad(window.id, *scratchpad);
}

// Startup registers the complete scene before any placement, so every dock
// reservation shapes the workareas. Placement and rule effects establish the
// tiled scene before floating geometry is resolved in parent order. Each pass
// visits a newcomer at most once, even with malformed transient cycles.
void State::adopt(
    std::vector<WindowObservation> const& windows,
    Admission const& admission,
    std::optional<std::pair<int16_t, int16_t>> pointer
)
{
    assert(clients_.empty() && fixtures_.empty());
    // New observations follow the entire saved rank range, including vanished
    // windows. Surviving identities recover their ranks during graph restoration.
    auto const* handoff = admission.snapshot;
    if (handoff)
    {
        for (auto const& client : handoff->clients)
        {
            next_order_ = std::max(next_order_, client.order + 1);
            next_claim_ = std::max(next_claim_, client.fullscreen_claim + 1);
        }
        for (auto const& fixture : handoff->fixtures) next_order_ = std::max(next_order_, fixture.order + 1);
    }
    auto first_new_claim = next_claim_;
    std::vector<Client> newcomers;
    std::unordered_map<xcb_window_t, WindowObservation const*> pending;
    for (auto const& window : windows)
        if (auto client = classify(window, admission))
        {
            newcomers.push_back(std::move(*client));
            pending.emplace(window.id, &window);
        }
    if (handoff)
        restore_graph(*handoff);
    for (auto& client : newcomers)
    {
        if (!client.desktop_pinned)
        {
            client.monitor = focused_monitor_;
            client.workspace = monitors_[focused_monitor_].current_workspace;
        }
        insert_registered(std::move(client));
    }

    // Resolve every newcomer's placement and rule effects before deriving any
    // parent rectangle. Parents precede children in both passes; the complete
    // tiled scene therefore shapes even mixed-mode transient chains.
    std::vector<std::pair<WindowObservation const*, PlacementGeometry>> placements;
    for (auto const& window : windows)
    {
        std::vector<WindowObservation const*> chain;
        for (auto next = window.id; auto node = pending.extract(next); next = node.mapped()->transient_for)
            chain.push_back(node.mapped());
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
            if (auto placement = prepare_placement((*it)->id, (*it)->size_hints))
                placements.emplace_back(*it, *placement);
    }
    // Claims made during adoption, by applications or rules, rank in observation
    // order rather than dependency order, after every surviving claim.
    for (auto const& window : windows)
        if (auto const* client = find(window.id); client && client->fullscreen_claim >= first_new_claim)
            edit(window.id).fullscreen_claim = next_claim_++;
    for (auto const& [window, placement] : placements)
        finish_placement(window->id, placement, window->unmanaged_parent);

    if (pointer)
        focus_monitor(monitor_at(monitors_, pointer->first, pointer->second).value_or(0));
    // Startup always commits one explicit focus, even when it is the root.
    auto const* active = handoff ? find(handoff->active) : nullptr;
    if (active && focusable(*active))
        select_focus(active->id, 0, false);
    else if (handoff && handoff->focus_released)
        focus(XCB_NONE);
    else
        focus_fallback(focused_monitor_, false);
    // Pending launches claim only windows that mapped while the WM was absent; saved
    // clients keep the roles they had, as without a restart.
    if (handoff)
        for (auto const& window : windows)
            if (find(window.id) && !admission.clients.contains(window.id))
                claim_pending_scratchpad(window.id);
}

// Live admission and batch adoption share preparation and geometry resolution.
std::optional<State::PlacementGeometry> State::prepare_placement(xcb_window_t id, SizeHints const& hints)
{
    if (auto const* parent = find(require(id).transient_for))
        relocate(id, parent->monitor, parent->workspace).value();
    auto placement = size_hint_geometry(id, hints, true);
    apply_rule(id, placement ? &*placement : nullptr);
    return placement;
}

void State::size_hints(xcb_window_t id, SizeHints hints, std::optional<Geometry> unmanaged_parent)
{
    if (auto placement = size_hint_geometry(id, hints, false))
        request_geometry(id, resolve_geometry(id, *placement, unmanaged_parent));
}

// Initial hints choose a monitor and an origin or anchor; the size is the window's
// own: ICCCM 2.0 made the hint's width and height obsolete, and GTK 4 maps dialogs
// with a stale 1x1 there. Later size-only updates resize and keep the origin.
// Transients accept only user-supplied positions.
std::optional<State::PlacementGeometry> State::size_hint_geometry(xcb_window_t id, SizeHints const& hints, bool initial)
{
    auto const& client = require(id);
    auto const* floating = floating_mode(client);
    if (!floating)
        return std::nullopt;
    bool anchored = client.transient_for != XCB_NONE;
    auto rectangle = initial ? floating->geometry : resize_frame(client, floating->geometry, hints.width, hints.height);
    auto position = hints.user_position ? hints.user_position : anchored ? std::nullopt : hints.program_position;
    if (!initial && !position)
        return PlacementGeometry{ rectangle };
    if (position)
    {
        Geometry hinted{ position->first, position->second, rectangle.width, rectangle.height };
        // Transient and client-pinned windows stay on their monitor; others may follow the hint.
        auto target = anchored || client.desktop_pinned
            ? (contains_center(monitors_[client.monitor].geometry, hinted) ? std::optional{ client.monitor } : std::nullopt)
            : monitor_at(monitors_, hinted);
        if (target)
        {
            if (initial && *target != client.monitor)
                relocate(id, *target, monitors_[*target].current_workspace).value();
            return PlacementGeometry{ hinted };
        }
    }
    return PlacementGeometry{ rectangle, client.transient_for };
}

Geometry State::resolve_geometry(
    xcb_window_t id, PlacementGeometry const& placement, std::optional<Geometry> unmanaged_parent
) const
{
    auto const& [rectangle, anchor] = placement;
    if (!anchor)
        return rectangle;
    auto const* parent = find(*anchor);
    return floating::place_floating(
        working_area(monitors_[require(id).monitor]), rectangle.width, rectangle.height,
        parent ? std::optional{ frame(*parent) } : *anchor != XCB_NONE ? unmanaged_parent : std::nullopt
    );
}

void State::finish_placement(xcb_window_t id, PlacementGeometry const& placement, std::optional<Geometry> unmanaged_parent)
{
    auto rectangle = resolve_geometry(id, placement, unmanaged_parent);
    if (floating_mode(require(id)))
        geometry(id, rectangle);
    else // A scratchpad rule can tile its initially floating candidate.
        edit(id).mode = TiledMode{ rectangle };
}

// Type and transient updates change classification defaults. The default mode
// applies unless the user chose one or a scratchpad owns the representation.
void State::apply_default_mode(xcb_window_t id)
{
    auto const& c = require(id);
    if (!c.preferences.floating && !scratchpad_claim(id) && !pooled(id))
        if (auto floating = default_floating(c))
            set_mode(id, *floating);
}

// Admission defers the final frame until parents are placed. Metadata and
// reload apply the same rule directly to the existing floating rectangle.
void State::apply_rule(xcb_window_t window, PlacementGeometry* placement)
{
    auto const& client = require(window);
    if (!client.rule)
        return;
    auto const& rule = *client.rule;
    LWM_LOG_DEBUG("Applying matched rule: window={:#x}", window);
    if (rule.floating)
        floating(window, *rule.floating);

    auto monitor = resolve_rule_monitor(rule, monitors());
    if (monitor || rule.workspace)
    {
        size_t target = monitor.value_or(client.monitor);
        size_t workspace = std::min(rule.workspace.value_or(client.workspace), monitors()[target].workspaces.size() - 1);
        if (placement && floating_mode(client) && target != client.monitor)
            placement->anchor = XCB_NONE;
        relocate(window, target, workspace, RelocationGeometry::Center).value();
    }

    if (rule.borderless)
        assign(clients_.at(window).borderless, *rule.borderless);
    if (rule.skip_taskbar)
        skip_taskbar(window, *rule.skip_taskbar);
    if (rule.skip_pager)
        skip_pager(window, *rule.skip_pager);
    if (rule.sticky)
        sticky(window, *rule.sticky);
    if (rule.layer)
        layer(window, *rule.layer);
    if (rule.fullscreen)
        fullscreen(window, *rule.fullscreen);

    auto const* mode = floating_mode(client);
    if (!mode || !rule.geometry)
        return;
    auto const& [position, width, height] = *rule.geometry;
    auto frame = resize_frame(client, placement ? placement->frame : mode->geometry, width, height);
    auto area = working_area(monitors_[client.monitor]);
    if (position)
    {
        frame.x = geometry_coordinate(area.x + position->first);
        frame.y = geometry_coordinate(area.y + position->second);
    }
    else
        frame = floating::place_floating(area, frame.width, frame.height, std::nullopt);
    if (placement)
        *placement = { frame };
    else
        geometry(window, frame);
}

// Metadata reconciles changed rule actions; losing a match leaves prior actions.
void State::reconcile_metadata(xcb_window_t id)
{
    bool changed = match_rule(id);
    if (!claim_pending_scratchpad(id) && changed)
        apply_rule(id);
}

bool State::match_rule(xcb_window_t id)
{
    auto const* rule = match_window_rules(config_.rules, require(id));
    return assign(clients_.at(id).rule, rule ? std::optional{ *rule } : std::nullopt);
}

// Reload deliberately reapplies unchanged actions and does not claim pending launches.
void State::reapply_rules()
{
    for (auto const* client : clients_by_order())
    {
        match_rule(client->id);
        apply_rule(client->id);
    }
}

void State::title(xcb_window_t id, std::string value)
{
    if (assign(clients_.at(id).name, std::move(value)))
        reconcile_metadata(id);
}

void State::window_class(xcb_window_t id, std::string instance, std::string name)
{
    bool changed = assign(clients_.at(id).wm_class_name, std::move(instance));
    changed |= assign(clients_.at(id).wm_class, std::move(name));
    if (changed)
        reconcile_metadata(id);
}

void State::window_type(xcb_window_t id, WindowType type)
{
    if (assign(clients_.at(id).ewmh_type, type))
        apply_default_mode(id);
    reconcile_metadata(id);
}

// Following a managed parent derives its presentation after relocation.
void State::transient(xcb_window_t id, xcb_window_t parent)
{
    if (assign(clients_.at(id).transient_for, parent))
    {
        apply_default_mode(id);
        if (auto const* target = find(parent); target && relocate(id, target->monitor, target->workspace))
            if (auto const* floating = floating_mode(require(id)))
                geometry(id, resolve_geometry(id, { floating->geometry, parent }, std::nullopt));
    }
    reconcile_metadata(id);
}

// Exec handoff

void State::restore_graph(restart::Snapshot const& snapshot)
{
    mutated();
    std::vector<Topology::Output> discovered;
    for (auto const& monitor : monitors_) discovered.push_back({ monitor.name, monitor.geometry });
    monitors_ = snapshot.monitors;
    focused_monitor_ = snapshot.focused_monitor;
    for (auto& [id, client] : clients_) forget_missing_tile_slot(client);
    rebind(std::move(discovered));
    // Filter only after merging: surviving workspace preferences have precedence
    // over incoming ones, even when their former target disappeared during exec.
    for (auto& monitor : monitors_)
        for (auto& workspace : monitor.workspaces)
        {
            std::erase_if(workspace.windows, [&](auto id) { return !find(id); });
            auto const* preferred = find(workspace.preferred_tile);
            if (!preferred || preferred->iconic)
                workspace.preferred_tile = XCB_NONE;
        }
    named_scratchpads_ = snapshot.named_scratchpads;
    for (auto& slot : named_scratchpads_)
        if (slot.window && !find(*slot.window))
            slot.window = XCB_NONE;
    reconcile_scratchpads();
    for (auto window : snapshot.pool)
        if (find(window))
            pool_scratchpad(window);
}

} // namespace lwm
