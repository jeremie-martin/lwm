/**
 * @file test_integration_focus_input.cpp
 * @brief Integration tests for X11 input focus correctness.
 *
 * These tests verify that the WM's _NET_ACTIVE_WINDOW property and the actual
 * X input focus (what determines keyboard delivery) stay in sync.  A divergence
 * means the window *looks* focused (border color) but the user cannot type in it.
 */

#include "wm_observations.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <optional>
#include <vector>

using namespace lwm::test;

namespace {

uint32_t observe_server_time(X11Connection& conn)
{
    auto clock_window = create_window(conn, 0, 0, 1, 1);
    auto marker = intern_atom(conn.get(), "_LWM_TEST_FOCUS_TIME");
    uint32_t value = 1;
    set_property(conn, clock_window, "_LWM_TEST_FOCUS_TIME", XCB_ATOM_CARDINAL, { &value, 1 });
    std::optional<uint32_t> timestamp;
    REQUIRE(wait_for_condition(
        [&]
        {
            for (auto const& property : drain_events<xcb_property_notify_event_t>(conn, XCB_PROPERTY_NOTIFY))
                if (property.window == clock_window && property.atom == marker)
                    timestamp = property.time;
            return timestamp.has_value();
        }
    ));
    REQUIRE(*timestamp != XCB_CURRENT_TIME);
    destroy_window(conn, clock_window);
    return *timestamp;
}

} // namespace

// For standard (Passive) windows, X input focus matches _NET_ACTIVE_WINDOW after
// mapping and after _NET_ACTIVE_WINDOW requests.
TEST_CASE(
    "Integration: X input focus matches _NET_ACTIVE_WINDOW for passive windows and activation requests",
    "[integration][focus][input]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));
    CHECK(wait_for_x_input_focus(conn, w1));
    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);
    REQUIRE(map_until_active(conn, w2));
    CHECK(wait_for_x_input_focus(conn, w2));

    for (auto window : { w1, w2 })
    {
        send_client_message(conn, window, intern_atom(conn.get(), "_NET_ACTIVE_WINDOW"), 2, XCB_CURRENT_TIME);
        REQUIRE(wait_for_active_window(conn, window));
        CHECK(wait_for_x_input_focus(conn, window));
    }
}

TEST_CASE("Integration: focus delivers WM_TAKE_FOCUS and reasserts keyboard focus", "[integration][focus][input]")
{
    bool accepts_input = GENERATE(false, true);
    CAPTURE(accepts_input);
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto take_focus = intern_atom(conn.get(), "WM_TAKE_FOCUS");
    auto protocols = intern_atom(conn.get(), "WM_PROTOCOLS");
    auto active = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");
    auto window = create_window(conn, 10, 10, 200, 150);
    set_wm_hints(conn, window, accepts_input);
    set_atoms(conn, window, "WM_PROTOCOLS", { take_focus });
    auto messages = [&] { return drain_events<xcb_client_message_event_t>(conn, XCB_CLIENT_MESSAGE); };
    auto require_delivery = [&](std::optional<uint32_t> timestamp = std::nullopt)
    {
        REQUIRE(wait_for_x_input_focus(conn, window));
        std::vector<xcb_client_message_event_t> received;
        REQUIRE(wait_for_condition(
            [&]
            {
                received = messages();
                return !received.empty();
            }
        ));
        REQUIRE(received.size() == 1);
        CHECK(received[0].response_type == (XCB_CLIENT_MESSAGE | 0x80));
        CHECK(received[0].window == window);
        CHECK(received[0].type == protocols);
        CHECK(received[0].format == 32);
        CHECK(received[0].data.data32[0] == take_focus);
        // A fresh server time, never older than the request that caused it.
        if (timestamp)
            CHECK(static_cast<int32_t>(received[0].data.data32[1] - *timestamp) >= 0);
    };
    REQUIRE(map_until_active(conn, window));
    require_delivery();

    // Use real server timestamps from an unmapped client-owned window. Invented
    // future/stale values can make X reject SetInputFocus for an unrelated reason.
    for (int iteration = 0; iteration < 2; ++iteration)
    {
        xcb_set_input_focus(conn.get(), XCB_INPUT_FOCUS_POINTER_ROOT, conn.root(), XCB_CURRENT_TIME);
        REQUIRE(wait_for_x_input_focus(conn, conn.root()));
        auto timestamp = observe_server_time(conn);
        send_client_message(conn, window, active, 1, timestamp);
        require_delivery(timestamp);
        CHECK(wait_for_active_window(conn, window));
    }

    // Withdrawing the protocol must stop delivery. Only clients accepting direct
    // input remain eligible; otherwise completion repairs focus to the root.
    xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, window, protocols, XCB_ATOM_ATOM, 32, 0, nullptr);
    observe_title_after_events(conn, window);
    REQUIRE(wait_for_x_input_focus(conn, accepts_input ? window : conn.root()));
    if (accepts_input)
    {
        xcb_set_input_focus(conn.get(), XCB_INPUT_FOCUS_POINTER_ROOT, conn.root(), XCB_CURRENT_TIME);
        REQUIRE(wait_for_x_input_focus(conn, conn.root()));
        send_client_message(conn, window, active, 2);
        REQUIRE(wait_for_x_input_focus(conn, window));
    }
    CHECK(messages().empty());
}

TEST_CASE("Integration: startup and restart give a child-focusing client a valid timestamp", "[integration][focus][input][restart]")
{
    bool restart = GENERATE(false, true);
    CAPTURE(restart);
    auto conn = connect_display();
    auto window = create_window(conn, 10, 10, 200, 150);
    auto child = xcb_generate_id(conn.get());
    xcb_create_window(conn.get(), XCB_COPY_FROM_PARENT, child, window, 0, 0, 100, 80, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, nullptr);
    auto protocols = intern_atom(conn.get(), "WM_PROTOCOLS");
    auto take_focus = intern_atom(conn.get(), "WM_TAKE_FOCUS");
    set_wm_hints(conn, window, false);
    set_atoms(conn, window, "WM_PROTOCOLS", { take_focus });
    xcb_map_window(conn.get(), child);
    map_window(conn, window);

    auto receive_focus = [&]
    {
        std::optional<uint32_t> timestamp;
        REQUIRE(wait_for_condition(
            [&]
            {
                for (auto const& message : drain_events<xcb_client_message_event_t>(conn, XCB_CLIENT_MESSAGE))
                    if (message.window == window && message.type == protocols && message.data.data32[0] == take_focus)
                        timestamp = message.data.data32[1];
                return timestamp.has_value();
            }
        ));
        return *timestamp;
    };

    auto wm = start_wm(conn);
    REQUIRE(wait_for_active_window(conn, window));
    auto timestamp = receive_focus();
    if (restart)
    {
        restart_wm(conn);
        timestamp = receive_focus();
    }

    // An ICCCM client rejects CurrentTime in WM_TAKE_FOCUS. With a valid server
    // timestamp it selects its input child, while LWM keeps the top-level active.
    auto focus_child = [&](uint32_t supplied_time)
    {
        CHECK(supplied_time != XCB_CURRENT_TIME);
        if (supplied_time != XCB_CURRENT_TIME)
        {
            xcb_set_input_focus(conn.get(), XCB_INPUT_FOCUS_POINTER_ROOT, child, supplied_time);
            xcb_flush(conn.get());
        }
        CHECK(wait_for_x_input_focus(conn, child));
        CHECK(wait_for_active_window(conn, window));
    };
    focus_child(timestamp);

    // A later external focus change makes a cached protocol timestamp stale.
    // The unmanaged clock window observes server time without notifying LWM.
    xcb_set_input_focus(conn.get(), XCB_INPUT_FOCUS_POINTER_ROOT, conn.root(), XCB_CURRENT_TIME);
    REQUIRE(wait_for_x_input_focus(conn, conn.root()));
    auto server_time = observe_server_time(conn);
    ipc_ok("window focus " + std::to_string(window));
    timestamp = receive_focus();
    CHECK(static_cast<int32_t>(timestamp - server_time) >= 0);
    focus_child(timestamp);
}

TEST_CASE("Integration: revealing a workspace preserves explicit focus under a stationary pointer", "[integration][focus][input][workspace]")
{
    bool take_focus = GENERATE(false, true);
    CAPTURE(take_focus);
    auto env = TestEnvironment::create("[workspaces]\nnames = ['one', 'two']\n");
    auto& conn = env.conn;
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 0, 0);
    auto first = create_window(conn, 10, 10, 200, 150);
    auto target = create_window(conn, 40, 40, 200, 150);
    if (take_focus)
        set_atoms(conn, target, "WM_PROTOCOLS", { intern_atom(conn.get(), "WM_TAKE_FOCUS") });
    REQUIRE(map_until_active(conn, first));
    REQUIRE(map_until_active(conn, target));
    auto tile = require_window_geometry(conn, first);

    ipc_ok("workspace switch 1");
    REQUIRE(is_hidden(conn, first));
    REQUIRE(is_hidden(conn, target));
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0,
                     tile.x + tile.width / 2, tile.y + tile.height / 2);
    observe_title_after_events(conn, target);

    ipc_ok("window focus " + std::to_string(target));
    // Order the assertion after any crossings generated by the reveal, including
    // events deferred while observing the WM_TAKE_FOCUS timestamp.
    observe_title_after_events(conn, target);
    CHECK_FALSE(is_hidden(conn, first));
    CHECK_FALSE(is_hidden(conn, target));
    CHECK(ipc_json("window list").at("focused") == target);
    CHECK(wait_for_x_input_focus(conn, target));
}
