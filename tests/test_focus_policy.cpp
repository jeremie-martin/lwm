#include "state_fixture.hpp"
#include <catch2/catch_test_macros.hpp>

using namespace lwm;
using test::add;
using test::add_floating;

TEST_CASE("Focus returns to the most recently used window of any kind on its monitor", "[focus][policy]")
{
    auto state = test::state(2);
    add(state, 1);
    add_floating(state, 2);
    add(state, 3, { .workspace = 1 });
    state.sticky(3, true);
    add_floating(state, 4);
    add(state, 5, { .monitor = 1 });
    for (xcb_window_t id : { 1, 3, 5, 2, 4 }) test::focus(state, id);
    auto after_closing = [&](xcb_window_t id)
    {
        state.erase(id);
        state.settle();
        return state.active_window();
    };
    CHECK(after_closing(4) == 2);
    SECTION("Closing") { CHECK(after_closing(2) == 3); }
    SECTION("Hiding")
    {
        test::iconic(state, 2, true);
        state.settle();
        CHECK(state.active_window() == 3);
    }
    SECTION("Leaving a workspace and coming back")
    {
        state.switch_workspace(0, 1).value();
        state.settle();
        CHECK(state.active_window() == 3); // The sticky tile is all there is.
        state.sticky(3, false);
        state.switch_workspace(0, 2).value();
        state.settle();
        CHECK(state.active_window() == XCB_NONE);
        state.switch_workspace(0, 0).value();
        CHECK(state.active_window() == 2);
        return;
    }
    CHECK(after_closing(3) == 1);
    CHECK(after_closing(1) == XCB_NONE); // Another monitor's window is not a replacement.
}

TEST_CASE("Going to a monitor focuses its last used window however one gets there", "[focus][policy]")
{
    auto state = test::state(3);
    add(state, 1);
    add(state, 2, { .monitor = 1 });
    add_floating(state, 3, 1);
    for (xcb_window_t id : { 3, 2, 1 }) test::focus(state, id);
    SECTION("Command") { state.navigate_monitor(1); }
    SECTION("Pointer over a gap") { state.hover(XCB_NONE, 1003, 5); }
    SECTION("Pager") { state.switch_desktop(state.desktop_index(1, 0)); }
    CHECK(state.active_window() == 2);
    // A gap on the monitor in use changes nothing.
    auto revision = state.revision();
    state.hover(XCB_NONE, 1005, 5);
    CHECK(state.revision() == revision);
    // An empty monitor is still selected.
    state.hover(XCB_NONE, 2500, 5);
    state.settle();
    CHECK(state.active_window() == XCB_NONE);
    CHECK(state.focused_monitor() == 2);
}

TEST_CASE("A window arriving out of sight is found first, however it was sent", "[focus][policy][admission]")
{
    auto state = test::state();
    add(state, 1, { .workspace = 1 });
    add(state, 2);
    for (xcb_window_t id : { 1, 2 }) test::focus(state, id);
    WindowObservation window{ .id = 3 };
    SECTION("By the application") { window.desktop = 1; }
    SECTION("By a rule")
    {
        test::configure(state, [](Config& config) { config.rules = { { .transient = true, .actions = { .workspace = 1 } } }; });
        window.properties.transient_for = 99;
    }
    state.admit(window);
    state.settle();
    CHECK(state.active_window() == 2);
    state.switch_workspace(0, 1).value();
    CHECK(state.active_window() == 3);
}

TEST_CASE("A window that asks for no focus takes it only when nothing else can", "[focus][policy][admission]")
{
    auto state = test::state();
    add(state, 1);
    add(state, 2);
    for (xcb_window_t id : { 1, 2 }) test::focus(state, id);
    state.admit({ .id = 3, .unfocused = true });
    state.settle();
    CHECK(state.active_window() == 2);
    // It never counts as recently used, so closing a window skips it.
    state.erase(2);
    state.settle();
    CHECK(state.active_window() == 1);
    state.erase(1);
    state.settle();
    CHECK(state.active_window() == 3);
}

TEST_CASE("Applications cannot act on a time before the user's last choice", "[focus][policy]")
{
    auto state = test::state();
    for (xcb_window_t id : { 1, 2, 3 }) add(state, id);
    state.focus(1, 50);
    state.settle();
    state.focus(2, 100);
    state.settle();
    // Closing the chosen window does not forget when it was chosen.
    state.erase(2);
    state.settle(500);
    REQUIRE(state.active_window() == 1);
    state.request_activation(3, true, 70);
    CHECK(state.active_window() == 1);
    CHECK(state.require(3).urgency.wm);
    // The replacement was LWM's choice, so a request between the two is still newer.
    state.request_activation(3, true, 200);
    CHECK(state.active_window() == 3);
}

TEST_CASE("Automatic focus excludes clients that cannot hold focus", "[focus][policy]")
{
    auto state = test::state(2);
    add(state, 1);
    REQUIRE(state.fallback(0) == 1);
    SECTION("Iconic") { test::iconic(state, 1, true); }
    SECTION("Other monitor")
    {
        state.relocate(1, 1, 0).value();
        REQUIRE(state.fallback(1) == 1);
    }
    SECTION("Hidden workspace") { state.relocate(1, 0, 1).value(); }
    SECTION("Neither input protocol") { test::focus_hints(state, 1, false, false); }
    SECTION("Fullscreen suppression")
    {
        add(state, 2);
        state.fullscreen(2, true);
        REQUIRE(state.fallback(0) == 2);
        test::focus_hints(state, 2, false, false);
    }
    CHECK(state.focusable(state.require(1)) == (state.require(1).monitor == 1));
    REQUIRE(state.fallback(0) == XCB_NONE);
    REQUIRE_FALSE(state.cycle_focus(true));
}

TEST_CASE("Fullscreen transients and either input protocol keep focus eligibility", "[focus][policy]")
{
    auto state = test::state();
    add(state, 1);
    add_floating(state, 2);
    state.fullscreen(1, true);
    test::transient(state, 2, 1);
    test::focus_hints(state, 2, false, true);
    CHECK(state.focusable(state.require(2)));
    test::focus_hints(state, 2, true, false);
    CHECK(state.focusable(state.require(2)));
    test::transient(state, 2, XCB_NONE);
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
    auto cycle = [&](bool forward)
    {
        REQUIRE(state.cycle_focus(forward));
        state.settle();
        return state.active_window();
    };
    // Traversal keeps the order it started with, 4 3 2 1, while recency changes.
    for (xcb_window_t expected : { 3, 2, 1, 4 }) REQUIRE(cycle(true) == expected);
    REQUIRE(cycle(false) == 1);
    REQUIRE(cycle(true) == 4);
    state.erase(3);
    test::iconic(state, 2, true);
    REQUIRE(cycle(true) == 1);
    test::iconic(state, 2, false);
    REQUIRE(cycle(true) == 4);
    REQUIRE(cycle(true) == 2);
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
    auto recency = [&](xcb_window_t id) { return state.require(id).mru_order; };
    auto arrived = recency(1);
    state.focus(1, 10);
    state.focus(2, 20);
    CHECK(state.settle());
    CHECK(recency(1) == arrived);
    auto used = recency(2);
    CHECK(used > recency(3));
    CHECK_FALSE(state.settle());
    CHECK(recency(2) == used);

    state.focus(3);
    test::iconic(state, 3, true);
    state.settle();
    CHECK(state.active_window() == 2);
    CHECK(recency(2) > used);
    CHECK(recency(3) < used);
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
    CHECK(state.settle());

    SECTION("Unknown ID") { state.focus(99); }
    SECTION("No input protocol")
    {
        test::focus_hints(state, 1, false, false);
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
    test::transient(state, 3, 2);
    state.focus(2);
    state.settle();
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
    CHECK(settled);
    CHECK(state.active_window() == 2);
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
    for (xcb_window_t id = 1; id <= 20; ++id) CHECK(restored.require(id).mru_order == source.require(id).mru_order);
    for (auto* state : { &source, &restored })
    {
        for (xcb_window_t id = 3; id <= 20; ++id) test::iconic(*state, id, true);
        CHECK(state->fallback(0) == 1);
        test::iconic(*state, 1, true);
        CHECK(state->fallback(0) == 2);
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
    state.request_activation(2, true, 0x9000000F);
    CHECK(state.active_window() == 1);
    state.request_activation(2, true, 0x90000020);
    state.settle();
    CHECK(state.active_window() == 2);
}
