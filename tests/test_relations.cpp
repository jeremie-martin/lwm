#include "lwm/core/invariants.hpp"
#include "lwm/core/stacking.hpp"
#include "state_fixture.hpp"
#include <catch2/catch_test_macros.hpp>

// Behaviour where two relations meet: scratchpads and fullscreen, dialogs and the
// window they belong to, recency and movement.

using namespace lwm;
using test::add;
using test::add_floating;

namespace {
State pads()
{
    auto state = test::state();
    test::configure(state, [](Config& config) {
        ScratchpadConfig pad;
        pad.name = "pad";
        pad.match.class_regex = std::regex("pad");
        config.scratchpads = { pad };
    });
    return state;
}

void admit(State& state, WindowObservation window)
{
    state.admit(window);
    state.settle();
}

void toggle(State& state, bool launches = false)
{
    auto launch = state.toggle_scratchpad("pad", 0);
    REQUIRE(launch);
    CHECK((*launch != nullptr) == launches);
    if (launches)
        state.scratchpad_launched("pad", 0);
    state.settle();
}
}

TEST_CASE("A summoned scratchpad stacks above every kind of fullscreen window", "[state][scratchpad][stacking]")
{
    auto state = pads();
    add_floating(state, 1);
    bool takes_focus = true;
    SECTION("Which is then focused by the pointer") { }
    SECTION("Even if the scratchpad refuses focus") { takes_focus = false; }
    admit(state, { .id = 2, .properties = { .wm_class = "pad", .accepts_input = takes_focus } });
    admit(state, { .id = 3, .properties = { .transient_for = 2 }, .unfocused = true });
    state.fullscreen(1, true);
    test::focus(state, 1);
    toggle(state);
    test::focus(state, 1);
    REQUIRE(state.active_window() == 1);
    CHECK(stacking::compute_order(state, state.project()) == std::vector<xcb_window_t>{ 1, 2, 3 });
}

TEST_CASE("Dialogs share the desktops of their window", "[state][placement][sticky]")
{
    auto state = test::state();
    add(state, 1);
    auto visible_after_switch = [&](xcb_window_t id)
    {
        state.switch_workspace(0, 1).value();
        state.settle();
        return state.visible(state.require(id));
    };
    SECTION("Opened by a sticky window seen elsewhere")
    {
        state.sticky(1, true);
        state.switch_workspace(0, 1).value();
        admit(state, { .id = 2, .properties = { .transient_for = 1 } });
        CHECK(state.visible(state.require(2)));
        CHECK(state.active_window() == 2);
    }
    SECTION("Open when the window becomes sticky, and no longer")
    {
        admit(state, { .id = 2, .properties = { .transient_for = 1 } });
        admit(state, { .id = 3, .properties = { .transient_for = 2 } });
        state.sticky(1, true);
        CHECK(visible_after_switch(3));
        state.sticky(1, false);
        CHECK_FALSE(state.visible(state.require(3)));
    }
    SECTION("Attached to a sticky window later")
    {
        state.sticky(1, true);
        add(state, 2);
        test::transient(state, 2, 1);
        CHECK(visible_after_switch(2));
    }
}

TEST_CASE("Focus follows an active window to its sticky parent's monitor", "[state][focus][sticky]")
{
    auto state = test::state(2);
    add(state, 1, { .monitor = 1, .workspace = 2 });
    state.sticky(1, true);
    add(state, 2);
    test::focus(state, 2);
    test::transient(state, 2, 1);
    state.settle();
    CHECK(state.active_window() == 2);
    CHECK(state.focused_monitor() == 1);
}

TEST_CASE("A restart keeps a dialog the user unstuck from its sticky window", "[state][restart][sticky]")
{
    auto source = test::state();
    add(source, 1);
    admit(source, { .id = 2, .properties = { .transient_for = 1 } });
    source.sticky(1, true);
    source.sticky(2, false);
    auto restored = test::state();
    restored.restore(source.snapshot());
    restored.adopt({ test::observe(source.require(2)), test::observe(source.require(1)) });
    CHECK(restored.require(1).sticky);
    CHECK_FALSE(restored.require(2).sticky);
}

TEST_CASE("Moving a window keeps the order its family was used in", "[state][focus][placement]")
{
    auto state = test::state();
    add(state, 1);
    for (xcb_window_t id : { 2, 3, 4, 5 }) admit(state, { .id = id, .properties = { .transient_for = 1 } });
    for (xcb_window_t id : { 4, 2, 5, 3, 1 }) test::focus(state, id);
    state.relocate(1, 0, 1).value();
    state.settle();
    state.switch_workspace(0, 1).value();
    state.settle();
    CHECK(state.active_window() == 1);
    for (xcb_window_t id : { 3, 5, 2, 4 })
    {
        CHECK(state.require(state.active_window()).mru_order > state.require(id).mru_order);
        state.erase(state.active_window());
        state.settle();
        CHECK(state.active_window() == id);
    }
}

TEST_CASE("Splash screens and dialogs are never the scratchpad", "[state][scratchpad]")
{
    auto state = pads();
    WindowProperties main{ .wm_class = "pad" };
    WindowProperties splash{ .wm_class = "pad", .type = WindowType::Splash };
    SECTION("A launch waits for the main window")
    {
        toggle(state, true);
        admit(state, { .id = 1, .properties = splash });
        CHECK_FALSE(state.is_scratchpad(1));
        bool overlap = false;
        SECTION("Which maps after the splash closes") { state.erase(1); }
        SECTION("Which maps before") { overlap = true; }
        admit(state, { .id = 2, .properties = main });
        CHECK(test::claimed(state, "pad") == 2);
        CHECK(state.visible(state.require(2)));
        CHECK(overlap == (state.find(1) != nullptr));
    }
    SECTION("An open window is taken rather than its newer dialog")
    {
        auto state = test::state();
        admit(state, { .id = 1, .properties = main });
        admit(state, { .id = 2, .properties = { .wm_class = "pad", .transient_for = 1 } });
        test::configure(state, [](Config& config) { config.scratchpads = pads().config().scratchpads; });
        toggle(state);
        CHECK(test::claimed(state, "pad") == 1);
    }
}

TEST_CASE("An active window cannot turn back the time of the user's choice", "[state][focus]")
{
    auto state = test::state();
    add(state, 1);
    add(state, 2);
    state.focus(2, 1000);
    state.settle();
    state.request_activation(1, true, 800);
    REQUIRE(state.active_window() == 2);
    state.request_activation(2, true, 500);
    CHECK(state.settle()); // Focus is still reasserted.
    state.request_activation(1, true, 800);
    state.settle();
    CHECK(state.active_window() == 2);
    // Nor claim a future one to keep others out.
    state.request_activation(2, true, 0x7000);
    state.settle();
    state.request_activation(1, true, 2000);
    CHECK(state.active_window() == 1);
}

TEST_CASE("Activation is refused behind a fullscreen window on any workspace", "[state][focus][fullscreen]")
{
    auto state = test::state();
    add(state, 1);
    add(state, 2, { .workspace = 1 });
    add(state, 3, { .workspace = 1 });
    state.fullscreen(3, true);
    test::focus(state, 1);
    state.request_activation(2, true, 5000);
    state.settle();
    CHECK(state.monitors()[0].current_workspace == 0);
    CHECK(state.active_window() == 1);
    CHECK(state.require(2).urgency.wm);
    state.request_activation(3, true, 5000);
    CHECK(state.active_window() == 3);
}

TEST_CASE("A hidden tile is told the size it will have", "[state][geometry][scratchpad]")
{
    auto state = pads();
    add(state, 1);
    admit(state, { .id = 2, .properties = { .wm_class = "pad" } });
    toggle(state);
    admit(state, { .id = 3, .properties = { .transient_for = 2 } });
    state.floating(3, false);
    test::iconic(state, 2, true);
    state.switch_workspace(0, 1).value();
    state.settle();
    auto told = state.presentation(state.require(1));
    state.switch_workspace(0, 0).value();
    state.settle();
    REQUIRE(state.visible(state.require(1)));
    CHECK(state.presentation(state.require(1)) == told);
}
