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

namespace {

constexpr auto kTimeout = std::chrono::seconds(2);

/// Send a _NET_WM_STATE client message. action: 0=remove, 1=add, 2=toggle
void send_wm_state_change(
    X11Connection& conn,
    xcb_window_t window,
    uint32_t action,
    xcb_atom_t state1,
    xcb_atom_t state2 = XCB_NONE
)
{
    xcb_atom_t net_wm_state = intern_atom(conn.get(), "_NET_WM_STATE");
    send_client_message(conn, window, net_wm_state, action, state1, state2);
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Above / Below
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: dock and desktop clients receive WM_STATE lifecycle", "[integration][wm_state][special]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");

    auto& conn = test_env->conn;
    xcb_atom_t wm_state = intern_atom(conn.get(), "WM_STATE");
    xcb_atom_t dock_type = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DOCK");
    xcb_atom_t desktop_type = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DESKTOP");
    REQUIRE(wm_state != XCB_NONE);
    REQUIRE(dock_type != XCB_NONE);
    REQUIRE(desktop_type != XCB_NONE);

    xcb_window_t dock = create_window(conn, 0, 0, 200, 30);
    set_window_type(conn, dock, dock_type);
    map_window(conn, dock);
    REQUIRE(
        wait_for_condition([&]() { return get_wm_state(conn, dock, wm_state) == XCB_ICCCM_WM_STATE_NORMAL; }, kTimeout)
    );

    xcb_unmap_window(conn.get(), dock);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition(
        [&]() { return get_wm_state(conn, dock, wm_state) == XCB_ICCCM_WM_STATE_WITHDRAWN; },
        kTimeout
    ));

    xcb_window_t desktop = create_window(conn, 0, 0, 1280, 720);
    set_window_type(conn, desktop, desktop_type);
    map_window(conn, desktop);
    REQUIRE(wait_for_condition(
        [&]() { return get_wm_state(conn, desktop, wm_state) == XCB_ICCCM_WM_STATE_NORMAL; },
        kTimeout
    ));

    xcb_unmap_window(conn.get(), desktop);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition(
        [&]() { return get_wm_state(conn, desktop, wm_state) == XCB_ICCCM_WM_STATE_WITHDRAWN; },
        kTimeout
    ));
}

TEST_CASE("Integration: above and below are mutually exclusive", "[integration][wm_state][above][below]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t state_above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");
    xcb_atom_t state_below = intern_atom(conn.get(), "_NET_WM_STATE_BELOW");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    // Set above first
    send_wm_state_change(conn, w, 1, state_above);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_above); }, kTimeout));

    // Setting below should clear above
    send_wm_state_change(conn, w, 1, state_below);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_below); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_above); }, kTimeout));

    // Setting above should clear below
    send_wm_state_change(conn, w, 1, state_above);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_above); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_below); }, kTimeout));

    destroy_window(conn, w);
}

TEST_CASE("Integration: toggling above after below re-enables above", "[integration][wm_state][above][below]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t state_above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");
    xcb_atom_t state_below = intern_atom(conn.get(), "_NET_WM_STATE_BELOW");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    send_wm_state_change(conn, w, 1, state_above);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_above); }, kTimeout));

    send_wm_state_change(conn, w, 1, state_below);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_below); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_above); }, kTimeout));

    send_wm_state_change(conn, w, 2, state_above);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_above); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_below); }, kTimeout));

    destroy_window(conn, w);
}

TEST_CASE("Integration: initial above/below conflict is normalized", "[integration][wm_state][above][below]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t net_wm_state = intern_atom(conn.get(), "_NET_WM_STATE");
    xcb_atom_t state_above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");
    xcb_atom_t state_below = intern_atom(conn.get(), "_NET_WM_STATE_BELOW");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    xcb_atom_t initial_states[] = { state_below, state_above };
    xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, w, net_wm_state, XCB_ATOM_ATOM, 32, 2, initial_states);
    xcb_flush(conn.get());

    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_above); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_below); }, kTimeout));

    send_wm_state_change(conn, w, 0, state_above);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_above); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_below); }, kTimeout));

    destroy_window(conn, w);
}

TEST_CASE("Integration: _NET_WM_STATE remove above clears state", "[integration][wm_state][above]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t state_above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    send_wm_state_change(conn, w, 1, state_above);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_above); }, kTimeout));

    send_wm_state_change(conn, w, 0, state_above);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_above); }, kTimeout));

    destroy_window(conn, w);
}

TEST_CASE("Integration: _NET_WM_STATE toggle cycles above", "[integration][wm_state][above]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t state_above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    // Toggle on
    send_wm_state_change(conn, w, 2, state_above);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_above); }, kTimeout));

    // Toggle off
    send_wm_state_change(conn, w, 2, state_above);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_above); }, kTimeout));

    destroy_window(conn, w);
}

// ─────────────────────────────────────────────────────────────────────────────
// Skip taskbar / Skip pager
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: _NET_WM_STATE add skip_taskbar", "[integration][wm_state][skip_taskbar]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t skip_taskbar = intern_atom(conn.get(), "_NET_WM_STATE_SKIP_TASKBAR");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    send_wm_state_change(conn, w, 1, skip_taskbar);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, skip_taskbar); }, kTimeout));

    send_wm_state_change(conn, w, 0, skip_taskbar);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, skip_taskbar); }, kTimeout));

    destroy_window(conn, w);
}

TEST_CASE("Integration: _NET_WM_STATE add skip_pager", "[integration][wm_state][skip_pager]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t skip_pager = intern_atom(conn.get(), "_NET_WM_STATE_SKIP_PAGER");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    send_wm_state_change(conn, w, 1, skip_pager);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, skip_pager); }, kTimeout));

    send_wm_state_change(conn, w, 0, skip_pager);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, skip_pager); }, kTimeout));

    destroy_window(conn, w);
}

TEST_CASE("Integration: _NET_WM_STATE add/remove maximized atoms", "[integration][wm_state][maximized]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t maximized_horz = intern_atom(conn.get(), "_NET_WM_STATE_MAXIMIZED_HORZ");
    xcb_atom_t maximized_vert = intern_atom(conn.get(), "_NET_WM_STATE_MAXIMIZED_VERT");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    send_wm_state_change(conn, w, 1, maximized_horz, maximized_vert);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, maximized_horz); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, maximized_vert); }, kTimeout));

    send_wm_state_change(conn, w, 0, maximized_horz, maximized_vert);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, maximized_horz); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, maximized_vert); }, kTimeout));

    destroy_window(conn, w);
}

// ─────────────────────────────────────────────────────────────────────────────
// Demands attention
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: _NET_WM_STATE add demands_attention", "[integration][wm_state][demands_attention]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t demands_attn = intern_atom(conn.get(), "_NET_WM_STATE_DEMANDS_ATTENTION");

    // Create two windows so w1 is not active (demands_attention is often cleared on active window)
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w1);
    REQUIRE(wait_for_active_window(conn, w1, kTimeout));

    xcb_window_t w2 = create_window(conn, 30, 30, 200, 200);
    map_window(conn, w2);
    REQUIRE(wait_for_active_window(conn, w2, kTimeout));

    // Set demands_attention on the non-active window
    send_wm_state_change(conn, w1, 1, demands_attn);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w1, demands_attn); }, kTimeout));

    send_wm_state_change(conn, w1, 0, demands_attn);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w1, demands_attn); }, kTimeout));

    destroy_window(conn, w2);
    destroy_window(conn, w1);
}

// ─────────────────────────────────────────────────────────────────────────────
// Modal
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: _NET_WM_STATE add modal sets above", "[integration][wm_state][modal]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t state_modal = intern_atom(conn.get(), "_NET_WM_STATE_MODAL");
    xcb_atom_t state_above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    send_wm_state_change(conn, w, 1, state_modal);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_modal); }, kTimeout));
    // Modal windows should be raised above
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, state_above); }, kTimeout));

    send_wm_state_change(conn, w, 0, state_modal);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_modal); }, kTimeout));
    // Removing modal should clear above
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, state_above); }, kTimeout));

    destroy_window(conn, w);
}

// ─────────────────────────────────────────────────────────────────────────────
// Two-state message (first + second atom in one message)
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: _NET_WM_STATE handles two atoms in single message", "[integration][wm_state][multi]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;

    xcb_atom_t skip_taskbar = intern_atom(conn.get(), "_NET_WM_STATE_SKIP_TASKBAR");
    xcb_atom_t skip_pager = intern_atom(conn.get(), "_NET_WM_STATE_SKIP_PAGER");

    xcb_window_t w = create_window(conn, 10, 10, 200, 200);
    map_window(conn, w);
    REQUIRE(wait_for_active_window(conn, w, kTimeout));

    // Add both skip_taskbar and skip_pager in a single message
    send_wm_state_change(conn, w, 1, skip_taskbar, skip_pager);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, skip_taskbar); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, skip_pager); }, kTimeout));

    // Remove both
    send_wm_state_change(conn, w, 0, skip_taskbar, skip_pager);
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, skip_taskbar); }, kTimeout));
    REQUIRE(wait_for_condition([&]() { return !has_state(conn, w, skip_pager); }, kTimeout));

    destroy_window(conn, w);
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
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window, kTimeout));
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
    while (auto* event = xcb_poll_for_event(conn.get())) free(event);
}

// Counts the notifications answering requests sent since the last settle().
Answers answers(X11Connection& conn, xcb_window_t window, xcb_atom_t property)
{
    observe_title_after_events(conn, window);
    (void)get_input_focus(conn);
    Answers result;
    while (auto* event = xcb_poll_for_event(conn.get()))
    {
        uint8_t type = event->response_type & ~0x80;
        auto const* notify = reinterpret_cast<xcb_property_notify_event_t const*>(event);
        auto const* configure = reinterpret_cast<xcb_configure_notify_event_t const*>(event);
        if (type == XCB_PROPERTY_NOTIFY && notify->window == window && notify->atom == property)
            ++result.properties;
        else if (type == XCB_CONFIGURE_NOTIFY && configure->window == window)
            ++result.configures;
        free(event);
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
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;
    xcb_atom_t wm_state = intern_atom(conn.get(), "WM_STATE");
    xcb_atom_t change_state = intern_atom(conn.get(), "WM_CHANGE_STATE");
    xcb_window_t w = create_requesting_client(conn);
    settle(conn, w);

    send_client_message(conn, w, change_state, XCB_ICCCM_WM_STATE_ICONIC);
    CHECK(answers(conn, w, wm_state).properties == 1);
    CHECK(get_wm_state(conn, w, wm_state) == XCB_ICCCM_WM_STATE_NORMAL);
    CHECK_FALSE(is_hidden(conn, w));

    destroy_window(conn, w);
}

TEST_CASE("Integration: refused and unchanged _NET_WM_STATE requests are answered", "[integration][wm_state][answers]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;
    xcb_atom_t net_wm_state = intern_atom(conn.get(), "_NET_WM_STATE");
    xcb_atom_t hidden = intern_atom(conn.get(), "_NET_WM_STATE_HIDDEN");
    xcb_atom_t above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");
    xcb_window_t w = create_requesting_client(conn);
    send_wm_state_change(conn, w, 1, above);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, above); }, kTimeout));
    settle(conn, w);

    send_wm_state_change(conn, w, 1, hidden);
    CHECK(answers(conn, w, net_wm_state).properties == 1);
    CHECK_FALSE(has_state(conn, w, hidden));

    send_wm_state_change(conn, w, 1, above);
    CHECK(answers(conn, w, net_wm_state).properties == 1);
    CHECK(has_state(conn, w, above));

    destroy_window(conn, w);
}

TEST_CASE("Integration: refused geometry requests are acknowledged", "[integration][wm_state][answers]")
{
    auto test_env = TestEnvironment::create();
    if (!test_env)
        SKIP("Test environment not available");
    auto& conn = test_env->conn;
    xcb_atom_t moveresize = intern_atom(conn.get(), "_NET_MOVERESIZE_WINDOW");
    xcb_atom_t monitors = intern_atom(conn.get(), "_NET_WM_FULLSCREEN_MONITORS");
    xcb_atom_t fullscreen = intern_atom(conn.get(), "_NET_WM_STATE_FULLSCREEN");
    xcb_window_t w = create_requesting_client(conn);
    auto tiled = require_window_geometry(conn, w);
    settle(conn, w);

    // A tiled client cannot move itself.
    constexpr uint32_t flags = (1u << 8) | (1u << 9); // x and y
    send_client_message(conn, w, moveresize, flags, 5, 5);
    CHECK(answers(conn, w, XCB_NONE).configures == 1);
    CHECK(require_window_geometry(conn, w).x == tiled.x);

    send_wm_state_change(conn, w, 1, fullscreen);
    REQUIRE(wait_for_condition([&]() { return has_state(conn, w, fullscreen); }, kTimeout));
    send_client_message(conn, w, monitors, 0, 0, 0, 0);
    REQUIRE(wait_for_condition(
        [&]() { return read_property32(conn.get(), w, monitors, XCB_ATOM_CARDINAL).has_value(); },
        kTimeout
    ));
    settle(conn, w);

    // The same monitors again change nothing.
    send_client_message(conn, w, monitors, 0, 0, 0, 0);
    auto result = answers(conn, w, monitors);
    CHECK(result.properties == 1);
    CHECK(result.configures == 1);

    destroy_window(conn, w);
}
