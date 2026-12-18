#include "wm_observations.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <optional>
#include <xcb/xcb_icccm.h>

using namespace lwm::test;

namespace {

constexpr char const* demands_attention = "_NET_WM_STATE_DEMANDS_ATTENTION";

bool has_wm_hints_urgency(X11Connection& conn, xcb_window_t window)
{
    constexpr uint32_t XUrgencyHint = 256;
    xcb_icccm_wm_hints_t hints;
    if (xcb_icccm_get_wm_hints_reply(conn.get(), xcb_icccm_get_wm_hints(conn.get(), window), &hints, nullptr))
        return (hints.flags & XUrgencyHint) != 0;
    return false;
}

// Both the EWMH state and the ICCCM hint show urgency, or neither does.
bool wait_for_urgency(X11Connection& conn, xcb_window_t window, bool urgent)
{
    return wait_for_condition(
        [&]
        { return has_state(conn, window, demands_attention) == urgent && has_wm_hints_urgency(conn, window) == urgent; }
    );
}

// Maps two windows; the second is active.
std::pair<xcb_window_t, xcb_window_t> map_two_windows(X11Connection& conn)
{
    xcb_window_t first = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, first));
    xcb_window_t second = create_window(conn, 40, 40, 200, 150);
    REQUIRE(map_until_active(conn, second));
    return { first, second };
}

void request_attention(xcb_window_t window) { ipc_ok("window attention " + std::to_string(window)); }

void delete_wm_hints(X11Connection& conn, xcb_window_t window)
{
    set_property(conn, window, "WM_HINTS", XCB_ATOM_WM_HINTS, { });
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// window attention IPC command tests
// ─────────────────────────────────────────────────────────────────────────────

TEST_CASE("Integration: window attention marks exactly one managed window", "[integration][notify_attention]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    set_window_wm_class(conn, w1, "ghostty", "Ghostty");
    REQUIRE(map_until_active(conn, w1));
    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);
    set_window_wm_class(conn, w2, "ghostty", "Ghostty");
    REQUIRE(map_until_active(conn, w2));

    SECTION("By exact window ID even when names are ambiguous")
    {
        request_attention(w1);
        REQUIRE(wait_for_urgency(conn, w1, true));
        REQUIRE_FALSE(has_state(conn, w2, demands_attention));
    }
    SECTION("Ignored on the active window")
    {
        // The user is already focused on the window — no urgency needed.
        REQUIRE(send_ipc_command("window attention " + std::to_string(w2)) == "ok");
        REQUIRE_FALSE(has_state(conn, w2, demands_attention));
    }
    SECTION("Cleared on focus")
    {
        request_attention(w1);
        REQUIRE(wait_for_state(conn, w1, demands_attention));
        // Focus w1 — both EWMH and ICCCM urgency should clear
        send_client_message(conn, w1, intern_atom(conn.get(), "_NET_ACTIVE_WINDOW"), 2);
        REQUIRE(wait_for_active_window(conn, w1));
        REQUIRE(wait_for_urgency(conn, w1, false));
    }
    SECTION("An unmanaged window ID is rejected")
    {
        auto result = run_lwmctl(test_env.wm, { "window", "attention", "0" });
        REQUIRE(result.has_value());
        REQUIRE(result->exit_code == 1);
        REQUIRE(result->stderr_text.find("unknown window") != std::string::npos);
        REQUIRE_FALSE(has_state(conn, w1, demands_attention));
        REQUIRE_FALSE(has_wm_hints_urgency(conn, w1));
    }
}

TEST_CASE(
    "Integration: WM-initiated urgency survives app WM_HINTS rewrite",
    "[integration][notify_attention][wm_hints]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto [w1, w2] = map_two_windows(conn);

    bool app_urgent = GENERATE(false, true);
    bool delete_hints = GENERATE(false, true);
    CAPTURE(app_urgent, delete_hints);
    if (app_urgent)
    {
        set_wm_hints(conn, w1, true, true);
        observe_title_after_events(conn, w1);
        REQUIRE(has_state(conn, w1, demands_attention));
    }

    // Mark w1 urgent via WM IPC (WM-initiated urgency).
    request_attention(w1);
    REQUIRE(wait_for_state(conn, w1, demands_attention));

    // Withdrawing the app request must preserve outstanding WM urgency,
    // whether the hint is cleared or the entire property is deleted.
    if (delete_hints)
        delete_wm_hints(conn, w1);
    else
        set_wm_hints(conn, w1, true);

    // Urgency should still be present once the WM has handled the rewrite.
    observe_title_after_events(conn, w1);
    REQUIRE(has_state(conn, w1, demands_attention));
    REQUIRE(has_wm_hints_urgency(conn, w1));

    // Focusing w1 should still clear urgency as before.
    send_client_message(conn, w1, intern_atom(conn.get(), "_NET_ACTIVE_WINDOW"), 2);
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_urgency(conn, w1, false));
}

TEST_CASE(
    "Integration: WM-initiated urgency survives app _NET_WM_STATE remove and toggle",
    "[integration][notify_attention][wm_state]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto [w1, w2] = map_two_windows(conn);

    request_attention(w1);
    REQUIRE(wait_for_state(conn, w1, demands_attention));

    for (auto action : { StateAction::remove, StateAction::toggle })
    {
        request_state(conn, w1, action, demands_attention);
        observe_title_after_events(conn, w1);
        REQUIRE(has_state(conn, w1, demands_attention));
        REQUIRE(has_wm_hints_urgency(conn, w1));
    }

    send_client_message(conn, w1, intern_atom(conn.get(), "_NET_ACTIVE_WINDOW"), 2);
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_urgency(conn, w1, false));
}

TEST_CASE("Integration: app-only urgency clears on app WM_HINTS rewrite", "[integration][notify_attention][wm_hints]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto [w1, w2] = map_two_windows(conn);

    set_wm_hints(conn, w1, true, true);
    REQUIRE(wait_for_urgency(conn, w1, true));

    bool delete_hints = GENERATE(false, true);
    CAPTURE(delete_hints);
    if (delete_hints)
        delete_wm_hints(conn, w1);
    else
        set_wm_hints(conn, w1, true);
    REQUIRE(wait_for_urgency(conn, w1, false));
}

TEST_CASE(
    "Integration: app-only urgency survives restart as app-owned state",
    "[integration][notify_attention][restart][wm_state]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto [w1, w2] = map_two_windows(conn);

    set_wm_hints(conn, w1, true, true);
    REQUIRE(wait_for_urgency(conn, w1, true));

    restart_wm(conn);
    REQUIRE(wait_for_active_window(conn, w2));
    // Urgency properties outlive the old WM; first prove the new one has adopted w1.
    observe_title_after_events(conn, w1);
    REQUIRE(wait_for_urgency(conn, w1, true));

    request_state(conn, w1, StateAction::remove, demands_attention);
    REQUIRE(wait_for_urgency(conn, w1, false));
}

TEST_CASE(
    "Integration: WM-initiated urgency survives restart and later WM_HINTS rewrites",
    "[integration][notify_attention][restart][wm_hints]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto [w1, w2] = map_two_windows(conn);

    request_attention(w1);
    REQUIRE(wait_for_urgency(conn, w1, true));

    restart_wm(conn);
    // Urgency properties outlive the old WM; first prove the new one has adopted w1.
    observe_title_after_events(conn, w1);
    REQUIRE(wait_for_urgency(conn, w1, true));

    set_wm_hints(conn, w1, true);
    observe_title_after_events(conn, w1);
    REQUIRE(wait_for_urgency(conn, w1, true));

    send_client_message(conn, w1, intern_atom(conn.get(), "_NET_ACTIVE_WINDOW"), 2);
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_state(conn, w1, demands_attention, false));
}

TEST_CASE("Integration: mirrored urgency refreshes panels without changing the client list", "[integration][notify_attention]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto [first, second] = map_two_windows(conn);
    observe_title_after_events(conn, second);

    auto client_list = intern_atom(conn.get(), "_NET_CLIENT_LIST");
    auto windows = get_window_property_windows(conn.get(), conn.root(), client_list);
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(conn.get(), conn.root(), XCB_CW_EVENT_MASK, &mask);
    auto notifications = [&]
    {
        // The round trip collects events after the already-completed WM operation.
        REQUIRE(get_window_property_windows(conn.get(), conn.root(), client_list) == windows);
        return std::ranges::count_if(
            drain_events<xcb_property_notify_event_t>(conn, XCB_PROPERTY_NOTIFY),
            [&](auto const& property) { return property.window == conn.root() && property.atom == client_list; }
        );
    };
    notifications();

    auto attention = "window attention " + std::to_string(first);
    REQUIRE(send_ipc_command(attention) == "ok");
    CHECK(notifications() == 1);
    CHECK(has_wm_hints_urgency(conn, first));
    REQUIRE(send_ipc_command(attention) == "ok");
    CHECK(notifications() == 0);

    // Restoring a withdrawn mirror also refreshes panels, without changing intent. A
    // query orders after the hint change without touching state, as a title would.
    set_wm_hints(conn, first, true);
    REQUIRE(send_ipc_command("version"));
    CHECK(notifications() == 1);
    CHECK(has_wm_hints_urgency(conn, first));

    REQUIRE(send_ipc_command("window focus " + std::to_string(first)) == "ok");
    CHECK(notifications() == 1);
    CHECK_FALSE(has_wm_hints_urgency(conn, first));
}

TEST_CASE("Integration: active window rejects app urgency hints", "[integration][notify_attention][wm_hints]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));

    set_wm_hints(conn, window, true, true);
    observe_title_after_events(conn, window);
    REQUIRE_FALSE(has_wm_hints_urgency(conn, window));
    REQUIRE_FALSE(has_state(conn, window, demands_attention));
    REQUIRE(wait_for_active_window(conn, window));
}
