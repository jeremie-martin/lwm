// Pointer interactions. A floating drag changes normal geometry as it moves; a tiled
// move is a presentation preview until release; a split follows the pointer. Each
// motion acts on the current layout, so nothing about it is captured or kept in step.

#include "state.hpp"
#include "lwm/config/config.hpp"

namespace lwm {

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
        // Tiled and root clicks prefer a split; otherwise resize the window from the
        // corner nearest the pointer.
        bool resize = std::get<MouseGrip>(binding->second) == MouseGrip::Resize;
        if (resize && (!client || client->tiled()))
            if (auto split = split_at(x, y))
                return { true, Drag{ *split, x, y, button } };
        if (client && client->fullscreen())
            return { true };
        if (client)
        {
            auto displayed = frame(*client);
            auto [middle_x, middle_y] = center(displayed);
            auto corner = (x < middle_x ? Edge::Left : Edge::Right) | (y < middle_y ? Edge::Top : Edge::Bottom);
            return { true, Drag{ WindowDrag{ window, resize ? corner : Edge::None, displayed }, x, y, button } };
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
    auto previous = std::exchange(gap_click_, GapClick{ time, hit->split.index, monitor.name, monitor.current_workspace });
    auto elapsed = previous ? static_cast<int32_t>(time - previous->time) : 0;
    bool double_click =
        elapsed > 0 && elapsed < 400 && previous->split == hit->split.index && previous->output == monitor.name
        && previous->workspace == monitor.current_workspace;
    if (!double_click && !(modifiers & XCB_MOD_MASK_CONTROL))
        return { true, Drag{ *hit, x, y, button } };
    if (monitor.current().split_ratios.erase(hit->split.index))
        mutated();
    gap_click_.reset();
    return { true };
}

std::optional<State::Drag>
State::moveresize(xcb_window_t id, floating::ResizeEdge edges, int16_t x, int16_t y, uint8_t button) const
{
    auto const* client = find(id);
    if (drag_ || !client || client->tiled() || client->fullscreen() || !visible(*client))
        return std::nullopt;
    return Drag{ WindowDrag{ id, edges, frame(*client) }, x, y, button };
}

void State::cancel_moveresize(xcb_window_t id)
{
    if (auto const* held = drag_ ? std::get_if<WindowDrag>(&drag_->operation) : nullptr; held && held->window == id)
        end_drag(false);
}

void State::begin_drag(Drag const& drag)
{
    if (drag_)
        return;
    if (auto const* held = std::get_if<WindowDrag>(&drag.operation))
        focus(held->window);
    drag_ = drag;
}

std::optional<State::SplitDrag> State::split_at(int16_t x, int16_t y) const
{
    auto monitor = monitor_at(monitors_, x, y);
    if (!monitor)
        return std::nullopt;
    auto split = arrangement(*monitor).split_at(x, y, static_cast<int32_t>(config_.layout.resize_grab_threshold));
    if (!split)
        return std::nullopt;
    int32_t offset = (split->horizontal() ? x : y) - split->position;
    return SplitDrag{ *monitor, monitors_[*monitor].current_workspace, *split, offset };
}

void State::drag_to(int16_t x, int16_t y)
{
    if (!drag_ || (x == drag_->x && y == drag_->y))
        return;
    mutated();
    drag_->x = x;
    drag_->y = y;
    if (auto const* held = std::get_if<SplitDrag>(&drag_->operation))
    {
        auto split = arrangement(held->monitor).splits.at(held->split.index);
        int32_t distance = (split.horizontal() ? x : y) - held->offset - split.position;
        if (distance && split.extent > 0)
            ratio(held->monitor, split.index, split.ratio + static_cast<double>(distance) / split.extent);
        return;
    }
    auto& held = std::get<WindowDrag>(drag_->operation);
    auto const& client = require(held.window);
    bool moving = held.edges == floating::ResizeEdge::None;
    // Resizing a tile floats it where it is displayed.
    if (client.tiled() && !moving)
        floating(held.window, true);
    auto const* mode = floating_mode(client);
    if (!mode)
        return; // A tile previews its move; membership changes on release.
    if (mode->maximized())
    {
        // Moving restores the normal size around the same relative point; resizing
        // starts from the maximized rectangle.
        if (moving)
        {
            auto along = [](int32_t pointer, int32_t origin, int32_t from, int32_t to)
            { return geometry_coordinate(pointer - int64_t{ pointer - origin } * to / from); };
            auto const& [left, top, width, height] = held.start;
            held.start = { along(drag_->start_x, left, width, mode->geometry.width),
                           along(drag_->start_y, top, height, mode->geometry.height),
                           mode->geometry.width,
                           mode->geometry.height };
        }
        maximize(held.window, false, false);
    }
    request_geometry(held.window, floating::drag_geometry(held.start, drag_->dx(), drag_->dy(), held.edges));
}

// The window can still be held, or the split still exists where it was taken.
bool State::drag_valid() const
{
    if (auto const* held = std::get_if<WindowDrag>(&drag_->operation))
    {
        auto const* client = find(held->window);
        return client && visible(*client) && !client->fullscreen();
    }
    auto const& held = std::get<SplitDrag>(drag_->operation);
    return monitors_[held.monitor].current_workspace == held.workspace
        && held.split.index < arrangement(held.monitor).splits.size();
}

void State::end_drag(bool commit)
{
    if (!drag_)
        return;
    mutated();
    auto drag = *std::exchange(drag_, std::nullopt);
    auto const* held = std::get_if<WindowDrag>(&drag.operation);
    if (!commit || !held || (!drag.dx() && !drag.dy()) || !require(held->window).tiled())
        return;
    auto id = held->window;
    auto target = monitor_at(monitors_, drag.x, drag.y).value_or(require(id).monitor);
    auto const& monitor = monitors_[target];
    auto participants = view(target).tiles();
    std::erase(participants, id);
    auto slots = arrange(participants.size() + 1, monitor, monitor.current());
    // Slots that coincide have no order to drop into. Otherwise slots are not membership
    // indices: hidden members have none, and sticky guests, which follow the members,
    // belong to another workspace.
    std::optional<size_t> index;
    if (!slots.splits.empty())
    {
        auto members = monitor.current().windows;
        std::erase(members, id);
        auto slot = slots.slot_at(drag.x, drag.y);
        auto anchor = slot < participants.size() ? std::ranges::find(members, participants[slot]) : members.end();
        index = static_cast<size_t>(anchor - members.begin());
    }
    relocate(id, target, monitor.current_workspace, RelocationGeometry::Preserve, index).value();
    focus(id);
}

// A tiled move previews its rectangle without changing membership.
std::optional<Geometry> State::drag_preview(Client const& client) const
{
    if (drag_ && client.tiled() && !client.fullscreen())
        if (auto const* move = std::get_if<WindowDrag>(&drag_->operation); move && move->window == client.id)
            return floating::drag_geometry(move->start, drag_->dx(), drag_->dy(), move->edges);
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
