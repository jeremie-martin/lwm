// Pointer interactions. A floating drag changes normal geometry as it moves;
// a tiled move is a presentation preview until release; a split drag changes
// the captured split's ratio.

#include "state.hpp"
#include "lwm/config/config.hpp"

namespace lwm {

bool State::can_drag(xcb_window_t id) const
{
    auto const* client = find(id);
    return !drag_ && client && visible(*client) && !client->fullscreen();
}

State::Press State::press(xcb_window_t window, int16_t x, int16_t y, uint8_t button, uint16_t modifiers, uint32_t time)
{
    using Edge = floating::ResizeEdge;
    auto const* client = find(window);
    // Presses during a drag reach only the WM's grab; hidden clients swallow them.
    if (drag_ || (client && !visible(*client)))
        return { true };
    modifiers = binding_modifiers(modifiers);
    auto binding = config_.mousebinds.find({ modifiers, button });
    if (binding != config_.mousebinds.end())
    {
        // Commands target the clicked client, so one that refuses focus runs nothing,
        // and over no client a command that needs a window finds none, rather than
        // letting the command reach another window.
        if (auto const* action = std::get_if<Action>(&binding->second))
        {
            if (client && window != active_window_)
                focus(window);
            if (client && window != active_window_)
                return { true };
            return { true, std::nullopt, *action, client ? window : xcb_window_t{ XCB_NONE } };
        }
        // Tiled and root clicks prefer a split; otherwise resize a floating
        // window or convert a tile once the pointer is held.
        bool resize = std::get<MouseGrip>(binding->second) == MouseGrip::Resize;
        if (resize && (!client || client->tiled()))
            if (auto hit = split_at(x, y))
                return { true, *hit };
        if (client)
        {
            if (client->fullscreen())
                return { true };
            return { true, Grip{ window, resize ? Edge::Right | Edge::Bottom : Edge::None } };
        }
    }
    // Ordinary clicks focus the client and still reach it.
    if (client)
    {
        if (window != active_window_)
            focus(window);
        return { false };
    }
    bool gap_click = window == XCB_NONE && button == 1 && (modifiers & ~XCB_MOD_MASK_CONTROL) == 0;
    auto hit = gap_click ? split_at(x, y) : std::nullopt;
    if (!hit)
    {
        hover(window, x, y);
        return { false };
    }
    auto& monitor = monitors_[hit->monitor];
    auto previous = std::exchange(gap_click_, GapClick{ time, hit->hit.address, monitor.name, monitor.current_workspace });
    auto elapsed = previous ? static_cast<int32_t>(time - previous->time) : 0;
    bool double_click =
        elapsed > 0 && elapsed < 400 && previous->address == hit->hit.address && previous->output == monitor.name
        && previous->workspace == monitor.current_workspace;
    if (!double_click && !(modifiers & XCB_MOD_MASK_CONTROL))
        return { true, *hit };
    if (monitor.current().split_ratios.erase(hit->hit.address))
        mutated();
    gap_click_.reset();
    return { true };
}

std::optional<State::Interaction> State::moveresize(xcb_window_t id, floating::ResizeEdge edges) const
{
    auto const* client = find(id);
    if (!client || client->tiled() || !can_drag(id))
        return std::nullopt;
    return Grip{ id, edges };
}

void State::cancel_moveresize(xcb_window_t id)
{
    if (auto const* move = drag_ ? std::get_if<WindowDrag>(&drag_->operation) : nullptr; move && move->window == id)
        end_drag(false);
}

void State::begin_drag(Interaction const& interaction, int16_t x, int16_t y, uint8_t button)
{
    if (auto const* grip = std::get_if<Grip>(&interaction))
    {
        auto [id, edges] = *grip;
        if (!can_drag(id))
            return;
        focus(id);
        auto const& client = require(id);
        // A tile can remember maximize. Capture its displayed slot before
        // conversion, even if it also has an older floating rectangle.
        auto displayed = client.maximized_horz || client.maximized_vert
            ? std::optional{ frame(client) } : std::nullopt;
        // A tiled resize away from a split becomes a floating resize.
        if (client.tiled() && edges != floating::ResizeEdge::None)
            floating(id, true);
        if (displayed && !client.tiled())
        {
            geometry(id, *displayed);
            maximize(id, false, false);
        }
        WindowDrag drag{ id, client.tiled(), client.monitor, client.workspace, normal_geometry(client), edges };
        drag_ = Drag{ drag, x, y, x, y, button };
        return;
    }
    auto const& hit = std::get<SplitHit>(interaction);
    if (drag_)
        return;
    auto const& monitor = monitors_[hit.monitor];
    SplitDrag drag{ hit.monitor,
                    monitor.current_workspace,
                    hit.hit,
                    working_area(monitor),
                    monitor.current().layout_strategy,
                    tiled_participants(hit.monitor) };
    drag_ = Drag{ drag, x, y, x, y, button };
}

std::optional<State::SplitHit> State::split_at(int16_t x, int16_t y) const
{
    auto index = monitor_at(monitors_, x, y);
    if (!index)
        return std::nullopt;
    auto const& monitor = monitors_[*index];
    auto count = tiled_participants(*index).size();
    auto hit = layout().hit_test(count, working_area(monitor), monitor.current(), x, y);
    return hit ? std::optional{ SplitHit{ *hit, *index } } : std::nullopt;
}

void State::drag_to(int16_t x, int16_t y)
{
    if (!drag_)
        return;
    drag_->last_x = x;
    drag_->last_y = y;
    if (auto* window = std::get_if<WindowDrag>(&drag_->operation))
    {
        if (window->tiled)
        {
            // The tile preview is presentation only; membership changes on release.
            mutated();
            return;
        }
        auto const* client = find(window->window);
        if (!client || client->tiled() != window->tiled)
        {
            end_drag(false);
            return;
        }
        auto rectangle = floating::drag_geometry(window->start_geometry, drag_->dx(), drag_->dy(), window->edges);
        request_geometry(window->window, rectangle);
        window->monitor = client->monitor;
        window->workspace = client->workspace;
        return;
    }
    auto const& resize = std::get<SplitDrag>(drag_->operation);
    auto const& split = resize.split;
    if (split.available_extent <= 0)
        return;
    int32_t delta = split.direction == SplitDirection::Horizontal ? drag_->dx() : drag_->dy();
    // Validation guarantees the resized workspace is still current.
    ratio(resize.monitor, split.address, split.ratio + static_cast<double>(delta) / split.available_extent);
}

bool State::drag_valid() const
{
    if (auto const* window = std::get_if<WindowDrag>(&drag_->operation))
    {
        auto const* client = find(window->window);
        // Tiled clients retain maximize flags that only floating presentation honors.
        return client && client->tiled() == window->tiled && visible(*client) && !client->fullscreen()
            && (client->tiled() || !(client->maximized_horz || client->maximized_vert)) && client->monitor == window->monitor
            && client->workspace == window->workspace;
    }
    auto const& split = std::get<SplitDrag>(drag_->operation);
    if (split.monitor >= monitors_.size())
        return false;
    auto const& monitor = monitors_[split.monitor];
    return monitor.current_workspace == split.workspace && working_area(monitor) == split.area
        && monitor.current().layout_strategy == split.strategy
        && tiled_participants(split.monitor) == split.participants;
}

void State::end_drag(bool commit)
{
    if (!drag_)
        return;
    mutated();
    auto drag = *std::exchange(drag_, std::nullopt);
    auto const* move = std::get_if<WindowDrag>(&drag.operation);
    auto const* client = move ? find(move->window) : nullptr;
    if (!commit || !move || !move->tiled || !client || !client->tiled())
        return;
    // Layout slots are not membership indices: hidden members have no slot and
    // sticky guests belong to another workspace. A drop on the guest suffix
    // appends to the current workspace.
    auto target = monitor_at(monitors_, drag.last_x, drag.last_y).value_or(client->monitor);
    auto const& monitor = monitors_[target];
    auto const& workspace = monitor.current();
    auto participants = tiled_participants(target);
    std::erase(participants, client->id);
    auto area = working_area(monitor);
    size_t slot = layout().drop_target_index(participants.size() + 1, area, workspace, drag.last_x, drag.last_y);
    xcb_window_t anchor = slot < participants.size() && require(participants[slot]).workspace == monitor.current_workspace
        ? participants[slot]
        : XCB_NONE;
    size_t index = 0;
    for (auto window : workspace.windows)
    {
        if (window == anchor)
            break;
        if (window != client->id)
            ++index;
    }
    if (relocate(client->id, target, monitor.current_workspace, RelocationGeometry::Preserve, index))
        focus(client->id);
}

// A tiled move previews its rectangle without changing membership.
std::optional<Geometry> State::drag_preview(Client const& client) const
{
    if (drag_ && client.tiled() && !client.fullscreen())
        if (auto const* move = std::get_if<WindowDrag>(&drag_->operation); move && move->window == client.id)
            return floating::drag_geometry(move->start_geometry, drag_->dx(), drag_->dy(), move->edges);
    return std::nullopt;
}

void State::release(int16_t x, int16_t y, uint8_t button)
{
    if (!drag_ || (drag_->button && drag_->button != button))
        return;
    drag_to(x, y);
    end_drag(true);
}

} // namespace lwm
