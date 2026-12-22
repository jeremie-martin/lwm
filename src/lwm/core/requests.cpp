// Policy for decoded application and pager requests. The shell translates X
// messages into these values and owns no decision about them.

#include "state.hpp"
#include "classification.hpp"
#include "log.hpp"

namespace lwm {

void State::request_states(xcb_window_t id, StateChange change, WindowStates requested)
{
    auto const* client = find(id);
    if (!client)
        return;
    auto next = [&](WindowState state, bool current)
    { return !requested.has(state) ? current : change == StateChange::Toggle ? !current : change == StateChange::Add; };
    auto current = published_states(*client, false);
    // Leaving fullscreen lets the same request maximize; entering it comes last and clears maximize.
    bool fullscreen = next(WindowState::Fullscreen, client->fullscreen());
    if (!fullscreen)
        this->fullscreen(id, false);
    maximize(
        id,
        next(WindowState::MaximizedHorz, current.has(WindowState::MaximizedHorz)),
        next(WindowState::MaximizedVert, current.has(WindowState::MaximizedVert))
    );
    bool above_requested = requested.has(WindowState::Above);
    if (above_requested || requested.has(WindowState::Below))
    {
        // The pair is exclusive: a requested layer wins over the current one, Above first.
        auto layer = client->preferences.layer.value_or(effective_layer(*client));
        bool above = next(WindowState::Above, layer == LayerHint::Above);
        bool below = next(WindowState::Below, layer == LayerHint::Below);
        above = above && (above_requested || !below);
        this->layer(id, above ? LayerHint::Above : below ? LayerHint::Below : LayerHint::Normal);
    }
    if (requested.has(WindowState::SkipTaskbar))
        skip_taskbar(id, next(WindowState::SkipTaskbar, skips_taskbar(*client)));
    if (requested.has(WindowState::SkipPager))
        skip_pager(id, next(WindowState::SkipPager, skips_pager(*client)));
    sticky(id, next(WindowState::Sticky, client->sticky));
    modal(id, next(WindowState::Modal, client->modal));
    urgency(id, &Urgency::app, next(WindowState::DemandsAttention, client->urgency.app));
    if (fullscreen && requested.has(WindowState::Fullscreen))
        request_fullscreen(id);
}

// Only an application's request for another managed client competes with the active one.
bool State::activation_competes(xcb_window_t id, bool application) const
{
    return application && find(id) && active_window_ != XCB_NONE && active_window_ != id;
}

void State::request_activation(xcb_window_t id, bool application, uint32_t timestamp, uint32_t active_user_time)
{
    auto const* client = find(id);
    if (!client)
        return;
    auto deny = [&](char const* reason)
    {
        LWM_LOG_DEBUG("Activation rejected: window={:#x} reason={}", id, reason);
        if (application)
            urgency(id, &Urgency::wm, true);
    };
    if (activation_competes(id, application))
    {
        if (timestamp == 0)
            return deny("missing-timestamp");
        // The user's latest interaction is choosing a window or, as the active client
        // reports, using it.
        auto known = user_time_;
        if (active_user_time && (!known || timestamp_is_before(known, active_user_time)))
            known = active_user_time;
        if (known && timestamp_is_before(timestamp, known))
            return deny("stale-timestamp");
    }
    // Showing it means showing its workspace, where another window may be fullscreen.
    auto workspace = client->sticky ? monitors_[client->monitor].current_workspace : client->workspace;
    if (View{ *this, client->monitor, fullscreen_owner(client->monitor, workspace) }.suppressed(*client))
        return deny("fullscreen-suppressed");
    // An active window asking for itself is not the user choosing it.
    activate(id, !application ? 0 : id == active_window_ ? user_time_ : timestamp);
}

void State::request_desktop(xcb_window_t id, uint32_t desktop)
{
    if (!find(id))
        return;
    if (desktop == STICKY_DESKTOP)
        return sticky(id, true);
    if (auto placement = desktop_placement(desktop))
    {
        sticky(id, false);
        relocate(id, placement->first, placement->second, RelocationGeometry::Center).value();
        assign(clients_.at(id).desktop_pinned, true);
    }
}

void State::switch_desktop(uint32_t desktop)
{
    auto placement = desktop_placement(desktop);
    if (!placement)
        return;
    auto [monitor, workspace] = *placement;
    if (monitor == focused_monitor_ && workspace == monitors_[monitor].current_workspace)
        return;
    focus_monitor(monitor);
    // A switch on the now focused monitor chooses its own focus.
    if (!switch_workspace(monitor, workspace).value())
        focus_recent(monitor);
}

// WM_HINTS also mirrors the urgency LWM publishes, so only a hint that differs
// from it is the application's request, and the echo of LWM's own write is not.
void State::hint_urgency(xcb_window_t id, bool urgent)
{
    if (urgent != require(id).urgency.active())
        urgency(id, &Urgency::app, urgent);
}

// Requests name the X window rectangle inside the client's normal frame.
void State::configure_request(xcb_window_t id, GeometryRequest request)
{
    auto const* client = find(id);
    if (client && !client->fullscreen() && (request.x || request.y || request.width || request.height))
        moveresize_request(id, request);
}

// A hidden client is told it sits right of the root: a position off every monitor
// echoes that hiding place, so the frame keeps its own.
void State::moveresize_request(xcb_window_t id, GeometryRequest request)
{
    auto const* client = find(id);
    auto const* floating = client ? floating_mode(*client) : nullptr;
    if (!floating)
        return;
    auto frame = resize_frame(*client, floating->geometry, request.width, request.height);
    auto moved = frame;
    moved.x = request.x.value_or(frame.x);
    moved.y = request.y.value_or(frame.y);
    request_geometry(id, visible(*client) || monitor_at(monitors_, moved) ? moved : frame);
}

} // namespace lwm
