/**
 * @file test_integration_wm_state.cpp
 * @brief Integration tests for _NET_WM_STATE client message handling.
 *
 * Tests the WM's response to _NET_WM_STATE add/remove/toggle requests for:
 * above, below, skip_taskbar, skip_pager, demands_attention, modal, and that
 * refused or unchanged state and geometry requests still receive an answer.
 * These are black-box tests: create a window, send client messages, verify
 * the resulting EWMH state atoms.
 */

#include "wm_observations.hpp"
#include "x11_test_harness.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <optional>

using namespace lwm::test;

// ─────────────────────────────────────────────────────────────────────────────
// Above / Below
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: dock and desktop clients receive WM_STATE lifecycle", "[integration][wm_state][special]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_atom_t wm_state = intern_atom(conn.get(), "WM_STATE");
    xcb_atom_t dock_type = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DOCK");
    xcb_atom_t desktop_type = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DESKTOP");

    xcb_window_t dock = create_window(conn, 0, 0, 200, 30);
    set_window_type(conn, dock, dock_type);
    map_window(conn, dock);
    REQUIRE(wait_for_condition([&]() { return get_wm_state(conn, dock, wm_state) == XCB_ICCCM_WM_STATE_NORMAL; }));

    xcb_unmap_window(conn.get(), dock);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition([&]() { return get_wm_state(conn, dock, wm_state) == XCB_ICCCM_WM_STATE_WITHDRAWN; }));

    xcb_window_t desktop = create_window(conn, 0, 0, 1280, 720);
    set_window_type(conn, desktop, desktop_type);
    map_window(conn, desktop);
    REQUIRE(wait_for_condition([&]() { return get_wm_state(conn, desktop, wm_state) == XCB_ICCCM_WM_STATE_NORMAL; }));

    xcb_unmap_window(conn.get(), desktop);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition([&]()
                               { return get_wm_state(conn, desktop, wm_state) == XCB_ICCCM_WM_STATE_WITHDRAWN; }));
}

TEST_CASE(
    "Integration: above and below are mutually exclusive across add, toggle and remove",
    "[integration][wm_state][above][below]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    constexpr auto above = "_NET_WM_STATE_ABOVE";
    constexpr auto below = "_NET_WM_STATE_BELOW";

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, w));

    // Each of the pair, once set, clears the other.
    for (auto set : { above, below, above, below })
    {
        CAPTURE(set);
        auto cleared = set == above ? below : above;
        request_state(conn, w, StateAction::add, set);
        REQUIRE(wait_for_state(conn, w, set));
        REQUIRE(wait_for_state(conn, w, cleared, false));
    }

    // Toggling above on after below re-enables above, toggling again clears it.
    request_state(conn, w, StateAction::toggle, above);
    REQUIRE(wait_for_state(conn, w, above));
    REQUIRE(wait_for_state(conn, w, below, false));
    request_state(conn, w, StateAction::toggle, above);
    REQUIRE(wait_for_state(conn, w, above, false));

    // Toggling on from neither, then removing.
    request_state(conn, w, StateAction::toggle, above);
    REQUIRE(wait_for_state(conn, w, above));
    request_state(conn, w, StateAction::remove, above);
    REQUIRE(wait_for_state(conn, w, above, false));
}

TEST_CASE("Integration: initial above/below conflict is normalized", "[integration][wm_state][above][below]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    set_atoms(
        conn,
        w,
        "_NET_WM_STATE",
        { intern_atom(conn.get(), "_NET_WM_STATE_BELOW"), intern_atom(conn.get(), "_NET_WM_STATE_ABOVE") }
    );

    REQUIRE(map_until_active(conn, w));

    REQUIRE(wait_for_state(conn, w, "_NET_WM_STATE_ABOVE"));
    REQUIRE(wait_for_state(conn, w, "_NET_WM_STATE_BELOW", false));

    request_state(conn, w, StateAction::remove, "_NET_WM_STATE_ABOVE");
    REQUIRE(wait_for_state(conn, w, "_NET_WM_STATE_ABOVE", false));
    REQUIRE(wait_for_state(conn, w, "_NET_WM_STATE_BELOW", false));
}

// ─────────────────────────────────────────────────────────────────────────────
// Skip taskbar / Skip pager / Maximized
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE(
    "Integration: _NET_WM_STATE adds and removes skip states one or two per message",
    "[integration][wm_state][skip_taskbar][skip_pager][multi]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    constexpr auto taskbar = "_NET_WM_STATE_SKIP_TASKBAR";
    constexpr auto pager = "_NET_WM_STATE_SKIP_PAGER";

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, w));

    for (auto state : { taskbar, pager })
    {
        CAPTURE(state);
        request_state(conn, w, StateAction::add, state);
        REQUIRE(wait_for_state(conn, w, state));
        request_state(conn, w, StateAction::remove, state);
        REQUIRE(wait_for_state(conn, w, state, false));
    }

    // Both states in a single message.
    request_state(conn, w, StateAction::add, taskbar, pager);
    REQUIRE(wait_for_state(conn, w, taskbar));
    REQUIRE(wait_for_state(conn, w, pager));
    request_state(conn, w, StateAction::remove, taskbar, pager);
    REQUIRE(wait_for_state(conn, w, taskbar, false));
    REQUIRE(wait_for_state(conn, w, pager, false));
}

TEST_CASE("Integration: _NET_WM_STATE add/remove maximized atoms", "[integration][wm_state][maximized]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    constexpr auto horizontal = "_NET_WM_STATE_MAXIMIZED_HORZ";
    constexpr auto vertical = "_NET_WM_STATE_MAXIMIZED_VERT";

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, w));
    auto offered = [&]
    {
        return property_has_atom(conn.get(), w, intern_atom(conn.get(), "_NET_WM_ALLOWED_ACTIONS"),
                                 intern_atom(conn.get(), "_NET_WM_ACTION_MAXIMIZE_HORZ"));
    };

    // A tile is neither offered maximize nor told that it got it.
    request_state(conn, w, StateAction::add, horizontal, vertical);
    observe_title_after_events(conn, w);
    CHECK_FALSE(offered());
    CHECK_FALSE(has_state(conn, w, horizontal));

    ipc_ok("window float");
    REQUIRE(wait_for_window_class(conn, w, "floating"));
    CHECK(offered());
    CHECK_FALSE(has_state(conn, w, horizontal));
    request_state(conn, w, StateAction::add, horizontal, vertical);
    REQUIRE(wait_for_state(conn, w, horizontal));
    REQUIRE(wait_for_state(conn, w, vertical));

    request_state(conn, w, StateAction::remove, horizontal, vertical);
    REQUIRE(wait_for_state(conn, w, horizontal, false));
    REQUIRE(wait_for_state(conn, w, vertical, false));
}

// ─────────────────────────────────────────────────────────────────────────────
// Demands attention
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: _NET_WM_STATE add demands_attention", "[integration][wm_state][demands_attention]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    constexpr auto attention = "_NET_WM_STATE_DEMANDS_ATTENTION";

    // Create two windows so w1 is not active (demands_attention is often cleared on active window)
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, w1));
    xcb_window_t w2 = create_window(conn, 30, 30, 200, 200);
    REQUIRE(map_until_active(conn, w2));

    // Set demands_attention on the non-active window
    request_state(conn, w1, StateAction::add, attention);
    REQUIRE(wait_for_state(conn, w1, attention));

    request_state(conn, w1, StateAction::remove, attention);
    REQUIRE(wait_for_state(conn, w1, attention, false));
}

// ─────────────────────────────────────────────────────────────────────────────
// Modal
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: _NET_WM_STATE add modal sets above", "[integration][wm_state][modal]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    constexpr auto modal = "_NET_WM_STATE_MODAL";
    constexpr auto above = "_NET_WM_STATE_ABOVE";

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, w));

    request_state(conn, w, StateAction::add, modal);
    REQUIRE(wait_for_state(conn, w, modal));
    // Modal windows should be raised above
    REQUIRE(wait_for_state(conn, w, above));

    request_state(conn, w, StateAction::remove, modal);
    REQUIRE(wait_for_state(conn, w, modal, false));
    // Removing modal should clear above
    REQUIRE(wait_for_state(conn, w, above, false));
}

// ─────────────────────────────────────────────────────────────────────────────
// Answers to refused and unchanged requests
// ─────────────────────────────────────────────────────────────────────────────

namespace {

// A client that sent requests, as Wine does: it watches its window's properties and
// structure and waits for an answer to each request.
xcb_window_t create_requesting_client(X11Connection& conn)
{
    xcb_window_t window = create_window(conn, 10, 10, 200, 200);
    uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn.get(), window, XCB_CW_EVENT_MASK, &events);
    REQUIRE(map_until_active(conn, window));
    return window;
}

struct Answers
{
    size_t properties = 0;
    size_t configures = 0;
};

// Discards notifications of everything the WM processed so far.
void settle(X11Connection& conn, xcb_window_t window)
{
    observe_title_after_events(conn, window);
    (void)get_input_focus(conn);
    drain_events(conn);
}

// Counts the notifications answering requests sent since the last settle().
Answers answers(X11Connection& conn, xcb_window_t window, xcb_atom_t property)
{
    observe_title_after_events(conn, window);
    (void)get_input_focus(conn);
    Answers result;
    for (auto const& event : drain_events(conn))
    {
        uint8_t type = event.response_type & 0x7f;
        auto const& notify = reinterpret_cast<xcb_property_notify_event_t const&>(event);
        auto const& configure = reinterpret_cast<xcb_configure_notify_event_t const&>(event);
        if (type == XCB_PROPERTY_NOTIFY && notify.window == window && notify.atom == property)
            ++result.properties;
        else if (type == XCB_CONFIGURE_NOTIFY && configure.window == window)
            ++result.configures;
    }
    return result;
}

} // namespace

// Wine waits for WM_STATE after XIconifyWindow and ignores focus until it arrives.
TEST_CASE(
    "Integration: a refused WM_CHANGE_STATE iconify is answered with NormalState",
    "[integration][wm_state][answers]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_atom_t wm_state = intern_atom(conn.get(), "WM_STATE");
    xcb_atom_t change_state = intern_atom(conn.get(), "WM_CHANGE_STATE");
    xcb_window_t w = create_requesting_client(conn);
    settle(conn, w);

    send_client_message(conn, w, change_state, XCB_ICCCM_WM_STATE_ICONIC);
    CHECK(answers(conn, w, wm_state).properties == 1);
    CHECK(get_wm_state(conn, w, wm_state) == XCB_ICCCM_WM_STATE_NORMAL);
    CHECK_FALSE(is_hidden(conn, w));
}

TEST_CASE("Integration: refused and unchanged _NET_WM_STATE requests are answered", "[integration][wm_state][answers]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_atom_t net_wm_state = intern_atom(conn.get(), "_NET_WM_STATE");
    xcb_window_t w = create_requesting_client(conn);
    request_state(conn, w, StateAction::add, "_NET_WM_STATE_ABOVE");
    REQUIRE(wait_for_state(conn, w, "_NET_WM_STATE_ABOVE"));
    settle(conn, w);

    request_state(conn, w, StateAction::add, "_NET_WM_STATE_HIDDEN");
    CHECK(answers(conn, w, net_wm_state).properties == 1);
    CHECK_FALSE(has_state(conn, w, "_NET_WM_STATE_HIDDEN"));

    request_state(conn, w, StateAction::add, "_NET_WM_STATE_ABOVE");
    CHECK(answers(conn, w, net_wm_state).properties == 1);
    CHECK(has_state(conn, w, "_NET_WM_STATE_ABOVE"));

    // An action EWMH does not define changes nothing but is answered too.
    request_state(conn, w, static_cast<StateAction>(3), "_NET_WM_STATE_ABOVE");
    CHECK(answers(conn, w, net_wm_state).properties == 1);
    CHECK(has_state(conn, w, "_NET_WM_STATE_ABOVE"));
}

TEST_CASE("Integration: refused geometry requests are acknowledged", "[integration][wm_state][answers]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_atom_t moveresize = intern_atom(conn.get(), "_NET_MOVERESIZE_WINDOW");
    xcb_atom_t monitors = intern_atom(conn.get(), "_NET_WM_FULLSCREEN_MONITORS");
    xcb_window_t w = create_requesting_client(conn);
    auto tiled = require_window_geometry(conn, w);
    settle(conn, w);

    // A tiled client cannot move itself.
    constexpr uint32_t flags = (1u << 8) | (1u << 9); // x and y
    send_client_message(conn, w, moveresize, flags, 5, 5);
    CHECK(answers(conn, w, XCB_NONE).configures == 1);
    CHECK(require_window_geometry(conn, w).x == tiled.x);

    request_state(conn, w, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, w, "_NET_WM_STATE_FULLSCREEN"));
    send_client_message(conn, w, monitors, 0, 0, 0, 0);
    REQUIRE(wait_for_condition([&]()
                               { return read_property32(conn.get(), w, monitors, XCB_ATOM_CARDINAL).has_value(); }));
    settle(conn, w);

    // The same monitors again change nothing.
    send_client_message(conn, w, monitors, 0, 0, 0, 0);
    auto result = answers(conn, w, monitors);
    CHECK(result.properties == 1);
    CHECK(result.configures == 1);
}
