// X reads are pipelined across each batch. Property observation always starts
// with subscription; single-property updates reuse the same decoders.

#include "lwm/core/xproperty.hpp"
#include "wm.hpp"
#include <algorithm>
#include <xcb/xcb_icccm.h>

namespace lwm {

namespace {

using xproperty::request;
using xproperty::scalar;

// Titles are display metadata: a bounded prefix of either encoding.
std::optional<std::string> text(xcb_connection_t* conn, xcb_get_property_cookie_t cookie, xcb_atom_t type)
{
    auto reply = xproperty::receive(conn, cookie);
    if (!reply || reply->type != type || reply->format != 8 || xcb_get_property_value_length(reply.get()) == 0)
        return std::nullopt;
    return std::string(static_cast<char const*>(xcb_get_property_value(reply.get())), xcb_get_property_value_length(reply.get()));
}

constexpr uint32_t kTitleLimit = 1024;
constexpr char const* kUntitled = "Unnamed";

// Instance and class are NUL-separated within the value; a malformed value never
// reads past it, which libxcb-icccm's decoder does for empty or unterminated ones.
std::pair<std::string, std::string> wm_class(xcb_connection_t* conn, xcb_get_property_cookie_t cookie)
{
    auto bytes = text(conn, cookie, XCB_ATOM_STRING).value_or("");
    std::string_view value(bytes);
    auto instance = value.substr(0, value.find('\0'));
    auto name = value.substr(std::min(value.size(), instance.size() + 1));
    return { std::string(instance), std::string(name.substr(0, name.find('\0'))) };
}

xcb_window_t window_value(xcb_connection_t* conn, xcb_get_property_cookie_t cookie)
{
    return scalar(conn, cookie, XCB_ATOM_WINDOW).value_or(XCB_NONE);
}

struct Hints
{
    bool accepts_input = true; // Missing hints mean input is accepted
    bool urgent = false;
};

Hints hints(xcb_connection_t* conn, xcb_get_property_cookie_t cookie)
{
    xcb_icccm_wm_hints_t reply{ };
    if (!xcb_icccm_get_wm_hints_reply(conn, cookie, &reply, nullptr))
        return { };
    return { !(reply.flags & XCB_ICCCM_WM_HINT_INPUT) || reply.input, xcb_icccm_wm_hints_get_urgency(&reply) != 0 };
}

// Nonpositive sizes keep the current extent; oversized ones saturate. Hints count
// only when the property holds flags, position and size; libxcb-icccm would leave
// the fields of a truncated property unset.
SizeHints size_hints(xcb_connection_t* conn, xcb_get_property_cookie_t cookie)
{
    SizeHints result;
    auto reply = xproperty::receive(conn, cookie);
    auto words = xproperty::words(reply, XCB_ATOM_WM_SIZE_HINTS);
    if (words.size() < 5)
        return result;
    auto field = [&](size_t index) { return static_cast<int32_t>(words[index]); };
    std::pair position{ geometry_coordinate(field(1)), geometry_coordinate(field(2)) };
    if (words[0] & XCB_ICCCM_SIZE_HINT_US_POSITION)
        result.user_position = position;
    if (words[0] & XCB_ICCCM_SIZE_HINT_P_POSITION)
        result.program_position = position;
    if (words[0] & (XCB_ICCCM_SIZE_HINT_US_SIZE | XCB_ICCCM_SIZE_HINT_P_SIZE))
    {
        if (field(3) > 0)
            result.width = geometry_extent(field(3));
        if (field(4) > 0)
            result.height = geometry_extent(field(4));
    }
    return result;
}

xcb_get_property_cookie_t request_atoms(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t property)
{
    return request(conn, window, property, XCB_ATOM_ATOM, UINT32_MAX);
}

bool supports(xcb_connection_t* conn, xcb_get_property_cookie_t cookie, xcb_atom_t protocol)
{
    return std::ranges::contains(xproperty::words(xproperty::receive(conn, cookie), XCB_ATOM_ATOM), protocol);
}

struct StrutCookies
{
    xcb_get_property_cookie_t partial, legacy;
};

StrutCookies request_strut(xcb_connection_t* conn, xcb_ewmh_connection_t* ewmh, xcb_window_t window)
{
    return { request(conn, window, ewmh->_NET_WM_STRUT_PARTIAL, XCB_ATOM_CARDINAL, 12),
             request(conn, window, ewmh->_NET_WM_STRUT, XCB_ATOM_CARDINAL, 4) };
}

DockStrut strut(xcb_connection_t* conn, StrutCookies cookies)
{
    auto partial_reply = xproperty::receive(conn, cookies.partial);
    auto legacy_reply = xproperty::receive(conn, cookies.legacy);
    auto partial = xproperty::words(partial_reply, XCB_ATOM_CARDINAL);
    if (partial.size() == 12)
        return {
            { partial[0], partial[4], partial[5] },
            { partial[1], partial[6], partial[7] },
            { partial[2], partial[8], partial[9] },
            { partial[3], partial[10], partial[11] },
        };
    auto legacy = xproperty::words(legacy_reply, XCB_ATOM_CARDINAL);
    if (legacy.size() == 4)
        return { { legacy[0] }, { legacy[1] }, { legacy[2] }, { legacy[3] } };
    return { };
}

std::optional<Geometry> geometry(xcb_connection_t* conn, xcb_get_geometry_cookie_t cookie)
{
    auto reply = lwm::reply(xcb_get_geometry_reply(conn, cookie, nullptr));
    return reply ? std::optional{ Geometry{ reply->x, reply->y, reply->width, reply->height } } : std::nullopt;
}

// A transient's unmanaged parent anchors it only while viewable: a toolkit's unmapped
// leader or owner window has no meaningful rectangle, and the root names a group.
struct ParentCookies
{
    xcb_get_window_attributes_cookie_t attributes;
    xcb_get_geometry_cookie_t geometry;
};

std::optional<ParentCookies>
request_parent(xcb_connection_t* c, xcb_window_t root, State const& state, xcb_window_t parent)
{
    if (!parent || parent == root || state.find(parent))
        return std::nullopt;
    return ParentCookies{ xcb_get_window_attributes(c, parent), xcb_get_geometry(c, parent) };
}

std::optional<Geometry> parent_anchor(xcb_connection_t* conn, std::optional<ParentCookies> cookies)
{
    if (!cookies)
        return std::nullopt;
    auto attributes = lwm::reply(xcb_get_window_attributes_reply(conn, cookies->attributes, nullptr));
    auto frame = geometry(conn, cookies->geometry);
    return attributes && attributes->map_state == XCB_MAP_STATE_VIEWABLE ? frame : std::nullopt;
}

} // namespace

// Attributes gate admission, subscription precedes identity, and identity
// chooses the remaining reads. Each stage is pipelined across the batch.
std::vector<WindowObservation> WindowManager::observe(std::span<xcb_window_t const> windows, State::Admission const* adoption)
{
    auto* c = conn_.get();
    auto* e = ewmh_.get();
    // Allocate observations once. Later stages borrow them in place and
    // retain only the requests needed by each role.
    std::vector<WindowObservation> observed;
    observed.reserve(windows.size());
    struct Identity
    {
        xcb_get_property_cookie_t type, transient;
    };
    std::vector<Identity> identities;
    identities.reserve(windows.size());
    State::Admission live;
    auto const& admission = adoption ? *adoption : live;
    std::vector<xcb_get_window_attributes_cookie_t> attributes;
    attributes.reserve(windows.size());
    for (auto id : windows) attributes.push_back(xcb_get_window_attributes(c, id));

    for (auto [id, cookie] : std::views::zip(windows, attributes))
    {
        auto attr = reply(xcb_get_window_attributes_reply(c, cookie, nullptr));
        if (!attr || attr->override_redirect || (adoption && attr->map_state != XCB_MAP_STATE_VIEWABLE))
            continue;
        auto& w = observed.emplace_back();
        w.id = id;
        w.mapped = attr->map_state != XCB_MAP_STATE_UNMAPPED;
        uint32_t mask = attr->your_event_mask | kObservedWindowEventMask;
        xcb_change_window_attributes(c, id, XCB_CW_EVENT_MASK, &mask);
        identities.push_back(
            { request_atoms(c, id, e->_NET_WM_WINDOW_TYPE),
              request(c, id, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 1) }
        );
    }

    struct Properties
    {
        WindowObservation& window;
        std::optional<ParentCookies> parent;
        xcb_connection_t* c;
        xcb_ewmh_connection_t* e;
        xcb_get_geometry_cookie_t geometry = xcb_get_geometry(c, window.id);
        xcb_get_property_cookie_t net_name = request(c, window.id, e->_NET_WM_NAME, e->UTF8_STRING, kTitleLimit);
        xcb_get_property_cookie_t legacy_name = request(c, window.id, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, kTitleLimit);
        xcb_get_property_cookie_t wm_class = xcb_icccm_get_wm_class(c, window.id);
        xcb_get_property_cookie_t desktop = request(c, window.id, e->_NET_WM_DESKTOP, XCB_ATOM_CARDINAL, 1);
        xcb_get_property_cookie_t state = request_atoms(c, window.id, e->_NET_WM_STATE);
        xcb_get_property_cookie_t hints = xcb_icccm_get_wm_hints(c, window.id);
        xcb_get_property_cookie_t normal_hints = xcb_icccm_get_wm_normal_hints(c, window.id);
        xcb_get_property_cookie_t protocols = request_atoms(c, window.id, e->WM_PROTOCOLS);
        xcb_get_property_cookie_t fullscreen_monitors =
            request(c, window.id, e->_NET_WM_FULLSCREEN_MONITORS, XCB_ATOM_CARDINAL, 4);
    };
    std::vector<Properties> clients;
    clients.reserve(observed.size());
    std::vector<std::pair<WindowObservation*, StrutCookies>> docks;
    for (auto&& [w, identity] : std::views::zip(observed, identities))
    {
        w.type = ewmh_.window_type(xproperty::words(xproperty::receive(c, identity.type), XCB_ATOM_ATOM));
        w.transient_for = window_value(c, identity.transient);
        auto role = admission.role(w);
        if (role == WindowRole::Dock)
            docks.emplace_back(&w, request_strut(c, e, w.id));
        if (role == WindowRole::Client)
            clients.emplace_back(w, request_parent(c, conn_.screen()->root, state_, w.transient_for), c, e);
    }
    for (auto const& [dock, cookies] : docks) dock->strut = strut(c, cookies);
    for (auto const& cookie : clients)
    {
        auto& w = cookie.window;
        w.geometry = geometry(c, cookie.geometry);
        auto net = text(c, cookie.net_name, e->UTF8_STRING);
        auto legacy = text(c, cookie.legacy_name, XCB_ATOM_STRING);
        w.name = net ? std::move(*net) : std::move(legacy).value_or(kUntitled);
        std::tie(w.wm_class_name, w.wm_class) = wm_class(c, cookie.wm_class);
        w.desktop = scalar(c, cookie.desktop, XCB_ATOM_CARDINAL);
        w.states = ewmh_.states(xproperty::words(xproperty::receive(c, cookie.state), XCB_ATOM_ATOM));
        auto observed_hints = hints(c, cookie.hints);
        w.accepts_input = observed_hints.accepts_input;
        w.urgent = observed_hints.urgent;
        w.size_hints = size_hints(c, cookie.normal_hints);
        w.supports_take_focus = supports(c, cookie.protocols, atoms_.wm_take_focus);
        auto monitors_reply = xproperty::receive(c, cookie.fullscreen_monitors);
        if (auto monitors = xproperty::words(monitors_reply, XCB_ATOM_CARDINAL); monitors.size() == 4)
            w.fullscreen_monitors = FullscreenMonitors{ monitors[0], monitors[1], monitors[2], monitors[3] };
        w.unmanaged_parent = parent_anchor(c, cookie.parent);
    }
    return observed;
}

// Property updates read only the changed property, with the admission decoders.
void WindowManager::handle_property_notify(xcb_property_notify_event_t const& event)
{
    auto* c = conn_.get();
    auto* e = ewmh_.get();
    xcb_window_t window = event.window;
    xcb_atom_t atom = event.atom;
    if (state_.find_fixture(window))
    {
        if (atom == e->_NET_WM_STRUT || atom == e->_NET_WM_STRUT_PARTIAL)
            state_.reserve(window, strut(c, request_strut(c, e, window)));
        return;
    }
    auto const* client = state_.find(window);
    if (!client)
        return;
    if (atom == e->_NET_WM_NAME || atom == XCB_ATOM_WM_NAME)
    {
        // Title updates are frequent; the legacy name is read only when needed.
        auto net = text(c, request(c, window, e->_NET_WM_NAME, e->UTF8_STRING, kTitleLimit), e->UTF8_STRING);
        if (!net)
            net = text(c, request(c, window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, kTitleLimit), XCB_ATOM_STRING);
        state_.title(window, std::move(net).value_or(kUntitled));
    }
    else if (atom == XCB_ATOM_WM_CLASS)
    {
        auto [instance, name] = wm_class(c, xcb_icccm_get_wm_class(c, window));
        state_.window_class(window, std::move(instance), std::move(name));
    }
    else if (atom == e->_NET_WM_WINDOW_TYPE)
    {
        auto type = xproperty::receive(c, request_atoms(c, window, atom));
        state_.window_type(window, ewmh_.window_type(xproperty::words(type, XCB_ATOM_ATOM)));
    }
    else if (atom == XCB_ATOM_WM_TRANSIENT_FOR)
        state_.transient(window, window_value(c, request(c, window, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 1)));
    else if (atom == XCB_ATOM_WM_NORMAL_HINTS)
    {
        auto hints = xcb_icccm_get_wm_normal_hints(c, window);
        auto parent = request_parent(c, conn_.screen()->root, state_, client->transient_for);
        state_.size_hints(window, size_hints(c, hints), parent_anchor(c, parent));
    }
    else if (atom == XCB_ATOM_WM_HINTS)
    {
        auto observed = hints(c, xcb_icccm_get_wm_hints(c, window));
        state_.focus_hints(window, observed.accepts_input, client->supports_take_focus);
        // WM_HINTS is shared with the application. Recording what it now holds
        // lets publication reassert the urgency State keeps.
        state_.hint_urgency(window, observed.urgent);
        if (auto& output = outputs_[window]; output.urgent != observed.urgent)
        {
            output.urgent = observed.urgent;
            owed_.republish = true;
        }
    }
    else if (atom == e->WM_PROTOCOLS)
        state_.focus_hints(window, client->accepts_input, supports_protocol(window, atoms_.wm_take_focus));
}

bool WindowManager::supports_protocol(xcb_window_t window, xcb_atom_t protocol) const
{
    return supports(conn_.get(), request_atoms(conn_.get(), window, ewmh_.get()->WM_PROTOCOLS), protocol);
}

// The application's latest interaction time, possibly kept on a separate window.
// It is read for activation requests; State decides whether one competes.
uint32_t WindowManager::read_user_time(xcb_window_t window) const
{
    auto* c = conn_.get();
    auto* e = ewmh_.get();
    if (window == XCB_NONE)
        return 0;
    auto time_cookie = request(c, window, e->_NET_WM_USER_TIME_WINDOW, XCB_ATOM_WINDOW, 1);
    auto own_cookie = request(c, window, e->_NET_WM_USER_TIME, XCB_ATOM_CARDINAL, 1);
    auto time_window = window_value(c, time_cookie);
    auto own = scalar(c, own_cookie, XCB_ATOM_CARDINAL);
    if (time_window != XCB_NONE)
        own = scalar(c, request(c, time_window, e->_NET_WM_USER_TIME, XCB_ATOM_CARDINAL, 1), XCB_ATOM_CARDINAL);
    return own.value_or(0);
}

} // namespace lwm
