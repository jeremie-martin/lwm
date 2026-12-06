#include "lwm/core/xproperty.hpp"
#include "lwm/core/invariants.hpp"
#include "lwm/core/classification.hpp"
#include "lwm/core/log.hpp"
#include "lwm/core/stacking.hpp"
#include "wm.hpp"
#include <algorithm>
#include <ranges>
#include <xcb/xcb_icccm.h>

namespace lwm {

// Resolve domain consequences before freezing State; publication only reads it.
// Compare complete projections with prior output, so mutations need no change lists.
void WindowManager::complete_transition()
{
    bool obligations =
        !configure_replies_.empty() || !property_replies_.empty() || restack_requested_ || republish_properties_;
    if (!obligations && state_.revision() == published_revision_)
        return;

    // Inputs and domain resolution; State may still change.
    auto focus_request = state_.settle(last_input_time_);
    bool released = !state_.drag() && release_pointer();
    auto fullscreen = state_.fullscreen_visibility();
    // Root properties derive from State alone; obligations without a revision leave them.
    bool revised = std::exchange(published_revision_, state_.revision()) != state_.revision();

    // An owed answer is written even when the published value is unchanged.
    for (auto const& key : property_replies_)
        properties_.erase(key);

    // Publication reads a frozen model.
    state_.freeze();
    auto clients = state_.project(fullscreen);
    bool moved = publish_clients(clients);
    if (focus_request)
    {
        commit_focus();
        // Explicit focus reasserts the focused state even if a client rewrote it.
        properties_.erase({ state_.active_window(), ewmh_.get()->_NET_WM_STATE });
    }
    // The tree query rides on the shared-state round trip.
    auto stacking = request_stacking(fullscreen, focus_request);
    StateUpdates states;
    for (auto const& projected : clients)
        publish_properties(*projected.client, outputs_.at(projected.client->id), states);
    publish_states(states);
    publish_fixtures();
    if (revised)
        publish_root();
    auto restacked = stacking ? restack(*stacking) : std::nullopt;
    auto withdrawn = withdraw_removed();
    // One round trip after every move collects the crossings it caused and any
    // property a withdrawn client rewrote.
    bool drain = !state_.drag() && (released || moved || restacked);
    if (drain || !withdrawn.empty())
        sync_events();
    forget_withdrawn(withdrawn);
    // Drop crossings so stale pointer focus cannot override the result. A restack
    // alone leaves the crossings the pointer made before it.
    if (drain)
        std::erase_if(deferred_events_, [since = released || moved ? std::nullopt : restacked](auto const& event)
        {
            uint8_t type = event.response_type & ~0x80;
            return (type == XCB_ENTER_NOTIFY || type == XCB_LEAVE_NOTIFY || type == XCB_MOTION_NOTIFY)
                && (!since || static_cast<int32_t>(event.full_sequence - *since) >= 0);
        });
    conn_.flush();
    state_.thaw();

    configure_replies_.clear();
    property_replies_.clear();
    restack_requested_ = false;
    republish_properties_ = false;
    LWM_ASSERT_INVARIANTS(state_);
}

// Client publication

// Clients stay mapped. Hiding moves the last submitted rectangle, or the one State
// would present, to the largest X coordinate: right of the root whatever its size,
// without a resize the toolkit could answer. Synthetic notifications, hiding's too,
// report the rectangle State presents when shown, so a toolkit tracking its position
// never takes the hiding place for its own. Returns whether anything moved under the pointer.
bool WindowManager::publish_clients(std::vector<State::Projected> const& clients)
{
    bool moved = false;
    // Keep a split resize's configure requests together on the server.
    auto const& drag = state_.drag();
    bool resizing_tiles = drag && std::holds_alternative<State::SplitDrag>(drag->operation);
    if (resizing_tiles)
        xcb_grab_server(conn_.get());
    for (auto const& [client, presentation] : clients)
    {
        auto& output = outputs_[client->id];
        auto target = presentation;
        if (!target)
        {
            target = output.presentation ? *output.presentation : state_.presentation(*client);
            target->geometry.x = INT16_MAX;
        }
        bool written = write_geometry(client->id, output, *target);
        if (configure_replies_.erase(client->id) || written)
            send_configure_notify(client->id, presentation ? *presentation : state_.presentation(*client));
        moved |= written;
    }
    if (resizing_tiles)
        xcb_ungrab_server(conn_.get());
    for (auto const& projected : clients)
        if (auto& output = outputs_.at(projected.client->id); !output.mapped)
        {
            xcb_map_window(conn_.get(), projected.client->id);
            output.mapped = true;
            moved = true;
        }
    return moved;
}

// Owns submitted server rectangles; completion acknowledges visible geometry.
// An unchanged rectangle and border are skipped.
bool WindowManager::write_geometry(xcb_window_t window, Output& output, State::Presentation const& presentation)
{
    if (output.presentation == presentation)
        return false;
    auto [geometry, border] = presentation;
    LWM_LOG_TRACE(
        "Geometry submitted: window={:#x} x={} y={} width={} height={} border={}",
        window,
        geometry.x,
        geometry.y,
        geometry.width,
        geometry.height,
        border
    );
    output.presentation = presentation;
    uint32_t values[] = { static_cast<uint32_t>(geometry.x),
                          static_cast<uint32_t>(geometry.y),
                          geometry.width,
                          geometry.height,
                          border };
    xcb_configure_window(
        conn_.get(),
        window,
        XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT
            | XCB_CONFIG_WINDOW_BORDER_WIDTH,
        values
    );
    return true;
}

void WindowManager::send_configure_notify(xcb_window_t window, State::Presentation const& presentation)
{
    auto [geometry, border] = presentation;
    xcb_configure_notify_event_t event{ };
    event.response_type = XCB_CONFIGURE_NOTIFY;
    event.event = window;
    event.window = window;
    event.x = geometry.x;
    event.y = geometry.y;
    event.width = geometry.width;
    event.height = geometry.height;
    event.border_width = static_cast<uint16_t>(border);
    xcb_send_event(conn_.get(), 0, window, XCB_EVENT_MASK_STRUCTURE_NOTIFY, reinterpret_cast<char*>(&event));
}

// Writes a property unless the same bytes were last written there; nullopt deletes it.
bool WindowManager::publish(
    xcb_window_t window, xcb_atom_t property, xcb_atom_t type, uint8_t format, std::optional<std::string_view> bytes
)
{
    auto [it, inserted] = properties_.try_emplace({ window, property });
    auto const& previous = std::get<std::optional<std::string>>(it->second.value);
    if (!inserted && (previous && bytes ? *previous == *bytes : !previous && !bytes))
        return false;
    auto sequence = write_property(window, property, type, format, bytes);
    if (!sequence)
    {
        if (inserted)
            properties_.erase(it);
        return false;
    }
    it->second = { bytes ? std::optional<std::string>{ *bytes } : std::nullopt, *sequence };
    return true;
}

// Size validation and submission have one owner for plain and shared properties.
std::optional<uint32_t> WindowManager::write_property(
    xcb_window_t window,
    xcb_atom_t property,
    xcb_atom_t type,
    uint8_t format,
    std::optional<std::string_view> bytes
)
{
    if (bytes && !conn_.fits_property(bytes->size()))
    {
        LWM_LOG_WARN_LIMIT(
            std::chrono::seconds(5),
            "Property too large to publish: window={:#x} bytes={}",
            window,
            bytes->size()
        );
        return std::nullopt;
    }
    if (bytes)
        return xcb_change_property(
            conn_.get(), XCB_PROP_MODE_REPLACE, window, property, type, format, bytes->size() * 8 / format, bytes->data()
        ).sequence;
    return xcb_delete_property(conn_.get(), window, property).sequence;
}

bool WindowManager::publish(xcb_window_t window, xcb_atom_t property, xcb_atom_t type, std::span<uint32_t const> words)
{
    return publish(
        window,
        property,
        type,
        32,
        std::string_view(reinterpret_cast<char const*>(words.data()), words.size_bytes())
    );
}

bool WindowManager::states_current(Client const& client) const
{
    auto it = properties_.find({ client.id, ewmh_.get()->_NET_WM_STATE });
    auto* cached = it == properties_.end() ? nullptr : std::get_if<WindowStates>(&it->second.value);
    return cached && *cached == published_states(client, client.id == state_.active_window());
}

// Shared properties are read in a batch. Cache only owned values, after observing
// the desired value or submitting it; foreign atoms never enter the cache.
void WindowManager::publish_states(StateUpdates const& updates)
{
    auto property = ewmh_.get()->_NET_WM_STATE;
    std::vector<xcb_get_property_cookie_t> cookies;
    for (auto const& [window, enabled] : updates)
        cookies.push_back(xproperty::request(conn_.get(), window, property, XCB_ATOM_ATOM, UINT32_MAX));
    for (size_t i = 0; i < updates.size(); ++i)
    {
        auto [window, enabled] = updates[i];
        auto reply = xproperty::receive(conn_.get(), cookies[i]);
        auto previous = xproperty::words(reply, XCB_ATOM_ATOM);
        auto atoms = ewmh_.merge_states(previous, enabled);
        auto bytes = atoms.empty()
            ? std::nullopt
            : std::optional<std::string_view>{
                  { reinterpret_cast<char const*>(atoms.data()), atoms.size() * sizeof(xcb_atom_t) }
        };
        auto sequence = std::ranges::equal(atoms, previous) && !property_replies_.contains({ window, property })
            ? std::optional{ cookies[i].sequence }
            : write_property(window, property, XCB_ATOM_ATOM, 32, bytes);
        if (sequence)
            properties_[{ window, property }] = { ewmh_.states(atoms), *sequence };
    }
}

// Per-window properties.
void WindowManager::publish_properties(Client const& client, Output& output, StateUpdates& updates)
{
    auto* e = ewmh_.get();
    xcb_window_t id = client.id;
    if (auto color = state_.border_color(client); output.border_color != color)
    {
        xcb_change_window_attributes(conn_.get(), id, XCB_CW_BORDER_PIXEL, &color);
        output.border_color = color;
    }
    if (output.urgent != client.urgency.active())
        publish_urgency(client, output);
    uint32_t const desktop[] = { client.sticky ? STICKY_DESKTOP : state_.desktop_index(client.monitor, client.workspace) };
    publish(id, e->_NET_WM_DESKTOP, XCB_ATOM_CARDINAL, desktop);
    uint32_t const wm_state[] = { client.iconic ? XCB_ICCCM_WM_STATE_ICONIC : XCB_ICCCM_WM_STATE_NORMAL, 0 };
    publish(id, atoms_.wm_state, atoms_.wm_state, wm_state);
    // Floating clients add the trailing move and resize actions.
    xcb_atom_t const actions[] = { e->_NET_WM_ACTION_CLOSE,         e->_NET_WM_ACTION_CHANGE_DESKTOP,
                                   e->_NET_WM_ACTION_STICK,         e->_NET_WM_ACTION_FULLSCREEN,
                                   e->_NET_WM_ACTION_ABOVE,         e->_NET_WM_ACTION_BELOW,
                                   e->_NET_WM_ACTION_MAXIMIZE_VERT, e->_NET_WM_ACTION_MAXIMIZE_HORZ,
                                   e->_NET_WM_ACTION_MOVE,          e->_NET_WM_ACTION_RESIZE };
    auto allowed = std::span(actions).first(!client.tiled() ? 10 : 8);
    publish(id, e->_NET_WM_ALLOWED_ACTIONS, XCB_ATOM_ATOM, allowed);
    publish(id, atoms_.lwm_window_class, e->UTF8_STRING, 8, client_kind_str(client));
    if (auto const& m = client.fullscreen_monitors)
    {
        uint32_t const indices[] = { m->top, m->bottom, m->left, m->right };
        publish(id, e->_NET_WM_FULLSCREEN_MONITORS, XCB_ATOM_CARDINAL, indices);
    }
    else
        publish(id, e->_NET_WM_FULLSCREEN_MONITORS, XCB_ATOM_CARDINAL, 32, std::nullopt);
    if (!states_current(client))
        updates.emplace_back(id, published_states(client, id == state_.active_window()));
}

// Mirrors urgency into ICCCM WM_HINTS for panels that read it.
void WindowManager::publish_urgency(Client const& client, Output& output)
{
    // Panels use client-list changes to refresh urgency, even when the hint already matches.
    properties_.erase({ conn_.screen()->root, ewmh_.get()->_NET_CLIENT_LIST });
    bool urgent = client.urgency.active();
    output.urgent = urgent;
    xcb_icccm_wm_hints_t hints{ };
    bool present =
        xcb_icccm_get_wm_hints_reply(conn_.get(), xcb_icccm_get_wm_hints(conn_.get(), client.id), &hints, nullptr);
    if ((!present && !urgent) || (xcb_icccm_wm_hints_get_urgency(&hints) != 0) == urgent)
        return;
    if (urgent)
        xcb_icccm_wm_hints_set_urgency(&hints);
    else
        hints.flags &= ~XCB_ICCCM_WM_HINT_X_URGENCY;
    xcb_icccm_set_wm_hints(conn_.get(), client.id, &hints);
}

void WindowManager::publish_fixtures()
{
    for (auto const& [id, fixture] : state_.fixtures())
    {
        uint32_t const wm_state[] = { XCB_ICCCM_WM_STATE_NORMAL, 0 };
        publish(id, atoms_.wm_state, atoms_.wm_state, wm_state);
        publish(id, atoms_.lwm_window_class, ewmh_.get()->UTF8_STRING, 8, fixture_role_str(fixture.role));
        if (auto& output = outputs_[id]; !output.mapped)
        {
            xcb_map_window(conn_.get(), id);
            output.mapped = true;
        }
    }
}

// Request timestamps arbitrate in State; X ignores focus older than its last focus
// change, so execution uses the current time. A WM_TAKE_FOCUS client redirects focus
// with the time it receives, which must match the direct focus.
void WindowManager::commit_focus()
{
    // Explicit same-window focus still reasserts input focus and WM_TAKE_FOCUS.
    auto const* client = state_.find(state_.active_window());
    uint32_t time = client && client->supports_take_focus ? server_time() : XCB_CURRENT_TIME;
    // Direct focus first, so the client's answer to WM_TAKE_FOCUS comes after it.
    xcb_set_input_focus(conn_.get(), XCB_INPUT_FOCUS_POINTER_ROOT, client ? client->id : conn_.screen()->root, time);
    if (time != XCB_CURRENT_TIME)
        send_message(conn_.get(), client->id, ewmh_.get()->WM_PROTOCOLS, XCB_EVENT_MASK_NO_EVENT,
                     { .data32 = { atoms_.wm_take_focus, time } });
}

// Root publication

void WindowManager::publish_root()
{
    auto* e = ewmh_.get();
    xcb_window_t root = conn_.screen()->root;
    publish(root, e->_NET_CLIENT_LIST, XCB_ATOM_WINDOW, state_.registered_windows());

    // Monitor-major flat desktops. Workareas and viewports are relative to the
    // origin of the combined monitor bounds.
    auto const& monitors = state_.monitors();
    auto desktop = *bounds(monitors | std::views::transform(&Monitor::geometry));
    std::string names;
    std::vector<uint32_t> viewports, workareas;
    for (auto const& m : monitors)
    {
        Geometry area = state_.working_area(m);
        for (auto const& name : config().workspaces)
        {
            names.append(name).push_back('\0');
            viewports.insert(viewports.end(), { static_cast<uint32_t>(std::max(0, m.geometry.x - desktop.x)),
                                                static_cast<uint32_t>(std::max(0, m.geometry.y - desktop.y)) });
            workareas.insert(workareas.end(), { static_cast<uint32_t>(std::clamp(area.x - desktop.x, 0, INT16_MAX)),
                                                static_cast<uint32_t>(std::clamp(area.y - desktop.y, 0, INT16_MAX)),
                                                area.width,
                                                area.height });
        }
    }
    auto const& focused = monitors[state_.focused_monitor()];
    uint32_t const count[] = { static_cast<uint32_t>(monitors.size() * config().workspaces.size()) };
    uint32_t const size[] = { desktop.width, desktop.height };
    uint32_t const current[] = { state_.desktop_index(state_.focused_monitor(), focused.current_workspace) };
    uint32_t const active[] = { state_.active_window() };
    publish(root, e->_NET_NUMBER_OF_DESKTOPS, XCB_ATOM_CARDINAL, count);
    publish(root, e->_NET_DESKTOP_NAMES, e->UTF8_STRING, 8, names);
    publish(root, e->_NET_DESKTOP_GEOMETRY, XCB_ATOM_CARDINAL, size);
    publish(root, e->_NET_DESKTOP_VIEWPORT, XCB_ATOM_CARDINAL, viewports);
    publish(root, e->_NET_WORKAREA, XCB_ATOM_CARDINAL, workareas);
    publish(root, e->_NET_CURRENT_DESKTOP, XCB_ATOM_CARDINAL, current);
    publish(root, e->_NET_ACTIVE_WINDOW, XCB_ATOM_WINDOW, active);
    // Drags change geometry, which the exposed state omits, every motion; the
    // completion that ends a drag publishes its monitor or ratio outcome.
    if (!state_.drag())
        publish(wm_window_, atoms_.lwm_state, e->UTF8_STRING, 8, state_json());
}

// A changed desired order, a forwarded restack, or an explicit focus request
// queries the tree to repair the server order, including external restacks.
// Other operations leave an unchanged order alone.
std::optional<WindowManager::StackingRepair>
WindowManager::request_stacking(State::FullscreenVisibility const& fullscreen, bool reassert)
{
    auto order = stacking::compute_order(state_, fullscreen);
    auto root = conn_.screen()->root;
    if (!publish(root, ewmh_.get()->_NET_CLIENT_LIST_STACKING, XCB_ATOM_WINDOW, order) && !restack_requested_ && !reassert)
        return std::nullopt;
    if (order.size() < 2)
        return std::nullopt;
    return StackingRepair{ std::move(order), xcb_query_tree(conn_.get(), root) };
}

// Returns the first restack's request sequence, if any.
std::optional<uint32_t> WindowManager::restack(StackingRepair const& repair)
{
    std::optional<uint32_t> first;
    for (auto const& move : stacking::plan_moves(root_children(repair.tree), repair.order))
    {
        uint32_t values[] = { move.sibling, move.mode };
        auto request = xcb_configure_window(
            conn_.get(), move.window, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, values);
        first = first.value_or(request.sequence);
    }
    return first;
}

// Withdrawal restores the model rectangle so a remap keeps it. A client reparented
// away reports that with the unmap, and its new parent would take the rectangle.
void WindowManager::restore_withdrawn(xcb_window_t window, State::Presentation const& presentation)
{
    auto& output = outputs_[window];
    if (output.presentation == presentation)
        return;
    auto* c = conn_.get();
    auto tree = reply(xcb_query_tree_reply(c, xcb_query_tree(c, window), nullptr));
    if (tree && tree->parent == conn_.screen()->root)
        write_geometry(window, output, presentation);
}

// Unmanaged windows are withdrawn: WM_STATE says so, and LWM releases the window's
// click-to-focus grab and its event selection, which no longer serve it. Returns
// the withdrawn windows.
std::vector<xcb_window_t> WindowManager::withdraw_removed()
{
    std::vector<xcb_window_t> removed;
    for (auto const& [window, output] : outputs_)
        if (!state_.find(window) && !state_.find_fixture(window))
            removed.push_back(window);
    for (auto window : removed)
    {
        uint32_t const withdrawn[] = { XCB_ICCCM_WM_STATE_WITHDRAWN, 0 };
        publish(window, atoms_.wm_state, atoms_.wm_state, withdrawn);
        release_window(window);
    }
    return removed;
}

void WindowManager::release_window(xcb_window_t window)
{
    uint32_t const no_events = XCB_EVENT_MASK_NO_EVENT;
    xcb_ungrab_button(conn_.get(), XCB_BUTTON_INDEX_ANY, window, XCB_MOD_MASK_ANY);
    xcb_change_window_attributes(conn_.get(), window, XCB_CW_EVENT_MASK, &no_events);
}

// After a round trip, LWM deletes the EWMH state and desktop it published. A client
// may already have rewritten either for its next map, as toolkits do when hiding and
// showing at once; a queued notification of that change keeps it. The notification
// of LWM's own write carries that write's sequence, so it does not count.
void WindowManager::forget_withdrawn(std::span<xcb_window_t const> windows)
{
    auto* e = ewmh_.get();
    for (auto window : windows)
    {
        for (auto atom : { e->_NET_WM_STATE, e->_NET_WM_DESKTOP })
            if (auto it = properties_.find({ window, atom }); it != properties_.end()
                && std::ranges::none_of(deferred_events_, [&](auto const& event)
                {
                    auto const& notify = reinterpret_cast<xcb_property_notify_event_t const&>(event);
                    return event.response_type == XCB_PROPERTY_NOTIFY && notify.window == window && notify.atom == atom
                        && static_cast<int32_t>(event.full_sequence - it->second.sequence) > 0;
                }))
                xcb_delete_property(conn_.get(), window, atom);
        properties_.erase(properties_.lower_bound({ window, 0 }), properties_.upper_bound({ window, UINT32_MAX }));
        outputs_.erase(window);
    }
}

} // namespace lwm
