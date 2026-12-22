#include "wm_observations.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <optional>

using namespace lwm::test;

// ─────────────────────────────────────────────────────────────────────────────
// Tests for _NET_WM_DESKTOP message handling
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE(
    "Integration: move tiled window to different workspace on same monitor",
    "[integration][client_message][workspace]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    // Create windows on workspace 0
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);

    REQUIRE(map_until_active(conn, w1));

    REQUIRE(map_until_active(conn, w2));

    // Get EWMH atoms
    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");
    xcb_atom_t net_number_of_desktops = intern_atom(conn.get(), "_NET_NUMBER_OF_DESKTOPS");

    // Verify initial state (workspace 0)
    uint32_t num_desktops = require_property_cardinal(conn.get(), conn.root(), net_number_of_desktops);
    REQUIRE(num_desktops == 2);

    uint32_t w1_desktop = require_property_cardinal(conn.get(), w1, net_wm_desktop);
    uint32_t w2_desktop = require_property_cardinal(conn.get(), w2, net_wm_desktop);
    REQUIRE(w1_desktop == 0);
    REQUIRE(w2_desktop == 0);

    // Move w1 to workspace 1 (desktop index 1)
    send_client_message(conn, w1, net_wm_desktop, 1);

    REQUIRE(wait_for_property_cardinal(conn.get(), w1, net_wm_desktop, 1));

    w2_desktop = require_property_cardinal(conn.get(), w2, net_wm_desktop);
    REQUIRE(w2_desktop == 0);

    // Switch to workspace 1 to verify w1 is still there
    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    send_client_message(conn, conn.root(), net_current_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 1));

    REQUIRE(wait_for_active_window(conn, w1));

    // Switch back to workspace 0 to verify w2 is there
    send_client_message(conn, conn.root(), net_current_desktop, 0);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 0));

    REQUIRE(wait_for_active_window(conn, w2));
}

TEST_CASE(
    "Integration: move tiled window to out-of-range workspace is rejected",
    "[integration][client_message][workspace][edge]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));

    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");
    xcb_atom_t net_number_of_desktops = intern_atom(conn.get(), "_NET_NUMBER_OF_DESKTOPS");

    uint32_t num_desktops = require_property_cardinal(conn.get(), conn.root(), net_number_of_desktops);
    uint32_t initial_desktop = require_property_cardinal(conn.get(), w1, net_wm_desktop);

    REQUIRE(num_desktops == 2);
    REQUIRE(initial_desktop == 0);

    // Try to move to non-existent workspace (desktop 99)
    send_client_message(conn, w1, net_wm_desktop, 99);

    observe_title_after_events(conn, w1);

    uint32_t final_desktop = require_property_cardinal(conn.get(), w1, net_wm_desktop);
    REQUIRE(final_desktop == initial_desktop);

    REQUIRE(wait_for_active_window(conn, w1));
}

TEST_CASE(
    "Integration: LWM owns _NET_WM_STATE and replaces what a client wrote there",
    "[integration][client_message][ewmh]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_atom_t net_wm_state = intern_atom(conn.get(), "_NET_WM_STATE");
    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));
    // Foreign atoms, appended in chunks until the property exceeds one request.
    std::vector<xcb_atom_t> foreign(1U << 20, intern_atom(conn.get(), "_TEST_FOREIGN_STATE"));
    size_t words = 0;
    while (words <= xcb_get_maximum_request_length(conn.get()))
    {
        xcb_change_property(conn.get(), XCB_PROP_MODE_APPEND, window, net_wm_state, XCB_ATOM_ATOM, 32, foreign.size(), foreign.data());
        words += foreign.size();
    }
    // Activation reasserts focus, which rewrites the states LWM publishes.
    xcb_window_t other = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, other));
    send_client_message(conn, window, intern_atom(conn.get(), "_NET_ACTIVE_WINDOW"), 2, XCB_CURRENT_TIME);
    REQUIRE(wait_for_active_window(conn, window));
    request_state(conn, window, StateAction::add, "_NET_WM_STATE_STICKY");
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_STICKY"));
    CHECK_FALSE(has_state(conn, window, foreign.front()));
    CHECK(has_state(conn, window, "_NET_WM_STATE_FOCUSED"));
    // Withdrawal deletes the published state and desktop, as EWMH requires, and
    // forgets its publication; remapping starts from the application's own state.
    xcb_unmap_window(conn.get(), window);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition(
        [&] { return get_wm_state(conn, window, intern_atom(conn.get(), "WM_STATE")) == XCB_ICCCM_WM_STATE_WITHDRAWN; }
    ));
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_FOCUSED", false));
    CHECK_FALSE(has_state(conn, window, "_NET_WM_STATE_STICKY"));
    CHECK_FALSE(get_window_property_cardinal(conn.get(), window, intern_atom(conn.get(), "_NET_WM_DESKTOP")));
    REQUIRE(map_until_active(conn, window));
    CHECK_FALSE(has_state(conn, window, "_NET_WM_STATE_STICKY"));
    CHECK(has_state(conn, window, "_NET_WM_STATE_FOCUSED"));
}

TEST_CASE("Integration: state a withdrawn client wrote for its next map survives", "[integration][client_message][ewmh]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto net_wm_state = intern_atom(conn.get(), "_NET_WM_STATE");
    auto above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");
    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));
    // A toolkit's hide() and show() in one burst: withdraw, write the next initial
    // state on the withdrawn window, and map it again.
    xcb_unmap_window(conn.get(), window);
    send_withdrawal(conn, window);
    xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, window, net_wm_state, XCB_ATOM_ATOM, 32, 1, &above);
    map_window(conn, window);
    observe_title_after_events(conn, window);
    CHECK(has_state(conn, window, above));
}

TEST_CASE("Integration: LWM's own late writes do not survive a withdrawal", "[integration][client_message][ewmh]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    // Withdrawn before LWM handles the map: LWM publishes the state and desktop while
    // mapping it, and the notifications of those writes queue behind the withdrawal.
    xcb_map_window(conn.get(), window);
    xcb_unmap_window(conn.get(), window);
    send_withdrawal(conn, window);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition(
        [&] { return get_wm_state(conn, window, intern_atom(conn.get(), "WM_STATE")) == XCB_ICCCM_WM_STATE_WITHDRAWN; }
    ));
    ipc_ok("version");
    CHECK_FALSE(read_property32(conn.get(), window, intern_atom(conn.get(), "_NET_WM_STATE"), XCB_ATOM_ATOM));
    CHECK_FALSE(get_window_property_cardinal(conn.get(), window, intern_atom(conn.get(), "_NET_WM_DESKTOP")));
}

TEST_CASE(
    "Integration: client messages to invalid IDs and LWM's own windows are ignored",
    "[integration][client_message][edge]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));

    send_client_message(conn, 0xDEADBEEF, intern_atom(conn.get(), "_NET_WM_DESKTOP"), 1);
    // The supporting window lacks WM_DELETE_WINDOW, so a close would kill LWM's connection.
    auto supporting = supporting_wm_window(conn);
    REQUIRE(supporting.has_value());
    send_client_message(conn, *supporting, intern_atom(conn.get(), "_NET_CLOSE_WINDOW"), XCB_CURRENT_TIME, 2);
    observe_title_after_events(conn, w1);

    ipc_ok("version");
    REQUIRE(supporting_wm_window(conn) == supporting);
    REQUIRE(wait_for_active_window(conn, w1));
}

TEST_CASE(
    "Integration: move focused window updates source workspace focus",
    "[integration][client_message][workspace][focus]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    // Create two windows on workspace 0
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);

    REQUIRE(map_until_active(conn, w1));

    REQUIRE(map_until_active(conn, w2));

    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");

    // Move focused window (w2) to workspace 1
    send_client_message(conn, w2, net_wm_desktop, 1);

    // Wait for desktop property update
    REQUIRE(wait_for_property_cardinal(conn.get(), w2, net_wm_desktop, 1));

    REQUIRE(wait_for_active_window(conn, w1));

    // Switch to workspace 1 to verify w2 is there
    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    send_client_message(conn, conn.root(), net_current_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 1));

    REQUIRE(wait_for_active_window(conn, w2));
}

TEST_CASE(
    "Integration: desktop=0xFFFFFFFF sets sticky, which an invalid desktop request preserves",
    "[integration][client_message][workspace][sticky][edge]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");

    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));

    // Per EWMH, sticky windows have _NET_WM_DESKTOP = 0xFFFFFFFF.
    send_client_message(conn, window, net_wm_desktop, 0xFFFFFFFF);
    REQUIRE(wait_for_property_cardinal(conn.get(), window, net_wm_desktop, 0xFFFFFFFF));
    // _NET_WM_STATE is written after _NET_WM_DESKTOP; wait for it rather than racing it.
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_STICKY"));

    send_client_message(conn, window, net_wm_desktop, 99);
    observe_title_after_events(conn, window);
    REQUIRE(require_property_cardinal(conn.get(), window, net_wm_desktop) == 0xFFFFFFFF);
    REQUIRE(has_state(conn, window, "_NET_WM_STATE_STICKY"));
}

TEST_CASE(
    "Integration: _NET_ACTIVE_WINDOW honors _NET_WM_USER_TIME_WINDOW updates",
    "[integration][client_message][focus][user_time]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");

    xcb_window_t w1 = create_window(conn, 10, 10, 220, 160);
    REQUIRE(map_until_active(conn, w1));

    // Unmapped helper window for _NET_WM_USER_TIME updates.
    xcb_window_t user_time_window = create_window(conn, -1000, -1000, 1, 1);

    xcb_window_t w2 = create_window(conn, 60, 60, 220, 160);
    set_property(conn, w2, "_NET_WM_USER_TIME_WINDOW", XCB_ATOM_WINDOW, { &user_time_window, 1 });
    uint32_t initial_user_time = 100;
    set_property(conn, user_time_window, "_NET_WM_USER_TIME", XCB_ATOM_CARDINAL, { &initial_user_time, 1 });

    REQUIRE(map_until_active(conn, w2));

    // Update user time after manage; WM should consume PropertyNotify from user_time_window.
    uint32_t updated_user_time = 2000;
    set_property(conn, user_time_window, "_NET_WM_USER_TIME", XCB_ATOM_CARDINAL, { &updated_user_time, 1 });

    // Application request with stale timestamp should be denied once the WM has observed the helper update.
    observe_title_after_events(conn, w2);
    send_client_message(conn, w1, net_active_window, 1, 1500, 0, 0, 0);
    // Attention is an observable consequence of rejection, not a preexisting state.
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_DEMANDS_ATTENTION"));
    REQUIRE(wait_for_active_window(conn, w2));
    send_client_message(conn, w1, net_active_window, 1, 2500, 0, 0, 0);
    REQUIRE(wait_for_active_window(conn, w1));
    // Active-window publication precedes the deferred _NET_WM_STATE write.
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_DEMANDS_ATTENTION", false));
}

TEST_CASE(
    "Integration: _NET_ACTIVE_WINDOW source-1 timestamp zero is denied with attention",
    "[integration][client_message][focus][user_time]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");

    xcb_window_t w1 = create_window(conn, 10, 10, 220, 160);
    REQUIRE(map_until_active(conn, w1));

    xcb_window_t w2 = create_window(conn, 60, 60, 220, 160);
    REQUIRE(map_until_active(conn, w2));

    send_client_message(conn, w1, net_active_window, 1, 0, 0, 0, 0);

    REQUIRE(wait_for_active_window(conn, w2));
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_DEMANDS_ATTENTION"));
}

TEST_CASE(
    "Integration: accepted _NET_ACTIVE_WINDOW timestamp advances focus stealing user time",
    "[integration][client_message][focus][user_time]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");

    xcb_window_t w1 = create_window(conn, 10, 10, 220, 160);
    REQUIRE(map_until_active(conn, w1));

    xcb_window_t w2 = create_window(conn, 60, 60, 220, 160);
    REQUIRE(map_until_active(conn, w2));

    uint32_t accepted_time = 0xFFFFFF80u;
    uint32_t stale_time = 0xFFFFFF00u;
    send_client_message(conn, w1, net_active_window, 1, accepted_time, 0, 0, 0);
    REQUIRE(wait_for_active_window(conn, w1));

    send_client_message(conn, w2, net_active_window, 1, stale_time, 0, 0, 0);

    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_state(conn, w2, "_NET_WM_STATE_DEMANDS_ATTENTION"));
}

TEST_CASE(
    "Integration: _NET_ACTIVE_WINDOW timestamps remain ordered across wraparound",
    "[integration][client_message][focus][user_time][wraparound]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;
    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");

    xcb_window_t w1 = create_window(conn, 10, 10, 220, 160);
    REQUIRE(map_until_active(conn, w1));

    xcb_window_t w2 = create_window(conn, 60, 60, 220, 160);
    uint32_t initial_time = 0xFFFFFFD0U;
    set_property(conn, w2, "_NET_WM_USER_TIME", XCB_ATOM_CARDINAL, { &initial_time, 1 });
    REQUIRE(map_until_active(conn, w2));

    send_client_message(conn, w1, net_active_window, 1, 0xFFFFFFF0U, 0, 0, 0);
    REQUIRE(wait_for_active_window(conn, w1));

    // 0x20 is later than 0xfffffff0 in X's signed-delta ordering.
    send_client_message(conn, w2, net_active_window, 1, 0x00000020U, 0, 0, 0);
    REQUIRE(wait_for_active_window(conn, w2));

    // The accepted post-wrap timestamp must also have advanced w2's fallback
    // user_time, making an older post-wrap request stale.
    send_client_message(conn, w1, net_active_window, 1, 0x00000010U, 0, 0, 0);
    REQUIRE(wait_for_active_window(conn, w2));
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_DEMANDS_ATTENTION"));
}

TEST_CASE(
    "Integration: _NET_ACTIVE_WINDOW on iconic fullscreen-suppressed client sets attention",
    "[integration][client_message][focus][fullscreen][user_time]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n" + kHiding);
    auto& conn = test_env.conn;

    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");

    xcb_window_t suppressed = create_window(conn, 80, 80, 320, 180);
    REQUIRE(map_until_active(conn, suppressed));
    hide(conn, suppressed);
    REQUIRE(wait_for_state(conn, suppressed, "_NET_WM_STATE_HIDDEN"));

    xcb_window_t owner = create_window(conn, 10, 10, 640, 360);
    REQUIRE(map_until_active(conn, owner));
    request_state(conn, owner, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, owner, "_NET_WM_STATE_FULLSCREEN"));

    send_client_message(conn, suppressed, net_active_window, 1, 0xFFFFFF80u, 0, 0, 0);

    REQUIRE(wait_for_active_window(conn, owner));
    REQUIRE(wait_for_state(conn, suppressed, "_NET_WM_STATE_DEMANDS_ATTENTION"));
    REQUIRE(wait_for_state(conn, suppressed, "_NET_WM_STATE_HIDDEN"));
}

TEST_CASE(
    "Integration: an accepted activation moves keyboard focus despite an old request time",
    "[integration][client_message][focus][user_time]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;
    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");

    xcb_window_t w1 = create_window(conn, 10, 10, 220, 160);
    map_window(conn, w1);
    REQUIRE(wait_for_x_input_focus(conn, w1));
    xcb_window_t w2 = create_window(conn, 60, 60, 220, 160);
    map_window(conn, w2);
    REQUIRE(wait_for_x_input_focus(conn, w2));

    // No user interaction is known for w2, so any request time is accepted, but
    // this one precedes the server's last focus change.
    send_client_message(conn, w1, net_active_window, 1, 1, 0, 0, 0);
    REQUIRE(wait_for_active_window(conn, w1));
    CHECK(wait_for_x_input_focus(conn, w1));
}

TEST_CASE("Integration: a malformed _NET_WM_FULLSCREEN_MONITORS is ignored at admission", "[integration][fullscreen]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto* c = conn.get();
    auto hint = intern_atom(c, "_NET_WM_FULLSCREEN_MONITORS");
    auto window = create_window(conn, 10, 10, 200, 150);
    uint32_t const values[] = { 0, 0, 0, 0, 0 };
    auto length = GENERATE(3u, 5u);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, window, hint, XCB_ATOM_CARDINAL, 32, length, values);
    REQUIRE(map_until_active(conn, window));
    observe_title_after_events(conn, window);
    CHECK_FALSE(read_property32(c, window, hint, XCB_ATOM_CARDINAL));
}
