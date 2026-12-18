#include "lwm/core/xproperty.hpp"
#include "lwm/core/log.hpp"
#include "wm.hpp"
#include <xcb/xcb_icccm.h>

namespace lwm {

namespace {

// Only the fields a ConfigureWindow value mask names are requested.
GeometryRequest geometry_request(uint32_t mask, int64_t x, int64_t y, int64_t width, int64_t height)
{
    GeometryRequest request;
    if (mask & XCB_CONFIG_WINDOW_X)
        request.x = geometry_coordinate(x);
    if (mask & XCB_CONFIG_WINDOW_Y)
        request.y = geometry_coordinate(y);
    if (mask & XCB_CONFIG_WINDOW_WIDTH)
        request.width = geometry_extent(width);
    if (mask & XCB_CONFIG_WINDOW_HEIGHT)
        request.height = geometry_extent(height);
    return request;
}

} // namespace

void WindowManager::handle_event(xcb_generic_event_t const& event)
{
    uint8_t type = event.response_type & ~0x80;
    bool synthetic = event.response_type & 0x80;
    if (type == 0)
    {
        auto const& error = event_as<xcb_generic_error_t>(event);
        // Unchecked requests can race with client destruction. Keep those visible
        // at DEBUG, without letting a broken client flood the diagnostic queue.
        if (error.error_code == XCB_WINDOW || error.error_code == XCB_DRAWABLE)
            LWM_LOG_DEBUG_LIMIT(
                std::chrono::seconds(5),
                "X resource error: code={} opcode={}:{} resource={:#x} sequence={}",
                error.error_code,
                error.major_code,
                error.minor_code,
                error.resource_id,
                error.full_sequence
            );
        else
            LWM_LOG_WARN_LIMIT(
                std::chrono::seconds(5),
                "X protocol error: code={} opcode={}:{} resource={:#x} sequence={}",
                error.error_code,
                error.major_code,
                error.minor_code,
                error.resource_id,
                error.full_sequence
            );
        return;
    }
    // Key, button, motion and crossing events share one wire layout up to the timestamp.
    if (type >= XCB_KEY_PRESS && type <= XCB_LEAVE_NOTIFY)
    {
        auto time = event_as<xcb_key_press_event_t>(event).time;
        if (time)
            last_input_time_ = time;
    }
    // Only screen, CRTC and output changes are selected.
    auto randr = conn_.randr_event_base();
    if (type == randr + XCB_RANDR_SCREEN_CHANGE_NOTIFY || type == randr + XCB_RANDR_NOTIFY)
    {
        monitors_dirty_ = true;
        return;
    }

    switch (type)
    {
        case XCB_CONFIGURE_NOTIFY:
        {
            auto const& e = event_as<xcb_configure_notify_event_t>(event);
            // The root's own notification is all that announces redefined RandR monitors.
            monitors_dirty_ |= e.window == conn_.screen()->root;
            // A mismatch is usually LWM's own superseded configure, but may be an
            // external change: forget the written geometry so the next publication
            // rewrites it, without forcing one now.
            State::Presentation observed{ { e.x, e.y, e.width, e.height }, e.border_width };
            if (auto it = outputs_.find(e.window); it != outputs_.end() && it->second.presentation != observed)
                it->second.presentation.reset();
            break;
        }
        // A managed window is already mapped, or will be when this operation completes.
        case XCB_MAP_REQUEST:
            if (auto window = event_as<xcb_map_request_event_t>(event).window;
                !state_.find(window) && !state_.find_fixture(window))
                for (auto const& observed : observe({ &window, 1 }))
                {
                    state_.admit(observed);
                    manage(observed);
                }
            break;
        // LWM never unmaps clients, so any UnmapNotify is a withdrawal. A synthetic
        // one alone means the client unmapped before LWM mapped it, as a client or a
        // popup, so LWM unmaps it again and consumes that unmap's own notification.
        case XCB_UNMAP_NOTIFY:
        {
            auto window = event_as<xcb_unmap_notify_event_t>(event).window;
            if (synthetic)
            {
                auto unmap = xcb_unmap_window(conn_.get(), window).sequence;
                sync_events();
                std::erase_if(
                    deferred_events_,
                    [&](auto const& queued)
                    {
                        return queued.response_type == XCB_UNMAP_NOTIFY && queued.full_sequence == unmap
                            && event_as<xcb_unmap_notify_event_t>(queued).window == window;
                    }
                );
            }
            return unmanage(window, true);
        }
        // Only the server reports destruction and reparenting; any client can send
        // copies. A client reparented before LWM mapped it sends no UnmapNotify, and
        // the root would not see its destruction.
        case XCB_DESTROY_NOTIFY:
            if (!synthetic)
                unmanage(event_as<xcb_destroy_notify_event_t>(event).window, false);
            break;
        case XCB_REPARENT_NOTIFY:
            if (auto const& reparent = event_as<xcb_reparent_notify_event_t>(event);
                !synthetic && reparent.parent != conn_.screen()->root)
                unmanage(reparent.window, false);
            break;
        case XCB_ENTER_NOTIFY:
            if (auto const& e = event_as<xcb_enter_notify_event_t>(event); e.event == conn_.screen()->root
                || (e.mode == XCB_NOTIFY_MODE_NORMAL && e.detail != XCB_NOTIFY_DETAIL_INFERIOR))
                state_.hover(e.event, e.root_x, e.root_y);
            break;
        case XCB_MOTION_NOTIFY:
            return handle_motion_notify(event_as<xcb_motion_notify_event_t>(event));
        case XCB_BUTTON_PRESS:
            return handle_button_press(event_as<xcb_button_press_event_t>(event));
        case XCB_BUTTON_RELEASE:
        {
            auto const& release = event_as<xcb_button_release_event_t>(event);
            return state_.release(release.root_x, release.root_y, release.detail);
        }
        case XCB_KEY_PRESS:
            return handle_key_press(event_as<xcb_key_press_event_t>(event));
        case XCB_CLIENT_MESSAGE:
            return handle_client_message(event_as<xcb_client_message_event_t>(event));
        case XCB_CONFIGURE_REQUEST:
        {
            auto const& e = event_as<xcb_configure_request_event_t>(event);
            // Every processed request of a managed client gets one acknowledgement.
            if (state_.find(e.window))
            {
                owed_.configure = e.window;
                return state_.configure_request(e.window, geometry_request(e.value_mask, e.x, e.y, e.width, e.height));
            }
            // Unmanaged windows and fixtures are configured as requested.
            xcb_configure_window_value_list_t values{ e.x,       e.y,         e.width, e.height, e.border_width,
                                                      e.sibling, e.stack_mode };
            xcb_configure_window_aux(conn_.get(), e.window, e.value_mask, &values);
            owed_.restack |= (e.value_mask & XCB_CONFIG_WINDOW_STACK_MODE) != 0;
            break;
        }
        case XCB_PROPERTY_NOTIFY:
            return handle_property_notify(event_as<xcb_property_notify_event_t>(event));
        // A changed keyboard mapping moves keysyms to other keycodes; refreshing
        // reports whether it was one.
        case XCB_MAPPING_NOTIFY:
        {
            auto mapping = event_as<xcb_mapping_notify_event_t>(event);
            if (xcb_refresh_keyboard_mapping(conn_.keysyms(), &mapping))
                grab_keys();
            break;
        }
        case XCB_SELECTION_CLEAR:
            if (event_as<xcb_selection_clear_event_t>(event).selection == ewmh_.atoms.wm_s0)
            {
                LWM_LOG_INFO("Stopping: WM_S0 ownership transferred to another manager");
                stop_ = RunResult::Exit;
            }
            break;
    }
}

// X resources follow the role State chose; observation already selected its
// events. Mapping is observed, not inferred from the admission path.
void WindowManager::manage(WindowObservation const& observed)
{
    auto window = observed.id;
    if (!state_.find(window))
    {
        // Fixtures and popups keep their own geometry, so they map at once. A fixture
        // is tracked until it withdraws; a popup keeps nothing of LWM's.
        auto const* fixture = state_.find_fixture(window);
        if (!fixture)
            release_window(window);
        // Desktops start below every sibling, not just below managed clients.
        if (uint32_t below = XCB_STACK_MODE_BELOW; fixture && fixture->role == WindowRole::Desktop)
            xcb_configure_window(conn_.get(), window, XCB_CONFIG_WINDOW_STACK_MODE, &below);
        if (!observed.mapped)
            xcb_map_window(conn_.get(), window);
        return;
    }
    // Seed publication with what the window already carries.
    auto& output = outputs_[window];
    output.mapped = observed.mapped;
    output.urgent = observed.urgent;
    xcb_grab_button(
        conn_.get(),
        0,
        window,
        XCB_EVENT_MASK_BUTTON_PRESS,
        XCB_GRAB_MODE_SYNC,
        XCB_GRAB_MODE_ASYNC,
        XCB_NONE,
        XCB_NONE,
        XCB_BUTTON_INDEX_ANY,
        XCB_MOD_MASK_ANY
    );
    xcb_ewmh_set_frame_extents(ewmh_.get(), window, 0, 0, 0, 0);
}

// Pointer and keyboard

void WindowManager::handle_motion_notify(xcb_motion_notify_event_t const& e)
{
    if (state_.drag())
    {
        state_.drag_to(e.root_x, e.root_y);
        return;
    }
    // Root motion names the child under the pointer. Moving within a managed
    // window re-establishes focus after another window took it.
    xcb_window_t under = e.event == conn_.screen()->root && e.child != XCB_NONE ? e.child : e.event;
    if (!state_.find(under))
    {
        auto hit = state_.split_at(e.root_x, e.root_y);
        set_root_cursor(hit ? split_cursor(*hit) : cursor_default_);
    }
    state_.hover(under, e.root_x, e.root_y);
}

// Managed windows use a passive SYNC grab for click-to-focus, which a consumed
// press releases and an ordinary click replays. Modifier bindings are
// interpreted here because ReplayPointer skips ancestor grabs such as the
// root grabs installed by grab_buttons().
void WindowManager::handle_button_press(xcb_button_press_event_t const& e)
{
    xcb_window_t root = conn_.screen()->root;
    bool from_window_grab = e.event != root;
    xcb_window_t target = from_window_grab ? e.event : e.child;
    auto [consumed, interaction, action, subject] = state_.press(target, e.root_x, e.root_y, e.detail, e.state, e.time);
    if (from_window_grab)
        xcb_allow_events(conn_.get(), consumed ? XCB_ALLOW_ASYNC_POINTER : XCB_ALLOW_REPLAY_POINTER, e.time);
    if (interaction)
        begin_interaction(*interaction, e.root_x, e.root_y, e.detail);
    if (action)
        if (auto result = execute(*action, "mousebind", subject); !result)
            LWM_LOG_DEBUG("Mouse action failed: button={} error={}", e.detail, result.error());
}

bool WindowManager::release_pointer()
{
    if (!std::exchange(pointer_grabbed_, false))
        return false;
    xcb_ungrab_pointer(conn_.get(), XCB_CURRENT_TIME);
    set_root_cursor(cursor_default_);
    return true;
}

// Domain changes start only after the grab succeeds; completion releases it
// once State no longer has a drag. A stopping WM begins none: the shutdown drain
// must not take a pointer grab that outlives exec, nor a split drag's server grab.
void WindowManager::begin_interaction(State::Interaction const& interaction, int16_t x, int16_t y, uint8_t button)
{
    if (stop_)
        return;
    // A drag that ended earlier in this operation may still hold the grab.
    release_pointer();
    auto const* split = std::get_if<State::SplitHit>(&interaction);
    auto grab = reply(xcb_grab_pointer_reply(
        conn_.get(),
        xcb_grab_pointer(
            conn_.get(),
            0,
            conn_.screen()->root,
            XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
            XCB_GRAB_MODE_ASYNC,
            XCB_GRAB_MODE_ASYNC,
            XCB_NONE,
            split ? split_cursor(*split) : XCB_NONE,
            XCB_CURRENT_TIME
        ),
        nullptr
    ));
    pointer_grabbed_ = grab && grab->status == XCB_GRAB_STATUS_SUCCESS;
    if (pointer_grabbed_)
        state_.begin_drag(interaction, x, y, button);
}

xcb_cursor_t WindowManager::split_cursor(State::SplitHit const& split) const
{
    return split.hit.direction == SplitDirection::Horizontal ? cursor_resize_h_ : cursor_resize_v_;
}

void WindowManager::handle_key_press(xcb_key_press_event_t const& e)
{
    xcb_keysym_t keysym = xcb_key_press_lookup_keysym(conn_.keysyms(), const_cast<xcb_key_press_event_t*>(&e), 0);
    auto const& keybinds = config().keybinds;
    auto binding = keybinds.find({ binding_modifiers(e.state), keysym });
    if (binding == keybinds.end())
    {
        LWM_LOG_TRACE("Key unbound: keysym={:#x} modifiers={:#x}", keysym, e.state);
        return;
    }
    // Executing may reload and replace the configuration that owns the binding.
    Action action = binding->second;
    LWM_LOG_TRACE("Key action: keysym={:#x} modifiers={:#x}", keysym, e.state);
    if (auto result = execute(action, "keybind", state_.active_window()); !result)
        LWM_LOG_DEBUG("Key action failed: keysym={:#x} error={}", keysym, result.error());
}

// Client messages

void WindowManager::answer_property(xcb_window_t window, xcb_atom_t property)
{
    outputs_.at(window).properties.erase(property);
    owed_.republish = true;
}

void WindowManager::handle_client_message(xcb_client_message_event_t const& e)
{
    auto* ewmh = ewmh_.get();
    auto const* client = state_.find(e.window);
    auto const& data = e.data.data32;
    if (e.type == ewmh_.atoms.lwm_command && e.window == wm_window_)
        handle_command(data[0]);
    // Only managed windows can be closed; LWM's own windows are never targets.
    else if (e.type == ewmh->_NET_CLOSE_WINDOW && (client || state_.find_fixture(e.window)))
        close_window(e.window);
    else if (e.type == ewmh->_NET_WM_FULLSCREEN_MONITORS && client)
    {
        answer_property(e.window, e.type);
        owed_.configure = e.window;
        state_.fullscreen_monitors(e.window, FullscreenMonitors{ data[0], data[1], data[2], data[3] });
    }
    else if (e.type == ewmh->_NET_WM_STATE && client)
    {
        answer_property(e.window, e.type);
        if (data[0] <= XCB_EWMH_WM_STATE_TOGGLE)
            state_.request_states(e.window, static_cast<StateChange>(data[0]), ewmh_.states({ data + 1, 2 }));
    }
    // WM_CHANGE_STATE is answered with the WM_STATE State decides.
    else if (e.type == ewmh_.atoms.wm_change_state && (client || state_.find_fixture(e.window)))
        answer_property(e.window, ewmh_.atoms.wm_state);
    else if (e.type == ewmh->_NET_CURRENT_DESKTOP)
    {
        LWM_LOG_DEBUG("_NET_CURRENT_DESKTOP request: desktop={}", data[0]);
        state_.switch_desktop(data[0]);
    }
    else if (e.type == ewmh->_NET_ACTIVE_WINDOW)
    {
        LWM_LOG_DEBUG("_NET_ACTIVE_WINDOW request: window={:#x} source={}", e.window, data[0]);
        bool application = data[0] == XCB_EWMH_CLIENT_SOURCE_TYPE_NORMAL;
        // The active client's user time is read only when State would compare it.
        bool competes = state_.activation_competes(e.window, application);
        auto active_time = competes ? read_user_time(state_.active_window()) : 0;
        state_.request_activation(e.window, application, data[1], active_time);
    }
    else if (e.type == ewmh->_NET_WM_DESKTOP)
    {
        LWM_LOG_DEBUG("_NET_WM_DESKTOP request: window={:#x} desktop={}", e.window, data[0]);
        state_.request_desktop(e.window, data[0]);
    }
    else if (e.type == ewmh->_NET_REQUEST_FRAME_EXTENTS)
        xcb_ewmh_set_frame_extents(ewmh_.get(), e.window, 0, 0, 0, 0);
    else if (e.type == ewmh->_NET_MOVERESIZE_WINDOW && client)
    {
        // ConfigureWindow's geometry bits, eight bits higher.
        owed_.configure = e.window;
        auto request = geometry_request(data[0] >> 8, static_cast<int32_t>(data[1]), static_cast<int32_t>(data[2]), data[3], data[4]);
        state_.moveresize_request(e.window, request);
    }
    else if (e.type == ewmh->_NET_WM_MOVERESIZE)
        handle_wm_moveresize(e);
    // Managed clients keep LWM's global order. Other windows are restacked as
    // requested, after which LWM reasserts managed ordering.
    else if (e.type == ewmh->_NET_RESTACK_WINDOW)
    {
        owed_.restack = true;
        if (client)
            return;
        xcb_configure_window_value_list_t values{ .sibling = data[1], .stack_mode = data[2] };
        uint16_t mask = XCB_CONFIG_WINDOW_STACK_MODE | (values.sibling != XCB_NONE ? XCB_CONFIG_WINDOW_SIBLING : 0);
        xcb_configure_window_aux(conn_.get(), e.window, mask, &values);
    }
}

void WindowManager::handle_wm_moveresize(xcb_client_message_event_t const& e)
{
    uint32_t direction = e.data.data32[2];
    if (direction == XCB_EWMH_WM_MOVERESIZE_CANCEL)
        return state_.cancel_moveresize(e.window);
    if (direction > XCB_EWMH_WM_MOVERESIZE_MOVE || e.data.data32[3] > 255)
        return;
    using Edge = floating::ResizeEdge;
    static constexpr Edge edges[] = { Edge::Top | Edge::Left,     Edge::Top,    Edge::Top | Edge::Right,
                                      Edge::Right,                Edge::Bottom | Edge::Right,
                                      Edge::Bottom,               Edge::Bottom | Edge::Left,
                                      Edge::Left,                 Edge::None };
    if (auto interaction = state_.moveresize(e.window, edges[direction]))
        begin_interaction(
            *interaction,
            geometry_coordinate(static_cast<int32_t>(e.data.data32[0])),
            geometry_coordinate(static_cast<int32_t>(e.data.data32[1])),
            static_cast<uint8_t>(e.data.data32[3])
        );
}

} // namespace lwm
