#include "state_fixture.hpp"
#include <catch2/catch_test_macros.hpp>

using namespace lwm;
using test::add;
using test::add_floating;

namespace {
constexpr uint16_t super = XCB_MOD_MASK_4;

State bound(size_t monitors = 1)
{
    auto state = test::state(monitors);
    test::configure(state, [](Config& config) {
        config.appearance.border_width = 0;
        config.mousebinds = { { { super, 1 }, MouseGrip::Move }, { { super, 3 }, MouseGrip::Resize } };
    });
    return state;
}

// Presses and takes hold, as the shell does once it owns the pointer.
void press(State& state, xcb_window_t window, int16_t x, int16_t y, uint8_t button, uint16_t modifiers = super)
{
    auto result = state.press(window, x, y, button, modifiers, 1000);
    REQUIRE(result.drag);
    state.begin_drag(*result.drag);
    state.settle();
}

Geometry frame(State const& state, xcb_window_t id) { return state.frame(state.require(id)); }
}

TEST_CASE("A click that never moves changes nothing but focus", "[state][drag]")
{
    auto state = bound();
    for (xcb_window_t id : { 1, 2, 3 }) add(state, id);
    add(state, 4, { .workspace = 1 });
    xcb_window_t window = 1;
    uint8_t button = 1;
    SECTION("Moving a tile") { }
    SECTION("Resizing a tile") { button = 3; }
    SECTION("Moving in monocle")
    {
        state.layout(0, LayoutStrategy::Monocle);
        window = 3;
    }
    SECTION("Moving a sticky tile of another workspace")
    {
        state.sticky(4, true);
        window = 4;
    }
    SECTION("Moving a maximized window")
    {
        add_floating(state, 5);
        state.maximize(5, true, true);
        window = 5;
    }
    SECTION("Resizing a split") { window = XCB_NONE; }
    test::focus(state, window ? window : 1);
    auto graph = state.monitors();
    auto displayed = window ? frame(state, window) : Geometry{ };
    auto mode = state.require(window ? window : 1).mode;
    auto y = static_cast<int16_t>(window ? 50 : frame(state, 2).y + frame(state, 2).height + 5);
    auto x = static_cast<int16_t>(window ? displayed.x + 100 : 750);
    press(state, window, x, y, window ? button : 1, window ? super : 0);
    state.release(x, y, window ? button : 1);
    state.settle();
    CHECK_FALSE(state.drag());
    CHECK(state.monitors() == graph);
    CHECK(state.require(window ? window : 1).mode == mode);
}

TEST_CASE("Resizing a tile floats it where it is displayed", "[state][drag]")
{
    auto state = bound();
    add(state, 1);
    add(state, 2);
    // An older floating rectangle elsewhere must not pull it away from the pointer.
    state.floating(1, true);
    state.geometry(1, { 600, 500, 150, 100 });
    state.floating(1, false);
    auto tile = frame(state, 1);
    press(state, 1, tile.x + tile.width - 50, tile.y + tile.height - 50, 3);
    CHECK(state.require(1).tiled());
    state.drag_to(tile.x + tile.width - 40, tile.y + tile.height - 30);
    CHECK_FALSE(state.require(1).tiled());
    CHECK(frame(state, 1) == Geometry{ tile.x, tile.y, static_cast<uint16_t>(tile.width + 10), static_cast<uint16_t>(tile.height + 20) });
}

TEST_CASE("Resizing moves the corner nearest the pointer", "[state][drag]")
{
    auto state = bound();
    add(state, 1, { .floating = true, .geometry = { 300, 200, 300, 200 } });
    struct Case
    {
        int16_t x, y;
        Geometry expected;
    };
    for (auto const& [x, y, expected] : { Case{ 310, 210, { 320, 230, 280, 170 } }, Case{ 590, 210, { 300, 230, 320, 170 } },
                                          Case{ 310, 390, { 320, 200, 280, 230 } }, Case{ 590, 390, { 300, 200, 320, 230 } } })
    {
        CAPTURE(x, y);
        state.geometry(1, { 300, 200, 300, 200 });
        press(state, 1, x, y, 3);
        state.release(x + 20, y + 30, 3);
        CHECK(frame(state, 1) == expected);
    }
}

TEST_CASE("Moving a maximized window restores its size under the pointer", "[state][drag]")
{
    auto state = bound();
    add(state, 1, { .floating = true, .geometry = { 300, 200, 300, 200 } });
    bool vertical = true;
    SECTION("Both axes") { }
    SECTION("One axis keeps the other where it was") { vertical = false; }
    state.maximize(1, true, vertical);
    // Halfway along the title: still halfway once restored.
    int16_t y = vertical ? 0 : 200;
    press(state, 1, 500, y, 1);
    state.drag_to(520, y + 40);
    CHECK(frame(state, 1) == Geometry{ 370, static_cast<int16_t>(y + 40), 300, 200 });
    state.drag_to(500, y); // Returning keeps it restored.
    CHECK(frame(state, 1) == Geometry{ 350, y, 300, 200 });
}

TEST_CASE("A split follows the pointer through layout changes until it is gone", "[state][drag]")
{
    auto state = bound();
    for (xcb_window_t id : { 1, 2, 3 }) add(state, id);
    auto hit = state.split_at(503, 400);
    REQUIRE(hit);
    state.begin_drag({ *hit, 503, 400, 1 });
    state.drag_to(603, 400);
    auto divider = [&] { return frame(state, 1).x + frame(state, 1).width; };
    auto at = divider();
    add(state, 4); // A new window joins the stack.
    state.settle();
    REQUIRE(state.drag());
    state.drag_to(653, 400);
    CHECK(divider() == at + 50);
    state.drag_to(5000, 400); // Bounded, and it comes back with the pointer.
    state.drag_to(603, 400);
    CHECK(divider() == at);
    SECTION("Another workspace") { state.switch_workspace(0, 1).value(); }
    SECTION("Monocle") { state.layout(0, LayoutStrategy::Monocle); }
    SECTION("One tile left")
    {
        for (xcb_window_t id : { 2, 3, 4 }) state.erase(id);
    }
    state.settle();
    CHECK_FALSE(state.drag());
}

TEST_CASE("A held window stays held while it can be seen", "[state][drag]")
{
    auto state = bound(2);
    add(state, 1, { .floating = true, .geometry = { 300, 200, 300, 200 } });
    press(state, 1, 400, 250, 1);
    state.drag_to(410, 260);
    SECTION("A reload") { test::configure(state, [](Config&) { }); }
    SECTION("Another client's request to move it")
    {
        state.relocate(1, 1, 0).value();
        state.geometry(1, { 1500, 10, 300, 200 });
    }
    SECTION("A request to maximize it") { state.maximize(1, true, true); }
    state.settle();
    REQUIRE(state.drag());
    state.drag_to(420, 270);
    CHECK(frame(state, 1).width == 300);
    CHECK(state.require(1).monitor == 0);
    // Hiding it lets go.
    test::iconic(state, 1, true);
    state.settle();
    CHECK_FALSE(state.drag());
    CHECK(state.require(1).iconic);
}

TEST_CASE("Dropping a tile orders it only where slots differ", "[state][drag]")
{
    auto state = bound(2);
    for (xcb_window_t id : { 1, 2, 3 }) add(state, id);
    for (xcb_window_t id : { 11, 12 }) add(state, id, { .monitor = 1 });
    auto drop = [&](xcb_window_t id, int16_t x, int16_t y)
    {
        auto from = frame(state, id);
        press(state, id, from.x + 50, from.y + 50, 1);
        state.release(x, y, 1);
        state.settle();
    };
    using Order = std::vector<xcb_window_t>;
    drop(3, 100, 100);
    CHECK(state.monitors()[0].current().windows == Order{ 3, 1, 2 });
    state.layout(0, LayoutStrategy::Monocle);
    drop(1, 700, 700);
    CHECK(state.monitors()[0].current().windows == Order{ 3, 1, 2 });
    drop(1, 1100, 100);
    CHECK(state.monitors()[1].current().windows == Order{ 1, 11, 12 });
    drop(12, 100, 100); // Monocle has no order to choose, so it joins last like a new window.
    CHECK(state.monitors()[0].current().windows == Order{ 3, 2, 12 });
}
