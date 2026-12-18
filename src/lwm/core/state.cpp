#include "state.hpp"
#include "classification.hpp"
#include "floating.hpp"
#include "focus.hpp"
#include "log.hpp"
#include "workarea.hpp"
#include <algorithm>
#include <cassert>
#include <tuple>

namespace lwm {

namespace {

// An index stepped any distance around a cycle of `size` positions.
size_t wrap(int64_t index, size_t size)
{
    auto count = static_cast<int64_t>(size);
    return static_cast<size_t>((index % count + count) % count);
}

// Fold surplus workspaces into the last one. Removed outputs contribute
// only membership, after all surviving tiles and preferences.
void merge_membership(Workspace& target, Workspace const& source)
{
    target.windows.append_range(source.windows);
    if (!target.preferred_tile)
        target.preferred_tile = source.preferred_tile;
}

} // namespace

Client const* State::find(xcb_window_t id) const
{
    auto it = clients_.find(id);
    return it == clients_.end() ? nullptr : &it->second;
}

Client const& State::require(xcb_window_t id) const { return clients_.at(id); }

std::vector<Client const*> State::clients_by_order() const
{
    std::vector<Client const*> ordered;
    ordered.reserve(clients_.size());
    for (auto const& [id, client] : clients_) ordered.push_back(&client);
    std::ranges::sort(ordered, { }, &Client::order);
    return ordered;
}

Fixture const* State::find_fixture(xcb_window_t id) const
{
    auto it = fixtures_.find(id);
    return it == fixtures_.end() ? nullptr : &it->second;
}

std::vector<xcb_window_t> State::registered_windows(std::span<Projected const> clients) const
{
    std::vector<Fixture const*> fixtures;
    for (auto const& [id, fixture] : fixtures_) fixtures.push_back(&fixture);
    std::ranges::sort(fixtures, { }, &Fixture::order);
    std::vector<xcb_window_t> windows;
    windows.reserve(clients.size() + fixtures.size());
    auto next = fixtures.begin();
    for (auto const& [client, presentation] : clients)
    {
        while (next != fixtures.end() && (*next)->order < client->order) windows.push_back((*next++)->id);
        windows.push_back(client->id);
    }
    for (; next != fixtures.end(); ++next) windows.push_back((*next)->id);
    return windows;
}

void State::mutated()
{
    assert(!frozen_);
    ++revision_;
}

Client& State::edit(xcb_window_t id)
{
    mutated();
    return clients_.at(id);
}

// Registry

uint64_t State::register_window(xcb_window_t id)
{
    assert(id != XCB_NONE && !find(id) && !find_fixture(id));
    return next_order_++;
}

void State::insert(Client client)
{
    client.order = register_window(client.id);
    client.mru_order = 0;
    if (client.fullscreen())
        client.fullscreen_claim = next_claim_++;
    assert(client.monitor < monitors_.size() && client.workspace < monitors_[client.monitor].workspaces.size());
    assert(client.order < next_order_);
    mutated();
    auto [it, inserted] = clients_.emplace(client.id, std::move(client));
    assert(inserted);
    if (it->second.tiled())
        attach(it->second);
}

void State::insert_fixture(xcb_window_t id, WindowRole role, DockStrut strut)
{
    mutated();
    fixtures_.emplace(id, Fixture{ { id, role, register_window(id) }, strut });
}

void State::reserve(xcb_window_t id, DockStrut strut)
{
    if (auto it = fixtures_.find(id); it != fixtures_.end())
        assign(it->second.strut, strut);
}

bool State::close(xcb_window_t id, bool deletable)
{
    auto& requested = clients_.contains(id) ? clients_.at(id).close_requested : fixtures_.at(id).close_requested;
    return std::exchange(requested, true) || !deletable;
}

void State::erase(xcb_window_t id)
{
    if (fixtures_.erase(id))
    {
        mutated();
        return;
    }
    if (auto client = clients_.extract(id))
    {
        mutated();
        if (client.mapped().tiled())
            detach(client.mapped());
        release_scratchpad(id);
    }
}

std::optional<State::Presentation> State::withdraw(xcb_window_t id)
{
    cancel_moveresize(id);
    auto const* client = find(id);
    auto geometry = client ? std::optional{ presentation(*client) } : std::nullopt;
    erase(id);
    return geometry;
}

void State::attach(Client const& client, std::optional<size_t> index)
{
    auto& windows = monitors_[client.monitor].workspaces[client.workspace].windows;
    auto position = std::min(index.value_or(windows.size()), windows.size());
    windows.insert(windows.begin() + static_cast<std::ptrdiff_t>(position), client.id);
}

std::optional<TileSlot> State::detach(Client const& client)
{
    auto& ws = monitors_[client.monitor].workspaces[client.workspace];
    auto it = ws.find_window(client.id);
    if (it == ws.windows.end())
        return std::nullopt;
    TileSlot slot{ static_cast<size_t>(it - ws.windows.begin()), monitors_[client.monitor].name, client.workspace };
    ws.windows.erase(it);
    if (ws.preferred_tile == client.id)
        ws.preferred_tile = XCB_NONE;
    return slot;
}

// Derived views

bool State::shows(size_t monitor, size_t workspace) const
{
    return workspace == monitors_[monitor].current_workspace;
}

bool State::in_view(Client const& client) const
{
    return !client.iconic && (client.sticky || shows(client.monitor, client.workspace));
}

// The most recent fullscreen claim among clients in view owns each monitor.
std::vector<xcb_window_t> State::fullscreen_owners() const
{
    std::vector<xcb_window_t> owners(monitors_.size(), XCB_NONE);
    for (auto const& [id, client] : clients_)
    {
        if (!client.fullscreen() || !in_view(client))
            continue;
        auto& owner = owners[client.monitor];
        if (!owner || client.fullscreen_claim > require(owner).fullscreen_claim)
            owner = id;
    }
    return owners;
}

State::FullscreenVisibility State::fullscreen_visibility() const
{
    FullscreenVisibility result{ fullscreen_owners(), { } };
    if (std::ranges::all_of(result.owners, [](auto owner) { return owner == XCB_NONE; }))
        return result;

    // Reverse the managed parent links once. Walking outward from each owner
    // visits every descendant at most once per owner, even with cyclic hints.
    std::unordered_multimap<xcb_window_t, xcb_window_t> children;
    for (auto const& [id, client] : clients_)
        if (client.transient_for != XCB_NONE)
            children.emplace(client.transient_for, id);
    // A child has one parent, so distinct branches cannot meet. A cycle
    // reachable from the owner must lead back to the owner itself.
    std::vector<xcb_window_t> pending;
    for (auto [monitor, owner] : result.owners | std::views::enumerate)
    {
        if (owner == XCB_NONE)
            continue;
        pending.push_back(owner);
        while (!pending.empty())
        {
            auto window = pending.back();
            pending.pop_back();
            // Intermediate windows may live elsewhere or be hidden.
            if (require(window).monitor == static_cast<size_t>(monitor))
                result.exempt.insert(window);
            auto [first, last] = children.equal_range(window);
            for (; first != last; ++first)
                if (first->second != owner)
                    pending.push_back(first->second);
        }
    }
    return result;
}

bool State::suppressed(Client const& client) const { return fullscreen_visibility().suppressed(client); }

bool State::visible(Client const& client) const { return visible(client, fullscreen_visibility()); }

bool State::visible(Client const& client, FullscreenVisibility const& fullscreen) const
{
    return in_view(client) && !fullscreen.suppressed(client);
}

bool State::focusable(Client const& client) const
{
    return focusable(client, fullscreen_visibility());
}

bool State::focusable(Client const& client, FullscreenVisibility const& fullscreen) const
{
    return accepts_focus(client) && visible(client, fullscreen);
}

// Focus

void State::focus(xcb_window_t id, uint32_t time, bool record_user_time)
{
    if (id != XCB_NONE)
    {
        auto const* client = find(id);
        if (!client || !accepts_focus(*client))
            return;
        show(*client);
        if (!visible(*client))
            return focus_fallback(client->monitor, false);
    }
    select_focus(id, time, record_user_time);
    focus_released_ = id == XCB_NONE;
}

void State::focus_fallback(size_t monitor, bool record_user_time)
{
    select_focus(focus::fallback(*this, monitor), 0, record_user_time);
}

// Brings a client into view in place: shown, its monitor focused, its workspace current.
void State::show(Client const& client)
{
    iconic(client.id, false);
    focus_monitor(client.monitor);
    if (!client.sticky)
        switch_workspace(client.monitor, client.workspace).value();
}

void State::activate(xcb_window_t id, uint32_t time)
{
    auto const& client = require(id);
    if (accepts_focus(client))
        return focus(id, time);
    show(client);
    if (auto const* active = find(active_window_); !active || active->monitor != client.monitor)
        focus_fallback(client.monitor);
}

// Traversal retains one MRU order. Focus and topology changes discard it; windows
// mapped meanwhile join the next traversal. Eligibility is evaluated on every step.
bool State::cycle_focus(bool forward)
{
    if (focus_cycle_.empty())
        focus_cycle_ = focus::recent_order(*this);
    auto target = focus::cycle_target(focus_cycle_, *this, focused_monitor_, active_window_, forward);
    if (target == XCB_NONE)
    {
        focus_cycle_.clear();
        return false;
    }
    auto order = std::move(focus_cycle_);
    select_focus(target);
    focus_cycle_ = std::move(order);
    return true;
}

void State::select_focus(xcb_window_t id, uint32_t time, bool record_user_time)
{
    mutated();
    focus_cycle_.clear();
    focus_released_ = false;
    focus_request_ = FocusRequest{ time, record_user_time };
    if (active_window_ != id)
        LWM_LOG_DEBUG("Focus changed: window={:#x} -> {:#x}", active_window_, id);
    active_window_ = id;
    if (auto const* c = find(id))
        focus_monitor(c->monitor);
}

void State::focus_monitor(size_t monitor)
{
    if (monitor < monitors_.size() && assign(focused_monitor_, monitor))
        focus_cycle_.clear();
}

State::Settlement State::settle(uint32_t input_time)
{
    // Cancelling a preview and selecting eligible focus leave claims and
    // workspace visibility intact.
    auto fullscreen = fullscreen_visibility();
    if (drag_ && !drag_valid(fullscreen))
        end_drag(false);
    // Repair a selection that lost its client or eligibility, and fill an empty
    // one unless the user released focus.
    auto const* active = find(active_window_);
    if (active ? !focusable(*active, fullscreen) : active_window_ != XCB_NONE || !focus_released_)
        if (auto target = focus::fallback(*this, focused_monitor_, fullscreen); target != active_window_)
            select_focus(target, 0, false);
    auto request = std::exchange(focus_request_, std::nullopt);
    if (request && find(active_window_))
    {
        auto& client = edit(active_window_);
        client.mru_order = next_recency_++;
        // Serial order is meaningless across 2^31 ms, so the latest focus always counts.
        uint32_t time = request->time ? request->time : input_time;
        if (request->record_user_time && time)
            client.user_time = time;
        if (client.tiled())
            monitors_[client.monitor].workspaces[client.workspace].preferred_tile = XCB_NONE;
        client.urgency = { };
    }
    return { request.has_value(), std::move(fullscreen) };
}

void State::hover(xcb_window_t window, int16_t x, int16_t y)
{
    if (drag_)
        return;
    if (auto const* client = find(window))
    {
        if (window != active_window_ && focusable(*client))
            select_focus(window);
        return;
    }
    auto monitor = monitor_at(monitors_, x, y);
    if (!monitor || *monitor == focused_monitor_)
        return;
    LWM_LOG_TRACE("Pointer changed monitor: {} -> {}", focused_monitor_, *monitor);
    focus_monitor(*monitor);
    focus(XCB_NONE);
}

std::optional<std::pair<int32_t, int32_t>> State::navigate_monitor(int direction, xcb_window_t move)
{
    if (monitors_.size() <= 1)
        return std::nullopt;
    auto source = move ? require(move).monitor : focused_monitor_;
    auto target = wrap(static_cast<int64_t>(source) + direction, monitors_.size());
    auto const& destination = monitors_[target];
    if (move)
    {
        relocate(move, target, destination.current_workspace, RelocationGeometry::Center).value();
        focus(move);
    }
    else
    {
        focus_monitor(target);
        focus_fallback(target);
    }
    return config_.focus.warp_cursor_on_monitor_change ? std::optional{ center(destination.geometry) } : std::nullopt;
}

// Placement and mode

std::expected<void, std::string> State::relocate(
    xcb_window_t id,
    size_t monitor,
    size_t workspace,
    RelocationGeometry geometry,
    std::optional<size_t> tile_index
)
{
    if (monitor >= monitors_.size())
        return std::unexpected("monitor out of range");
    if (workspace >= monitors_[monitor].workspaces.size())
        return std::unexpected("workspace out of range");
    auto& client = clients_.at(id);
    bool tiled = client.tiled();
    size_t source = client.monitor;
    if (source == monitor && client.workspace == workspace)
    {
        if (!tiled || !tile_index)
            return { };
        auto& windows = monitors_[monitor].workspaces[workspace].windows;
        auto from = std::ranges::find(windows, client.id);
        auto target = windows.begin() + static_cast<std::ptrdiff_t>(std::min(*tile_index, windows.size() - 1));
        // Reordering keeps membership and destination preference.
        if (from != target)
            mutated();
        if (from < target)
            std::rotate(from, from + 1, target + 1);
        else if (target < from)
            std::rotate(target, from, from + 1);
        return { };
    }
    mutated();
    if (tiled)
        detach(client);
    else if (source != monitor && geometry != RelocationGeometry::Preserve)
    {
        auto& rectangle = floating_mode(client)->geometry;
        auto from = working_area(monitors_[source]);
        auto to = working_area(monitors_[monitor]);
        rectangle = geometry == RelocationGeometry::Translate
            ? floating::translate_to_area(rectangle, from, to)
            : floating::place_floating(to, rectangle.width, rectangle.height, std::nullopt);
    }
    LWM_LOG_DEBUG(
        "Client relocated: window={:#x} monitor={} -> {} workspace={} -> {}",
        id,
        source,
        monitor,
        client.workspace,
        workspace
    );
    client.monitor = monitor;
    client.workspace = workspace;
    if (tiled)
        attach(client, tile_index);
    bool active = active_window_ == id;
    if (tiled && !client.iconic && (active || !shows(monitor, workspace)))
        monitors_[monitor].workspaces[workspace].preferred_tile = id;
    if (active && in_view(client))
        focus_monitor(monitor);
    return { };
}

// Slots refer to the original workspace, even while the client lives elsewhere.
// Once that workspace disappears, a returning output must not resurrect the slot.
void State::forget_missing_tile_slot(Client& client) const
{
    auto* mode = floating_mode(client);
    if (!mode || !mode->tile_slot)
        return;
    auto const& slot = *mode->tile_slot;
    auto output = std::ranges::find(monitors_, slot.output, &Monitor::name);
    if (output == monitors_.end() || slot.workspace >= output->workspaces.size())
        mode->tile_slot.reset();
}

void State::set_mode(xcb_window_t id, bool floating)
{
    auto& client = clients_.at(id);
    if (floating != client.tiled())
        return;
    mutated();
    LWM_LOG_DEBUG("Client kind changed: window={:#x} floating={}", id, floating);
    if (auto* tiled = tiled_mode(client))
    {
        auto rectangle = floating::recover_to_area(
            working_area(monitors_[client.monitor]),
            tiled->floating ? *tiled->floating : normal_geometry(client)
        );
        auto slot = detach(client);
        client.mode = FloatingMode{ rectangle, slot };
        return;
    }
    auto const& mode = std::get<FloatingMode>(client.mode);
    std::optional<size_t> index;
    if (mode.tile_slot && mode.tile_slot->output == monitors_[client.monitor].name
        && mode.tile_slot->workspace == client.workspace)
        index = mode.tile_slot->index;
    client.mode = TiledMode{ mode.geometry };
    attach(client, index);
}

void State::floating(xcb_window_t id, bool enabled)
{
    assign(clients_.at(id).preferences.floating, enabled);
    set_mode(id, enabled);
}

void State::toggle_floating(xcb_window_t id)
{
    auto const& client = require(id);
    if (client.fullscreen() || client.iconic)
        return;
    if (!client.tiled())
        maximize(id, false, false);
    floating(id, client.tiled());
    focus(id);
}

void State::geometry(xcb_window_t id, Geometry rectangle)
{
    if (auto* mode = floating_mode(clients_.at(id)))
        assign(mode->geometry, rectangle);
}

void State::swap_tiles(size_t monitor, size_t a, size_t b)
{
    mutated();
    auto& windows = monitors_.at(monitor).current().windows;
    std::swap(windows.at(a), windows.at(b));
}

void State::swap_tile(int offset)
{
    auto const& workspace = monitors_[focused_monitor_].current();
    auto fullscreen = fullscreen_visibility();
    std::vector<size_t> eligible;
    for (size_t i = 0; i < workspace.windows.size(); ++i)
        if (participates(require(workspace.windows[i]), fullscreen))
            eligible.push_back(i);
    auto tile = focus::tile(*this, focused_monitor_, fullscreen);
    auto it = std::ranges::find_if(eligible, [&](auto i) { return workspace.windows[i] == tile; });
    if (it == eligible.end() || eligible.size() < 2)
        return;
    size_t other = eligible[wrap(static_cast<int>(it - eligible.begin()) + offset, eligible.size())];
    if (workspace.layout_strategy == LayoutStrategy::Monocle)
        focus(workspace.windows[other]);
    else
        swap_tiles(focused_monitor_, *it, other);
}

// Client state

void State::iconic(xcb_window_t id, bool enabled)
{
    if (require(id).iconic == enabled)
        return;
    assert(!enabled || is_scratchpad(id));
    auto& c = edit(id);
    c.iconic = enabled;
    auto& workspace = monitors_[c.monitor].workspaces[c.workspace];
    if (enabled && workspace.preferred_tile == id)
        workspace.preferred_tile = XCB_NONE;
    // Restoring a fullscreen client makes it the preferred owner again.
    if (!enabled && c.fullscreen())
        request_fullscreen(id);
}

void State::sticky(xcb_window_t id, bool enabled)
{
    if (require(id).sticky == enabled)
        return;
    auto& c = edit(id);
    c.sticky = enabled;
    if (enabled)
        c.desktop_pinned = false;
}

void State::fullscreen(xcb_window_t id, bool enabled)
{
    if (require(id).fullscreen() == enabled)
        return;
    if (enabled)
        return request_fullscreen(id);
    auto& c = edit(id);
    LWM_LOG_DEBUG("Fullscreen changed: window={:#x} enabled={}", id, false);
    c.fullscreen_claim = 0;
}

void State::request_fullscreen(xcb_window_t id)
{
    auto& c = edit(id);
    if (!c.fullscreen())
        LWM_LOG_DEBUG("Fullscreen changed: window={:#x} enabled={}", id, true);
    c.fullscreen_claim = next_claim_++;
    c.maximized_horz = c.maximized_vert = false;
}

void State::maximize(xcb_window_t id, bool horizontal, bool vertical)
{
    auto& client = clients_.at(id);
    assign(client.maximized_horz, horizontal && !client.fullscreen());
    assign(client.maximized_vert, vertical && !client.fullscreen());
}

void State::modal(xcb_window_t id, bool enabled) { assign(clients_.at(id).modal, enabled); }

void State::layer(xcb_window_t id, LayerHint hint) { assign(clients_.at(id).preferences.layer, hint); }

void State::skip_taskbar(xcb_window_t id, bool enabled) { assign(clients_.at(id).preferences.skip_taskbar, enabled); }

void State::skip_pager(xcb_window_t id, bool enabled) { assign(clients_.at(id).preferences.skip_pager, enabled); }

// The active window already has the user's attention.
void State::urgency(xcb_window_t id, bool Urgency::* source, bool enabled)
{
    if (enabled && id == active_window_)
        return;
    assign(clients_.at(id).urgency.*source, enabled);
}

void State::fullscreen_monitors(xcb_window_t id, std::optional<FullscreenMonitors> value)
{
    assign(clients_.at(id).fullscreen_monitors, value);
}

// Metadata

void State::focus_hints(xcb_window_t id, bool input, bool take_focus)
{
    assign(clients_.at(id).accepts_input, input);
    assign(clients_.at(id).supports_take_focus, take_focus);
}

// Workspaces and monitors

uint32_t State::desktop_index(size_t monitor, size_t workspace) const
{
    return static_cast<uint32_t>(monitor * config_.workspaces.size() + workspace);
}

std::optional<std::pair<size_t, size_t>> State::desktop_placement(uint32_t desktop) const
{
    size_t count = config_.workspaces.size();
    if (desktop == STICKY_DESKTOP || desktop / count >= monitors_.size())
        return std::nullopt;
    return std::pair<size_t, size_t>{ desktop / count, desktop % count };
}

std::expected<bool, std::string> State::switch_workspace(size_t monitor, size_t workspace)
{
    if (monitor >= monitors_.size())
        return std::unexpected("monitor out of range");
    auto& m = monitors_[monitor];
    if (workspace >= m.workspaces.size())
        return std::unexpected("workspace out of range");
    if (workspace == m.current_workspace)
        return false;
    mutated();
    LWM_LOG_DEBUG("Workspace changed: monitor={} workspace={} -> {}", monitor, m.current_workspace, workspace);
    m.previous_workspace = m.current_workspace;
    m.current_workspace = workspace;
    if (monitor == focused_monitor_)
        focus_fallback(monitor);
    return true;
}

void State::cycle_workspace(int step)
{
    auto const& monitor = monitors_[focused_monitor_];
    switch_workspace(focused_monitor_, wrap(static_cast<int>(monitor.current_workspace) + step, monitor.workspaces.size())).value();
}

void State::toggle_workspace() { switch_workspace(focused_monitor_, monitors_[focused_monitor_].previous_workspace).value(); }

void State::layout(size_t monitor, LayoutStrategy strategy)
{
    assign(monitors_.at(monitor).current().layout_strategy, strategy);
}

void State::ratio(size_t monitor, SplitAddress address, double value)
{
    // Zero is outside the configured bounds, so insertion always counts.
    assign(monitors_.at(monitor).current().split_ratios[address], config_.layout.clamp_ratio(value));
}

bool State::set_ratio(double value)
{
    if (!config_.layout.accepts_ratio(value))
        return false;
    ratio(focused_monitor_, SplitAddress{ 0 }, value);
    return true;
}

void State::adjust_ratio(double delta)
{
    double current = monitors_[focused_monitor_].current().ratio({ 0 }, config_.layout.default_ratio);
    if (double adjusted = config_.layout.clamp_ratio(current + delta); adjusted != current)
        ratio(focused_monitor_, SplitAddress{ 0 }, adjusted);
}

void State::erase_ratio(size_t monitor, SplitAddress address)
{
    if (monitors_.at(monitor).current().split_ratios.erase(address))
        mutated();
}

void State::reset_ratios(size_t monitor)
{
    assign(monitors_.at(monitor).current().split_ratios, SplitRatioMap{ });
}

// Configuration

void State::configure(Config config)
{
    mutated();
    end_drag(false);
    config_ = std::move(config);
    if (!monitors_.empty())
        rebind();
    reconcile_scratchpads();
    reapply_rules();
}

// Topology

void State::replace_topology(Topology topology)
{
    assert(!topology.outputs.empty());
    // The root extent shapes dock projections even when the outputs are unchanged.
    assign(topology_.screen, topology.screen);
    if (assign(topology_.outputs, std::move(topology.outputs)))
        rebind(true);
}

// Each monitor reserves the deepest projection of any dock on each edge.
Geometry State::working_area(Monitor const& monitor) const
{
    Strut strut;
    for (auto const& [id, fixture] : fixtures_)
    {
        if (fixture.role != WindowRole::Dock)
            continue;
        auto projected = monitor_strut(fixture.strut, topology_.screen, monitor.geometry);
        strut.left = std::max(strut.left, projected.left);
        strut.right = std::max(strut.right, projected.right);
        strut.top = std::max(strut.top, projected.top);
        strut.bottom = std::max(strut.bottom, projected.bottom);
    }
    return lwm::working_area(monitor.geometry, strut);
}

void State::rebind(bool heads_changed)
{
    // Keep server order intact. Only the workspace graph is numbered left to right.
    std::vector<Monitor> monitors;
    for (auto const& output : topology_.outputs) monitors.push_back({ output.name, output.geometry });
    std::ranges::stable_sort(monitors, { }, [](Monitor const& m) { return m.geometry.x; });
    auto count = config_.workspaces.size();
    bool topology_changed = !std::ranges::equal(
        monitors_,
        monitors,
        [](auto const& a, auto const& b) { return a.name == b.name && a.geometry == b.geometry; }
    );
    // A changed graph on restart or a new server order can both invalidate
    // head indices, even when the left-to-right monitor order stays the same.
    if (heads_changed || topology_changed)
        for (auto& [id, client] : clients_) client.fullscreen_monitors.reset();
    // Reload and restart reconcile inactive ratios even on the unchanged path.
    for (auto& monitor : monitors_)
        for (auto& workspace : monitor.workspaces)
            for (auto& [address, ratio] : workspace.split_ratios)
                assign(ratio, config_.layout.clamp_ratio(ratio));
    if (!topology_changed
        && std::ranges::all_of(monitors_, [count](auto const& m) { return m.workspaces.size() == count; }))
        return;
    mutated();
    end_drag(false);
    focus_cycle_.clear();
    if (topology_changed)
    {
        LWM_LOG_INFO("Monitor topology changed: count={} -> {}", monitors_.size(), monitors.size());
        for (size_t i = 0; i < monitors.size(); ++i)
        {
            auto const& m = monitors[i];
            LWM_LOG_INFO(
                "Monitor: index={} name={} x={} y={} width={} height={}",
                i,
                m.name,
                m.geometry.x,
                m.geometry.y,
                m.geometry.width,
                m.geometry.height
            );
        }
    }
    std::vector<std::optional<size_t>> destinations(monitors_.size());
    size_t last = count - 1;
    Workspace initial{ .layout_strategy = config_.layout.strategy };
    for (auto [index, target] : monitors | std::views::enumerate)
    {
        auto source = std::ranges::find(monitors_, target.name, &Monitor::name);
        if (source != monitors_.end())
        {
            destinations[source - monitors_.begin()] = index;
            target.current_workspace = std::min(source->current_workspace, last);
            target.previous_workspace = std::min(source->previous_workspace, last);
            target.workspaces = std::move(source->workspaces);
            for (size_t w = count; w < target.workspaces.size(); ++w)
                merge_membership(target.workspaces[last], target.workspaces[w]);
        }
        target.workspaces.resize(count, initial);
    }
    for (auto const& [source, destination] : std::views::zip(monitors_, destinations))
        if (!destination)
            for (size_t w = 0; w < source.workspaces.size(); ++w)
                merge_membership(monitors.front().workspaces[std::min(w, last)], source.workspaces[w]);
    focused_monitor_ = destinations.empty() ? 0 : destinations[focused_monitor_].value_or(0);
    monitors_ = std::move(monitors);
    for (auto& [id, c] : clients_)
    {
        bool displaced = !destinations[c.monitor];
        c.monitor = destinations[c.monitor].value_or(0);
        c.workspace = std::min(c.workspace, last);
        forget_missing_tile_slot(c);
        auto* mode = floating_mode(c);
        if (!topology_changed || !mode)
            continue;
        // A displaced client is placed afresh. Survivors keep their offset where possible.
        auto area = working_area(monitors_[c.monitor]);
        auto& rectangle = mode->geometry;
        rectangle = displaced ? floating::place_floating(area, rectangle.width, rectangle.height, std::nullopt)
                              : floating::clamp_to_area(area, rectangle);
    }
}

// Exec handoff

restart::Snapshot State::snapshot() const
{
    restart::Snapshot snapshot;
    for (auto const& [id, fixture] : fixtures_) snapshot.fixtures.push_back(fixture);
    std::ranges::sort(snapshot.fixtures, {}, &Fixture::order);
    snapshot.focused_monitor = focused_monitor_;
    snapshot.active = active_window_;
    snapshot.focus_released = focus_released_;
    snapshot.monitors = monitors_;
    for (auto const* client : clients_by_order()) snapshot.clients.push_back(*client);
    for (auto const& slot : named_scratchpads_)
        if (slot.claimed_window() != XCB_NONE || slot.pending_launch())
            snapshot.named_scratchpads.push_back(slot);
    snapshot.pool = scratchpad_pool_;
    return snapshot;
}

} // namespace lwm
