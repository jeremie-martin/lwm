// X reads are pipelined across each batch. Property observation always starts
// with subscription; admission and single-property updates share one decoder.

#include "lwm/core/xproperty.hpp"
#include "wm.hpp"
#include <algorithm>
#include <xcb/xcb_icccm.h>

namespace lwm {

namespace {

constexpr char const* kUntitled = "Unnamed";

// Stores one property's value, or its default when the value is missing or malformed.
void decode(Connection const& conn, xcb_atom_t property, xproperty::Reply const& reply, WindowObservation& window)
{
    auto const& e = *conn.ewmh();
    auto& to = window.properties;
    auto text = [&](xcb_atom_t type) { return xproperty::string(reply, type).value_or(""); };
    auto words = [&](xcb_atom_t type) { return xproperty::words(reply, type); };
    // Titles are display metadata: a bounded prefix of either encoding. An absent
    // or empty one leaves the name to the other property.
    if (property == e._NET_WM_NAME || property == XCB_ATOM_WM_NAME)
    {
        if (auto name = text(property == XCB_ATOM_WM_NAME ? XCB_ATOM_STRING : e.UTF8_STRING); !name.empty())
            to.name = name.substr(0, 4096);
    }
    // Instance and class are NUL-separated within the value; a malformed value never
    // reads past it, which libxcb-icccm's decoder does for empty or unterminated ones.
    else if (property == XCB_ATOM_WM_CLASS)
    {
        auto bytes = text(XCB_ATOM_STRING);
        auto end = std::min(bytes.find('\0'), bytes.size());
        to.wm_class_name = bytes.substr(0, end);
        to.wm_class = bytes.substr(std::min(end + 1, bytes.size()));
        to.wm_class.resize(std::min(to.wm_class.find('\0'), to.wm_class.size()));
    }
    else if (property == e._NET_WM_WINDOW_TYPE)
        to.type = conn.window_type(words(XCB_ATOM_ATOM));
    else if (property == XCB_ATOM_WM_TRANSIENT_FOR)
        to.transient_for = xproperty::scalar(reply, XCB_ATOM_WINDOW).value_or(XCB_NONE);
    else if (property == e.WM_PROTOCOLS)
        to.supports_take_focus = std::ranges::contains(words(XCB_ATOM_ATOM), conn.atoms.wm_take_focus);
    else if (property == XCB_ATOM_WM_HINTS)
    {
        // Obsolete clients omit the ninth field, window_group.
        auto hints = words(XCB_ATOM_WM_HINTS);
        uint32_t flags = hints.size() < 8 ? 0 : hints[0];
        to.accepts_input = !(flags & XCB_ICCCM_WM_HINT_INPUT) || hints[1];
        window.urgent = flags & XCB_ICCCM_WM_HINT_X_URGENCY;
    }
    // Nonpositive sizes keep the current extent; oversized ones saturate. Hints count
    // only when the property holds flags, position and size.
    else if (property == XCB_ATOM_WM_NORMAL_HINTS)
    {
        auto hints = words(XCB_ATOM_WM_SIZE_HINTS);
        if (hints.size() < 5)
            return;
        auto field = [&](size_t index) { return static_cast<int32_t>(hints[index]); };
        std::pair position{ geometry_coordinate(field(1)), geometry_coordinate(field(2)) };
        if (hints[0] & XCB_ICCCM_SIZE_HINT_US_POSITION)
            window.size_hints.user_position = position;
        if (hints[0] & XCB_ICCCM_SIZE_HINT_P_POSITION)
            window.size_hints.program_position = position;
        bool sized = hints[0] & (XCB_ICCCM_SIZE_HINT_US_SIZE | XCB_ICCCM_SIZE_HINT_P_SIZE);
        if (sized && field(3) > 0)
            window.size_hints.width = geometry_extent(field(3));
        if (sized && field(4) > 0)
            window.size_hints.height = geometry_extent(field(4));
    }
    else if (property == e._NET_WM_USER_TIME)
        window.unfocused = xproperty::scalar(reply, XCB_ATOM_CARDINAL) == 0;
    else if (property == e._NET_WM_USER_TIME_WINDOW)
        window.user_time_window = xproperty::scalar(reply, XCB_ATOM_WINDOW).value_or(XCB_NONE);
    else if (property == e._NET_WM_DESKTOP)
        window.desktop = xproperty::scalar(reply, XCB_ATOM_CARDINAL);
    else if (property == e._NET_WM_STATE)
        window.states = conn.states(words(XCB_ATOM_ATOM));
    else if (property == e._NET_WM_FULLSCREEN_MONITORS)
    {
        if (auto heads = words(XCB_ATOM_CARDINAL); heads.size() == 4)
            std::ranges::copy(heads, window.fullscreen_monitors.emplace().begin());
    }
    // Read after the legacy property, which a complete partial strut replaces.
    else if (property == e._NET_WM_STRUT)
    {
        if (auto s = words(XCB_ATOM_CARDINAL); s.size() == 4)
            window.strut = { { s[0] }, { s[1] }, { s[2] }, { s[3] } };
    }
    else if (property == e._NET_WM_STRUT_PARTIAL)
        if (auto s = words(XCB_ATOM_CARDINAL); s.size() == 12)
            window.strut = {
                { s[0],  s[4],  s[5] },
                { s[1],  s[6],  s[7] },
                { s[2],  s[8],  s[9] },
                { s[3], s[10], s[11] }
            };
}

// Property requests for a batch of windows, decoded in request order.
class PropertyReads
{
public:
    explicit PropertyReads(Connection const& conn)
        : conn_(conn)
    { }

    // Decoders check the type; no property LWM understands needs more than 8 KiB.
    void request(WindowObservation& window, std::initializer_list<xcb_atom_t> properties)
    {
        for (auto property : properties) request(window, window.id, property);
    }
    // Some properties live on another window that the application names.
    void request(WindowObservation& window, xcb_window_t source, xcb_atom_t property)
    {
        pending_.push_back({ window, property, xproperty::request(conn_.get(), source, property) });
    }
    void receive()
    {
        for (auto const& [window, property, cookie] : pending_)
            decode(conn_, property, xproperty::receive(conn_.get(), cookie), window);
        pending_.clear();
    }

private:
    struct Read
    {
        WindowObservation& window;
        xcb_atom_t property;
        xcb_get_property_cookie_t cookie;
    };
    Connection const& conn_;
    std::vector<Read> pending_;
};

std::optional<Geometry> geometry(xcb_connection_t* conn, xcb_get_geometry_cookie_t cookie)
{
    auto reply = lwm::reply(xcb_get_geometry_reply(conn, cookie, nullptr));
    return reply ? std::optional{ Geometry{ reply->x, reply->y, reply->width, reply->height } } : std::nullopt;
}

// A transient's unmanaged parent anchors it only while viewable: a toolkit's unmapped
// leader or owner window has no meaningful rectangle, and the root names a group.
class ParentRead
{
public:
    ParentRead(Connection const& conn, xcb_window_t parent)
        : conn_(conn.get())
        , valid_(parent != XCB_NONE && parent != conn.root())
    {
        if (!valid_)
            return;
        attributes_ = xcb_get_window_attributes(conn_, parent);
        geometry_ = xcb_get_geometry(conn_, parent);
    }
    std::optional<Geometry> receive() const
    {
        if (!valid_)
            return std::nullopt;
        auto attributes = reply(xcb_get_window_attributes_reply(conn_, attributes_, nullptr));
        auto frame = geometry(conn_, geometry_);
        return attributes && attributes->map_state == XCB_MAP_STATE_VIEWABLE ? frame : std::nullopt;
    }

private:
    xcb_connection_t* conn_;
    bool valid_;
    xcb_get_window_attributes_cookie_t attributes_{ };
    xcb_get_geometry_cookie_t geometry_{ };
};

} // namespace

// Attributes gate admission, subscription precedes identity, and identity
// chooses the remaining reads. Each stage is pipelined across the batch.
std::vector<WindowObservation> WindowManager::observe(std::span<xcb_window_t const> windows, bool adopting)
{
    auto* c = conn_.get();
    auto const& e = *conn_.ewmh();
    // Later stages borrow the observations in place, so they never reallocate.
    std::vector<WindowObservation> observed;
    observed.reserve(windows.size());
    std::vector<xcb_get_window_attributes_cookie_t> attributes;
    for (auto id : windows) attributes.push_back(xcb_get_window_attributes(c, id));
    PropertyReads reads(conn_);
    for (auto [id, cookie] : std::views::zip(windows, attributes))
    {
        auto attr = reply(xcb_get_window_attributes_reply(c, cookie, nullptr));
        if (!attr || attr->override_redirect || (adopting && attr->map_state != XCB_MAP_STATE_VIEWABLE))
            continue;
        auto& window = observed.emplace_back();
        window.id = id;
        window.properties.name = kUntitled;
        window.mapped = attr->map_state != XCB_MAP_STATE_UNMAPPED;
        uint32_t mask = attr->your_event_mask | kObservedWindowEventMask;
        xcb_change_window_attributes(c, id, XCB_CW_EVENT_MASK, &mask);
        reads.request(window, { e._NET_WM_WINDOW_TYPE, XCB_ATOM_WM_TRANSIENT_FOR });
    }
    reads.receive();

    struct Frames
    {
        WindowObservation& window;
        xcb_get_geometry_cookie_t own;
        ParentRead parent;
    };
    std::vector<Frames> frames;
    for (auto& window : observed)
    {
        auto role = state_.role(window);
        if (role == WindowRole::Dock)
            reads.request(window, { e._NET_WM_STRUT, e._NET_WM_STRUT_PARTIAL });
        if (role != WindowRole::Client)
            continue;
        frames.push_back(
            {
                window,
                xcb_get_geometry(c, window.id),
                { conn_, window.properties.transient_for }
        }
        );
        reads.request(
            window,
            { XCB_ATOM_WM_NAME,
              e._NET_WM_NAME,
              XCB_ATOM_WM_CLASS,
              e._NET_WM_DESKTOP,
              e._NET_WM_STATE,
              XCB_ATOM_WM_HINTS,
              XCB_ATOM_WM_NORMAL_HINTS,
              e.WM_PROTOCOLS,
              e._NET_WM_FULLSCREEN_MONITORS,
              e._NET_WM_USER_TIME,
              e._NET_WM_USER_TIME_WINDOW }
        );
    }
    reads.receive();
    for (auto const& frame : frames)
        if (auto source = frame.window.user_time_window; source != XCB_NONE)
            reads.request(frame.window, source, e._NET_WM_USER_TIME);
    reads.receive();
    for (auto const& [window, own, parent] : frames)
    {
        window.geometry = geometry(c, own);
        window.parent_geometry = parent.receive();
    }
    return observed;
}

// Property updates read only the changed property.
void WindowManager::handle_property_notify(xcb_property_notify_event_t const& event)
{
    auto const& e = *conn_.ewmh();
    xcb_atom_t atom = event.atom;
    WindowObservation window{ .id = event.window };
    auto read = [&](std::initializer_list<xcb_atom_t> properties)
    {
        PropertyReads reads(conn_);
        reads.request(window, properties);
        reads.receive();
    };
    if (state_.find_fixture(window.id))
    {
        if (atom != e._NET_WM_STRUT && atom != e._NET_WM_STRUT_PARTIAL)
            return;
        read({ e._NET_WM_STRUT, e._NET_WM_STRUT_PARTIAL });
        return state_.reserve(window.id, window.strut);
    }
    auto const* client = state_.find(window.id);
    if (!client)
        return;
    window.properties = *client;
    if (atom == e._NET_WM_NAME || atom == XCB_ATOM_WM_NAME)
    {
        // Title updates are frequent; the legacy name is read only when needed.
        window.properties.name = kUntitled;
        read({ e._NET_WM_NAME });
        if (window.properties.name == kUntitled)
            read({ XCB_ATOM_WM_NAME });
    }
    else if (
        std::ranges::contains(
            std::array<xcb_atom_t, 6>{ XCB_ATOM_WM_CLASS,
                                       e._NET_WM_WINDOW_TYPE,
                                       XCB_ATOM_WM_TRANSIENT_FOR,
                                       XCB_ATOM_WM_NORMAL_HINTS,
                                       XCB_ATOM_WM_HINTS,
                                       e.WM_PROTOCOLS },
            atom
        )
    )
        read({ atom });
    else
        return;
    if (atom == XCB_ATOM_WM_NORMAL_HINTS)
        return state_.size_hints(window.id, window.size_hints, ParentRead(conn_, client->transient_for).receive());
    state_.describe(window.id, std::move(window.properties));
    if (atom != XCB_ATOM_WM_HINTS)
        return;
    // WM_HINTS is shared with the application. Recording what it now holds
    // lets publication reassert the urgency State keeps.
    state_.hint_urgency(window.id, window.urgent);
    if (std::exchange(outputs_[window.id].urgent, window.urgent) != window.urgent)
        published_revision_.reset();
}

// Docks and desktops can be closed too, and their protocols are not tracked.
bool WindowManager::supports_protocol(xcb_window_t window, xcb_atom_t protocol) const
{
    auto protocols =
        xproperty::receive(conn_.get(), xproperty::request(conn_.get(), window, conn_.ewmh()->WM_PROTOCOLS));
    return std::ranges::contains(xproperty::words(protocols, XCB_ATOM_ATOM), protocol);
}

// The application's latest interaction time, possibly kept on a separate window.
// It is read for activation requests; State decides whether one competes.
uint32_t WindowManager::read_user_time(xcb_window_t window) const
{
    auto* c = conn_.get();
    auto const& e = *conn_.ewmh();
    if (window == XCB_NONE)
        return 0;
    auto window_cookie = xproperty::request(c, window, e._NET_WM_USER_TIME_WINDOW);
    auto time = xproperty::receive(c, xproperty::request(c, window, e._NET_WM_USER_TIME));
    if (auto other = xproperty::scalar(xproperty::receive(c, window_cookie), XCB_ATOM_WINDOW); other.value_or(XCB_NONE))
        time = xproperty::receive(c, xproperty::request(c, *other, e._NET_WM_USER_TIME));
    return xproperty::scalar(time, XCB_ATOM_CARDINAL).value_or(0);
}

} // namespace lwm
