#include "lwm/core/focus.hpp"
#include "state_fixture.hpp"
#include <catch2/catch_test_macros.hpp>

using namespace lwm;
using test::add;
using test::add_floating;

TEST_CASE(
    "Focus fallback uses tile recency, membership, sticky tiles, then floating recency",
    "[focus][policy]"
)
{
    auto state = test::state();
    for (xcb_window_t id : { 1, 2, 3 }) add(state, id);
    add(state, 4, { .workspace = 1 });
    add(state, 5, { .workspace = 2 });
    add_floating(state, 6);
    add_floating(state, 7);
    state.sticky(4, true);
    state.sticky(5, true);
    for (xcb_window_t id : { 2, 1, 3 }) test::focus(state, id);
    REQUIRE(focus::fallback(state, 0) == 3);
    test::iconic(state, 3, true);
    REQUIRE(focus::fallback(state, 0) == 1);
    test::iconic(state, 1, true);
    REQUIRE(focus::fallback(state, 0) == 2);
    test::iconic(state, 2, true);
    // Sticky tiles follow reverse workspace order.
    REQUIRE(focus::fallback(state, 0) == 5);
    state.erase(5);
    REQUIRE(focus::fallback(state, 0) == 4);
    state.sticky(4, false);
    // Then the most recent visible floating client.
    REQUIRE(focus::fallback(state, 0) == 7);
    test::focus(state, 6);
    REQUIRE(focus::fallback(state, 0) == 6);
    test::iconic(state, 6, true);
    test::iconic(state, 7, true);
    REQUIRE(focus::fallback(state, 0) == XCB_NONE);
}

TEST_CASE("Automatic focus excludes clients that cannot hold focus", "[focus][policy]")
{
    auto state = test::state(2);
    add(state, 1);
    REQUIRE(focus::fallback(state, 0) == 1);
    SECTION("Iconic") { test::iconic(state, 1, true); }
    SECTION("Other monitor")
    {
        state.relocate(1, 1, 0).value();
        REQUIRE(focus::fallback(state, 1) == 1);
    }
    SECTION("Hidden workspace") { state.relocate(1, 0, 1).value(); }
    SECTION("Neither input protocol") { state.focus_hints(1, false, false); }
    SECTION("Fullscreen suppression")
    {
        add(state, 2);
        state.fullscreen(2, true);
        REQUIRE(focus::fallback(state, 0) == 2);
        state.focus_hints(2, false, false);
    }
    auto fullscreen = state.fullscreen_visibility();
    CHECK(state.focusable(state.require(1), fullscreen) == (state.require(1).monitor == 1));
    REQUIRE(focus::fallback(state, 0) == XCB_NONE);
    REQUIRE(focus::cycle_target(focus::recent_order(state), state, 0, XCB_NONE, true) == XCB_NONE);
}

TEST_CASE("Fullscreen transients and either input protocol keep focus eligibility", "[focus][policy]")
{
    auto state = test::state();
    add(state, 1);
    add_floating(state, 2);
    state.fullscreen(1, true);
    state.transient(2, 1);
    state.focus_hints(2, false, true);
    CHECK(state.focusable(state.require(2)));
    state.focus_hints(2, true, false);
    CHECK(state.focusable(state.require(2)));
    state.transient(2, XCB_NONE);
    CHECK_FALSE(state.focusable(state.require(2)));
}

TEST_CASE("MRU traversal keeps its order but reads eligibility and lifetime live", "[focus][policy]")
{
    auto state = test::state();
    add(state, 1);
    add_floating(state, 2);
    add(state, 3);
    add(state, 4);
    for (xcb_window_t id : { 1, 2, 3, 4 }) test::focus(state, id);
    auto order = focus::recent_order(state);
    REQUIRE(order == std::vector<xcb_window_t>{ 4, 3, 2, 1 });
    xcb_window_t current = 4;
    for (xcb_window_t expected : { 3, 2, 1, 4 })
    {
        current = focus::cycle_target(order, state, 0, current, true);
        REQUIRE(current == expected);
        test::focus(state, current);
    }
    REQUIRE(focus::cycle_target(order, state, 0, 4, false) == 1);
    state.erase(3);
    test::iconic(state, 2, true);
    REQUIRE(focus::cycle_target(order, state, 0, 4, true) == 1);
    test::iconic(state, 2, false);
    REQUIRE(focus::cycle_target(order, state, 0, 4, true) == 2);
    REQUIRE(focus::cycle_target(order, state, 0, 999, true) == 4);
    REQUIRE(focus::cycle_target(order, state, 0, 999, false) == 1);
    REQUIRE(focus::cycle_target({ }, state, 0, 4, false) == XCB_NONE);
}

TEST_CASE("Monitor index at point uses half-open monitor bounds", "[focus][monitor]")
{
    std::vector monitors{ test::monitor("A", -1000), test::monitor("B", 0), test::monitor("C", 1000) };
    CHECK(monitor_at(monitors, -500, 10) == 0);
    CHECK(monitor_at(monitors, 999, 10) == 1);
    CHECK(monitor_at(monitors, 1000, 10) == 2);
    CHECK_FALSE(monitor_at(monitors, 2000, 10));
    CHECK_FALSE(monitor_at(monitors, 10, 800));
    CHECK_FALSE(monitor_at({ }, 0, 0));
}

TEST_CASE("Only completed focus contributes to recency", "[focus][state]")
{
    auto state = test::state();
    add(state, 1);
    add_floating(state, 2);
    add(state, 3);
    state.floating(3, true);
    for (auto const& [id, client] : state.clients()) CHECK(client.mru_order == 0);
    state.focus(1, 10);
    state.focus(2, 20);
    CHECK(state.require(1).mru_order == 0);
    CHECK(state.settle().focus_requested);
    CHECK(state.require(1).mru_order == 0);
    CHECK(state.require(1).user_time == 0);
    CHECK(state.require(2).mru_order == 1);
    CHECK(state.require(2).user_time == 20);
    CHECK_FALSE(state.settle().focus_requested);
    CHECK(state.require(2).mru_order == 1);

    state.focus(3);
    test::iconic(state, 3, true);
    state.settle();
    CHECK(state.active_window() == 1);
    CHECK(state.require(1).mru_order == 2);
    CHECK(state.require(3).mru_order == 0);
    test::configure(state, [](Config&) { });
    state.focus(XCB_NONE); // A released focus stays empty until a later choice.
    state.settle();
    CHECK(state.active_window() == XCB_NONE);
}

TEST_CASE("Activation owns restoration and placement and refuses ineligible clients", "[focus][state]")
{
    auto state = test::state(2);
    add(state, 1);
    add(state, 2, { .monitor = 1, .workspace = 2 });
    test::focus(state, 1);
    test::iconic(state, 2, true);
    state.focus(2, 42);
    CHECK_FALSE(state.require(2).iconic);
    CHECK(state.focused_monitor() == 1);
    CHECK(state.monitors()[1].current_workspace == 2);
    CHECK(state.active_window() == 2);
    CHECK(state.settle().focus_requested);
    CHECK(state.require(2).user_time == 42);

    SECTION("Unknown ID") { state.focus(99); }
    SECTION("No input protocol")
    {
        state.focus_hints(1, false, false);
        state.focus(1);
    }
    state.settle();
    CHECK(state.active_window() == 2);
    CHECK(state.focused_monitor() == 1);
}

TEST_CASE("Settling repairs focus after domain operations without caller cleanup", "[focus][state]")
{
    auto state = test::state(2);
    add(state, 1);
    add(state, 2);
    add(state, 3, { .workspace = 1 });
    test::focus(state, 2);
    SECTION("Minimize")
    {
        test::iconic(state, 2, true);
        state.settle();
        CHECK(state.active_window() == 1);
    }
    SECTION("Switch workspace")
    {
        state.switch_workspace(0, 1).value();
        CHECK(state.active_window() == 3);
    }
    SECTION("Move to hidden workspace keeps the source monitor focused")
    {
        state.relocate(2, 1, 1).value();
        state.settle();
        CHECK(state.active_window() == 1);
        CHECK(state.focused_monitor() == 0);
        state.focus_monitor(1);
        state.switch_workspace(1, 1).value();
        CHECK(state.active_window() == 2);
    }
    SECTION("Move to a shown workspace follows the active client")
    {
        state.relocate(2, 1, 0).value();
        CHECK(state.active_window() == 2);
        CHECK(state.focused_monitor() == 1);
    }
}

TEST_CASE("Settling cancels an invalidated drag and repairs focus", "[focus][state][drag][fullscreen]")
{
    auto state = test::state();
    add(state, 1);
    add(state, 2);
    add_floating(state, 3);
    state.transient(3, 2);
    state.focus(1);
    SECTION("Window drag")
    {
        state.begin_drag(State::Grip{ 1, floating::ResizeEdge::None }, 100, 100, 1);
    }
    SECTION("Split drag")
    {
        auto split = state.split_at(500, 400);
        REQUIRE(split);
        state.begin_drag(*split, 500, 400, 1);
    }
    REQUIRE(state.drag());
    state.fullscreen(2, true);
    auto settled = state.settle();
    CHECK_FALSE(state.drag());
    CHECK(settled.focus_requested);
    CHECK(state.active_window() == 2);
}

TEST_CASE("Tile destination preference does not manufacture focus history", "[focus][state]")
{
    auto state = test::state();
    add(state, 1, { .workspace = 1 });
    add(state, 2);
    add(state, 3, { .workspace = 1 });
    test::focus(state, 1);
    state.switch_workspace(0, 0).value();
    state.relocate(2, 0, 1).value();
    state.switch_workspace(0, 1).value();
    CHECK(focus::fallback(state, 0) == 2);
    CHECK(state.require(2).mru_order == 0);
    SECTION("An actual tiled focus supersedes the preference") { test::focus(state, 3); }
    SECTION("Removing the preferred client clears its preference") { state.erase(2); }
    SECTION("Minimizing the preferred client clears its preference") { test::iconic(state, 2, true); }
    CHECK(state.monitors()[0].current().preferred_tile == XCB_NONE);
    state.settle();
    CHECK(focus::fallback(state, 0) == state.active_window());
}

TEST_CASE("Focus history survives restart without a capacity or synthetic entries", "[focus][restart][state]")
{
    auto source = test::state();
    for (xcb_window_t id = 1; id <= 20; ++id) add(source, id);
    // Registration order deliberately disagrees with the oldest actual focus.
    test::focus(source, 2);
    test::focus(source, 1);
    for (xcb_window_t id = 3; id <= 20; ++id) test::focus(source, id);
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    auto restored = test::state();
    std::vector<WindowObservation> observed;
    for (xcb_window_t id = 20; id > 0; --id) observed.push_back(test::observe(source.require(id)));
    restored.restore(*snapshot);
    restored.adopt(observed);
    CHECK(focus::recent_order(restored) == focus::recent_order(source));
    for (auto* state : { &source, &restored })
    {
        for (xcb_window_t id = 3; id <= 20; ++id) test::iconic(*state, id, true);
        CHECK(focus::fallback(*state, 0) == 1);
        test::iconic(*state, 1, true);
        CHECK(focus::fallback(*state, 0) == 2);
    }
}

TEST_CASE("Focus traversal continues when an unrelated window maps", "[focus][state]")
{
    auto state = test::state();
    for (xcb_window_t id : { 1, 2, 3 })
    {
        add(state, id);
        test::focus(state, id);
    }
    REQUIRE(state.cycle_focus(true));
    state.settle();
    REQUIRE(state.active_window() == 2);
    add(state, 4, { .workspace = 1 }); // Hidden: it takes no focus.
    state.settle();
    REQUIRE(state.active_window() == 2);
    REQUIRE(state.cycle_focus(true));
    CHECK(state.active_window() == 1);
}

TEST_CASE("Recorded user time follows each explicit focus across wraparound", "[focus][state]")
{
    auto state = test::state();
    add(state, 1);
    add(state, 2);
    state.focus(1, 0x10);
    state.settle();
    state.focus(2, 0x20);
    state.settle();
    // Refocusing after more than 2^31 ms looks older in serial order, yet it is the latest.
    state.focus(1, 0x90000010);
    state.settle();
    CHECK(state.require(1).user_time == 0x90000010);
    state.request_activation(2, true, 0x90000020);
    state.settle();
    CHECK(state.active_window() == 2);
}
