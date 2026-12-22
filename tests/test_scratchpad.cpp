#include "lwm/core/invariants.hpp"
#include "state_fixture.hpp"
#include <catch2/catch_test_macros.hpp>

using namespace lwm;
using test::add;

namespace {
State pads(size_t monitors = 1)
{
    auto state = test::state(monitors);
    test::configure(state, [](Config& config) {
        for (auto name : { "term", "notes" })
        {
            ScratchpadConfig pad;
            pad.name = name;
            pad.match.class_regex = std::regex(name);
            config.scratchpads.push_back(pad);
        }
    });
    return state;
}

void admit(State& state, xcb_window_t id, std::string wm_class = "", xcb_window_t parent = XCB_NONE)
{
    WindowObservation window{ .id = id };
    window.properties.wm_class = std::move(wm_class);
    window.properties.transient_for = parent;
    state.admit(window);
    state.settle();
}

// Whether toggling asks for a launch.
bool launches(State& state, std::string_view name, int64_t now = 0)
{
    auto config = state.toggle_scratchpad(name, now);
    REQUIRE(config);
    state.settle();
    return *config != nullptr;
}

bool shown(State const& state, xcb_window_t id) { return state.visible(state.require(id)); }
}

TEST_CASE("A name summons a matching window that is already open before launching", "[state][scratchpad]")
{
    auto state = pads();
    for (xcb_window_t id : { 1, 2, 3 }) add(state, id);
    // Ordinary windows until asked for, as after a start that restored nothing.
    for (xcb_window_t id : { 1, 2 }) test::window_class(state, id, "term", "term");
    test::focus(state, 2);
    test::focus(state, 1);
    test::focus(state, 3);
    CHECK_FALSE(launches(state, "term"));
    CHECK(test::claimed(state, "term") == 1); // The one used last.
    CHECK(state.active_window() == 1);
    CHECK_FALSE(state.require(1).tiled());
    CHECK_FALSE(launches(state, "term"));
    CHECK_FALSE(shown(state, 1));
    CHECK(state.active_window() == 3);
    // Another name's window and stashed ones are taken.
    state.erase(1);
    state.stash(2);
    CHECK(launches(state, "term"));
    CHECK(launches(state, "notes"));
    CHECK_FALSE(state.toggle_scratchpad("unknown", 0));
}

TEST_CASE("Repeated toggles wait for a launch, then try again", "[state][scratchpad]")
{
    auto state = pads();
    REQUIRE(launches(state, "term", 1000));
    state.scratchpad_launched("term", 1000);
    CHECK_FALSE(launches(state, "term", 1001));
    CHECK_FALSE(launches(state, "term", 5999));
    CHECK(launches(state, "term", 6000)); // Nothing came.
    state.scratchpad_launched("term", 6000);
    CHECK_FALSE(launches(state, "term", 6001));
    CHECK(launches(state, "notes", 6001)); // Each name waits for its own.
    admit(state, 1, "term"); // However late, it was asked for.
    CHECK(state.active_window() == 1);
    // One nobody asked for starts dismissed.
    admit(state, 2, "notes");
    CHECK_FALSE(shown(state, 2));
    CHECK(state.active_window() == 1);
}

TEST_CASE("Stash dismisses whatever window is active", "[state][scratchpad]")
{
    auto state = pads();
    for (xcb_window_t id : { 1, 2, 3 }) add(state, id);
    test::focus(state, 3);
    SECTION("Again after recalling it")
    {
        state.stash(3);
        state.cycle_scratchpad_pool();
        state.settle();
        REQUIRE(state.active_window() == 3);
        CHECK(shown(state, 3));
    }
    SECTION("While fullscreen")
    {
        state.fullscreen(3, true);
        state.stash(3);
        state.settle();
        CHECK_FALSE(shown(state, 3));
        state.cycle_scratchpad_pool();
        CHECK(state.fullscreen_owner(0) == 3);
    }
    SECTION("A named one keeps its name") { state.claim_scratchpad(3, "term"); }
    state.stash(3);
    state.settle();
    CHECK_FALSE(shown(state, 3));
    CHECK(state.active_window() != 3);
    CHECK(test::pooled(state, 3) == (test::claimed(state, "term") != 3));
    // The last stashed comes back first.
    state.stash(1);
    state.stash(2);
    state.cycle_scratchpad_pool();
    CHECK(state.active_window() == 2);
}

TEST_CASE("A summoned scratchpad shows over what was fullscreen then", "[state][scratchpad][fullscreen]")
{
    auto state = pads();
    add(state, 1);
    add(state, 2);
    admit(state, 3, "term");
    state.fullscreen(1, true);
    test::focus(state, 1);
    CHECK_FALSE(launches(state, "term"));
    CHECK(shown(state, 3));
    CHECK(shown(state, 1));
    CHECK_FALSE(shown(state, 2)); // Only the scratchpad was asked for.
    CHECK(state.active_window() == 3);
    CHECK_FALSE(invariants::validate(state));
    SECTION("Dismissing returns to it")
    {
        CHECK_FALSE(launches(state, "term"));
        CHECK_FALSE(shown(state, 3));
        CHECK(state.active_window() == 1);
        state.fullscreen(1, false);
        CHECK_FALSE(shown(state, 3)); // It does not appear later by itself.
    }
    SECTION("Newer fullscreen covers it until summoned again")
    {
        state.fullscreen(2, true);
        CHECK_FALSE(shown(state, 3));
        CHECK_FALSE(launches(state, "term"));
        CHECK(shown(state, 3));
    }
    SECTION("A restart keeps it there")
    {
        auto snapshot = restart::decode(restart::encode(state.snapshot()));
        REQUIRE(snapshot);
        auto restored = pads();
        restored.restore(*snapshot);
        restored.adopt({ test::observe(state.require(1)), test::observe(state.require(2)), test::observe(state.require(3)) });
        restored.settle();
        CHECK(shown(restored, 3));
        CHECK(restored.active_window() == 3);
    }
}

TEST_CASE("Dialogs go where their window goes", "[state][scratchpad][placement]")
{
    auto state = pads(2);
    add(state, 1);
    admit(state, 2, "term");
    CHECK_FALSE(launches(state, "term"));
    admit(state, 3, "", 2);
    admit(state, 4, "", 3);
    REQUIRE(state.active_window() == 4);
    test::focus(state, 2);
    CHECK_FALSE(launches(state, "term"));
    for (xcb_window_t id : { 2, 3, 4 }) CHECK_FALSE(shown(state, id));
    CHECK(state.active_window() == 1);
    // Summoned to another monitor's workspace, they keep their place in it.
    state.focus_monitor(1);
    CHECK_FALSE(launches(state, "term"));
    for (xcb_window_t id : { 2, 3, 4 })
    {
        CHECK(shown(state, id));
        CHECK(state.require(id).monitor == 1);
        CHECK(contains_center(state.monitors()[1].geometry, state.frame(state.require(id))));
    }
    // Any window takes its dialogs along, but not one the user moved away.
    state.relocate(4, 0, 0).value();
    state.relocate(2, 1, 2).value();
    CHECK(state.require(3).workspace == 2);
    CHECK(state.require(4).monitor == 0);
    // Activating a dialog brings back the dismissed window it belongs to.
    state.stash(2);
    state.activate(3);
    CHECK(shown(state, 2));
    CHECK(shown(state, 3));
    CHECK_FALSE(invariants::validate(state));
}
