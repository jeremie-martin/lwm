#include "wm_observations.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <nlohmann/json.hpp>
#include <optional>
#include <thread>
#include <tuple>
#include <vector>
#include <xcb/xcb_icccm.h>
#include <xcb/xtest.h>

using namespace lwm::test;

namespace {

bool is_listed_above(X11Connection& conn, xcb_window_t upper, xcb_window_t lower)
{
    xcb_atom_t stacking = intern_atom(conn.get(), "_NET_CLIENT_LIST_STACKING");
    auto windows = get_window_property_windows(conn.get(), conn.root(), stacking);
    auto upper_it = std::ranges::find(windows, upper);
    auto lower_it = std::ranges::find(windows, lower);
    return upper_it != windows.end() && lower_it != windows.end() && upper_it > lower_it;
}

// How many of the move and resize actions and the skip-taskbar and skip-pager states
// a window has, which LWM gives floating utility and transient windows.
int floating_traits(X11Connection& conn, xcb_window_t window)
{
    auto actions = intern_atom(conn.get(), "_NET_WM_ALLOWED_ACTIONS");
    int count = 0;
    for (auto action : { "_NET_WM_ACTION_MOVE", "_NET_WM_ACTION_RESIZE" })
        count += property_has_atom(conn.get(), window, actions, intern_atom(conn.get(), action));
    for (auto state : { "_NET_WM_STATE_SKIP_TASKBAR", "_NET_WM_STATE_SKIP_PAGER" })
        count += has_state(conn, window, state);
    return count;
}

void set_wm_normal_hints(
    X11Connection& conn,
    xcb_window_t window,
    int32_t x,
    int32_t y,
    uint32_t width,
    uint32_t height
)
{
    xcb_size_hints_t hints = {};
    hints.flags = XCB_ICCCM_SIZE_HINT_US_POSITION | XCB_ICCCM_SIZE_HINT_US_SIZE;
    hints.x = x;
    hints.y = y;
    hints.width = width;
    hints.height = height;
    xcb_icccm_set_wm_normal_hints(conn.get(), window, &hints);
    xcb_flush(conn.get());
}

} // namespace

TEST_CASE("Integration: _NET_WM_WINDOW_TYPE changes reclassify managed windows", "[integration][property][ewmh]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t window = create_window(conn, 20, 20, 300, 200);
    REQUIRE(map_until_active(conn, window));

    xcb_window_t sibling = create_window(conn, 360, 20, 300, 200);
    REQUIRE(map_until_active(conn, sibling));

    auto initial_sibling_geometry = require_window_geometry(conn, sibling);
    REQUIRE(floating_traits(conn, window) == 0);

    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_UTILITY"));
    REQUIRE(wait_for_condition(
        [&] { return floating_traits(conn, window) == 4 && has_state(conn, window, "_NET_WM_STATE_ABOVE"); }
    ));
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, sibling) != initial_sibling_geometry; }));

    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_NORMAL"));
    REQUIRE(wait_for_condition(
        [&] { return floating_traits(conn, window) == 0 && !has_state(conn, window, "_NET_WM_STATE_ABOVE"); }
    ));
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, sibling) == initial_sibling_geometry; }));
}

TEST_CASE(
    "Integration: title and type changes reapply workspace rules",
    "[integration][property][ewmh][title][rules][workspace][map]"
)
{
    auto trigger = GENERATE("title before map", "title change", "type change");
    CAPTURE(trigger);
    auto test_env = TestEnvironment::create(R"(
[workspaces]
names = ["one", "two"]

[[rules]]
match = { title = "move-me" }
apply = { workspace = 1 }

[[rules]]
match = { type = "utility" }
apply = { workspace = 1 }
)");
    auto& conn = test_env.conn;

    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");

    xcb_window_t fallback = create_window(conn, 10, 10, 220, 160);
    REQUIRE(map_until_active(conn, fallback));

    xcb_window_t window = create_window(conn, 60, 60, 220, 160);
    if (std::string_view(trigger) == "title before map")
        set_window_title(conn, window, "move-me");
    map_window(conn, window);
    if (std::string_view(trigger) != "title before map")
    {
        REQUIRE(wait_for_active_window(conn, window));
        REQUIRE(wait_for_property_cardinal(conn.get(), window, net_wm_desktop, 0));
        if (std::string_view(trigger) == "title change")
            set_window_title(conn, window, "move-me");
        else
            set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_UTILITY"));
    }

    REQUIRE(wait_for_property_cardinal(conn.get(), window, net_wm_desktop, 1));
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 0));
    REQUIRE(wait_for_condition([&]() { return is_hidden(conn, window); }));
    REQUIRE(wait_for_active_window(conn, fallback));
}

TEST_CASE(
    "Integration: fullscreen reevaluation keeps ABOVE cleared on window-type changes",
    "[integration][property][ewmh][fullscreen]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_atom_t net_wm_allowed_actions = intern_atom(conn.get(), "_NET_WM_ALLOWED_ACTIONS");
    xcb_atom_t action_move = intern_atom(conn.get(), "_NET_WM_ACTION_MOVE");
    xcb_atom_t action_resize = intern_atom(conn.get(), "_NET_WM_ACTION_RESIZE");

    xcb_window_t window = create_window(conn, 20, 20, 320, 220);
    REQUIRE(map_until_active(conn, window));

    request_state(conn, window, StateAction::add, "_NET_WM_STATE_ABOVE");
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_ABOVE"));

    request_state(conn, window, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_FULLSCREEN"));
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_ABOVE", false));

    REQUIRE_FALSE(property_has_atom(conn.get(), window, net_wm_allowed_actions, action_move));
    REQUIRE_FALSE(property_has_atom(conn.get(), window, net_wm_allowed_actions, action_resize));

    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    REQUIRE(wait_for_condition(
        [&]()
        {
            return property_has_atom(conn.get(), window, net_wm_allowed_actions, action_move)
                && property_has_atom(conn.get(), window, net_wm_allowed_actions, action_resize)
                && has_state(conn, window, "_NET_WM_STATE_FULLSCREEN")
                && !has_state(conn, window, "_NET_WM_STATE_ABOVE");
        }
    ));
}

TEST_CASE("Integration: WM_TRANSIENT_FOR changes reclassify managed windows", "[integration][property][transient]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");
    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");

    xcb_window_t parent = create_window(conn, 10, 10, 220, 160);
    REQUIRE(map_until_active(conn, parent));

    xcb_window_t child = create_window(conn, 60, 60, 220, 160);
    REQUIRE(map_until_active(conn, child));

    auto initial_parent_geometry = require_window_geometry(conn, parent);

    send_client_message(conn, child, net_wm_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), child, net_wm_desktop, 1));
    send_client_message(conn, conn.root(), net_current_desktop, 0);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 0));

    REQUIRE(floating_traits(conn, child) == 0);

    set_transient_for(conn, child, parent);
    REQUIRE(wait_for_condition([&] { return floating_traits(conn, child) == 4; }));
    REQUIRE(wait_for_property_cardinal(conn.get(), child, net_wm_desktop, 0));
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, parent) != initial_parent_geometry; }));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, child, parent); }));

    set_property(conn, child, "WM_TRANSIENT_FOR", XCB_ATOM_WINDOW, { });
    REQUIRE(wait_for_condition([&] { return floating_traits(conn, child) == 0; }));
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, parent) == initial_parent_geometry; }));
}

TEST_CASE(
    "Integration: runtime transient restacking updates X stack and client-list stacking",
    "[integration][property][transient][stacking]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_atom_t type_dialog = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG");
    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");

    xcb_window_t parent = create_window(conn, 10, 10, 260, 180);
    set_window_type(conn, parent, type_dialog);
    map_window(conn, parent);
    REQUIRE(wait_for_active_window(conn, parent));

    xcb_window_t child = create_window(conn, 60, 60, 220, 160);
    set_window_type(conn, child, type_dialog);
    map_window(conn, child);
    REQUIRE(wait_for_active_window(conn, child));

    send_client_message(conn, parent, net_active_window, 2, XCB_CURRENT_TIME, 0, 0, 0);
    REQUIRE(wait_for_active_window(conn, parent));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, parent, child); }));

    set_transient_for(conn, child, parent);

    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, child, parent); }));
    REQUIRE(wait_for_condition([&]() { return is_listed_above(conn, child, parent); }));
}

TEST_CASE(
    "Integration: _NET_WM_USER_TIME_WINDOW changes after manage update focus-stealing checks",
    "[integration][property][focus][user_time]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");

    xcb_window_t w1 = create_window(conn, 10, 10, 220, 160);
    REQUIRE(map_until_active(conn, w1));

    xcb_window_t helper1 = create_window(conn, -1000, -1000, 1, 1);
    // The root may also hold an application's user time.
    xcb_window_t helper2 = GENERATE(true, false) ? create_window(conn, -1001, -1001, 1, 1) : conn.root();

    uint32_t initial_user_time = 100;
    set_property(conn, helper1, "_NET_WM_USER_TIME", XCB_ATOM_CARDINAL, { &initial_user_time, 1 });

    xcb_window_t w2 = create_window(conn, 60, 60, 220, 160);
    set_property(conn, w2, "_NET_WM_USER_TIME_WINDOW", XCB_ATOM_WINDOW, { &helper1, 1 });

    map_window(conn, w2);
    REQUIRE(wait_for_active_window(conn, w2));

    set_property(conn, w2, "_NET_WM_USER_TIME_WINDOW", XCB_ATOM_WINDOW, { &helper2, 1 });
    uint32_t updated_user_time = 2000;
    set_property(conn, helper2, "_NET_WM_USER_TIME", XCB_ATOM_CARDINAL, { &updated_user_time, 1 });
    observe_title_after_events(conn, w2);
    send_client_message(conn, w1, net_active_window, 1, 1500, 0, 0, 0);
    // Attention is an observable consequence of rejection, not a preexisting state.
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_DEMANDS_ATTENTION"));
    REQUIRE(wait_for_active_window(conn, w2));
    send_client_message(conn, w1, net_active_window, 1, 2500, 0, 0, 0);
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_DEMANDS_ATTENTION", false));
    // The root's user time outlives this test's WM.
    if (helper2 == conn.root())
        set_property(conn, conn.root(), "_NET_WM_USER_TIME", XCB_ATOM_CARDINAL, { });
}

TEST_CASE(
    "Integration: WM_HINTS.input and WM_PROTOCOLS changes can revoke focus eligibility",
    "[integration][property][focus][wm_hints][wm_protocols]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t fallback = create_window(conn, 10, 10, 220, 160);
    REQUIRE(map_until_active(conn, fallback));

    xcb_window_t window = create_window(conn, 60, 60, 220, 160);
    SECTION("Input hint withdrawn from an active window")
    {
        map_window(conn, window);
        REQUIRE(wait_for_active_window(conn, window));
        set_wm_hints(conn, window, false);
    }
    SECTION("WM_TAKE_FOCUS withdrawn from an active window without input")
    {
        set_wm_hints(conn, window, false);
        set_atoms(conn, window, "WM_PROTOCOLS", { intern_atom(conn.get(), "WM_TAKE_FOCUS") });
        map_window(conn, window);
        REQUIRE(wait_for_active_window(conn, window));
        set_atoms(conn, window, "WM_PROTOCOLS", { });
    }
    REQUIRE(wait_for_active_window(conn, fallback));
}

TEST_CASE(
    "Integration: WM_HINTS rewrite does not restore a dismissed window",
    "[integration][property][wm_hints][wm_state]"
)
{
    auto test_env = TestEnvironment::create(kHiding);
    auto& conn = test_env.conn;
    xcb_atom_t wm_state = intern_atom(conn.get(), "WM_STATE");
    xcb_window_t window = create_window(conn, 10, 10, 220, 160);
    auto dismissed = [&]
    {
        return get_wm_state(conn, window, wm_state) == XCB_ICCCM_WM_STATE_ICONIC
            && has_state(conn, window, "_NET_WM_STATE_HIDDEN") && is_hidden(conn, window);
    };

    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    REQUIRE(get_wm_state(conn, window, wm_state) == XCB_ICCCM_WM_STATE_NORMAL);

    hide(conn, window);
    REQUIRE(wait_for_condition(dismissed));

    xcb_icccm_wm_hints_t hints{ };
    hints.flags = XCB_ICCCM_WM_HINT_STATE | XCB_ICCCM_WM_HINT_X_URGENCY;
    hints.initial_state = XCB_ICCCM_WM_STATE_NORMAL;
    xcb_icccm_set_wm_hints(conn.get(), window, &hints);
    xcb_flush(conn.get());
    observe_title_after_events(conn, window);
    REQUIRE(wait_for_condition(dismissed));
}

TEST_CASE(
    "Integration: runtime WM_NORMAL_HINTS changes floating geometry and rejects invalid positions",
    "[integration][property][wm_normal_hints]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_atom_t dialog = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG");

    xcb_window_t window = create_window(conn, 10, 10, 220, 160);
    set_window_type(conn, window, dialog);
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));

    set_wm_normal_hints(conn, window, 140, 120, 410, 260);
    REQUIRE(wait_for_window_geometry(conn, window, 140, 120, 410, 260));

    set_wm_normal_hints(conn, window, 2000, 100, 410, 260);
    REQUIRE(wait_for_window_geometry(
        conn,
        window,
        static_cast<int16_t>((conn.screen()->width_in_pixels - 414) / 2), // Centered frame
        static_cast<int16_t>((conn.screen()->height_in_pixels - 264) / 2),
        410,
        260
    ));

    set_window_desktop(conn, window, 0);
    REQUIRE(wait_for_property_cardinal(conn.get(), window, intern_atom(conn.get(), "_NET_WM_DESKTOP"), 0));

    set_wm_normal_hints(conn, window, 2000, 100, 410, 260);
    REQUIRE(wait_for_window_geometry(
        conn,
        window,
        static_cast<int16_t>((conn.screen()->width_in_pixels - 414) / 2), // Centered frame
        static_cast<int16_t>((conn.screen()->height_in_pixels - 264) / 2),
        410,
        260
    ));
}

TEST_CASE(
    "Integration: runtime WM_NORMAL_HINTS preserves maximize and fullscreen realization",
    "[integration][property][wm_normal_hints][wm_state]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_atom_t dialog = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG");

    xcb_window_t window = create_window(conn, 100, 90, 320, 220);
    auto maximized = [&]
    {
        return has_state(conn, window, "_NET_WM_STATE_MAXIMIZED_HORZ")
            && has_state(conn, window, "_NET_WM_STATE_MAXIMIZED_VERT");
    };
    // Maximize fills the workarea with the frame; fullscreen has no border.
    auto require_realized_state_geometry = [&](uint16_t border)
    {
        REQUIRE(wait_for_window_geometry(
            conn,
            window,
            0,
            0,
            conn.screen()->width_in_pixels - 2 * border,
            conn.screen()->height_in_pixels - 2 * border
        ));
    };

    set_window_type(conn, window, dialog);
    set_wm_normal_hints(conn, window, 100, 90, 320, 220);
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    REQUIRE(wait_for_window_geometry(conn, window, 100, 90, 320, 220));

    request_state(conn, window, StateAction::add, "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT");
    REQUIRE(wait_for_condition(maximized));
    require_realized_state_geometry(2);

    set_wm_normal_hints(conn, window, 140, 120, 410, 260);
    require_realized_state_geometry(2);
    REQUIRE(maximized());

    request_state(conn, window, StateAction::remove, "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT");
    REQUIRE(wait_for_window_geometry(conn, window, 140, 120, 410, 260));

    request_state(conn, window, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_FULLSCREEN"));
    require_realized_state_geometry(0);

    set_wm_normal_hints(conn, window, 180, 150, 430, 290);
    require_realized_state_geometry(0);
    REQUIRE(has_state(conn, window, "_NET_WM_STATE_FULLSCREEN"));

    request_state(conn, window, StateAction::remove, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_window_geometry(conn, window, 180, 150, 430, 290));
}

TEST_CASE(
    "Integration: title rule geometry applies before map and on WM_NAME changes",
    "[integration][property][title][rules][map]"
)
{
    bool before_map = GENERATE(true, false);
    CAPTURE(before_map);
    auto test_env = TestEnvironment::create(R"(
[workspaces]
names = ["1"]

[[rules]]
match = { title = "micro" }
apply = { floating = true, geometry = { width = 400, height = 240 } }
)");
    auto& conn = test_env.conn;

    xcb_window_t window = create_window(conn, 60, 60, 220, 160);
    if (before_map)
        set_window_title(conn, window, "micro");
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    if (!before_map)
        set_window_title(conn, window, "micro");
    REQUIRE(wait_for_window_geometry(conn, window, 438, 238, 400, 240));

    // A later application request supersedes the rule, even on its first attempt.
    uint32_t values[] = { 60, 60, 220, 160 };
    xcb_configure_window(
        conn.get(),
        window,
        XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
        values
    );
    xcb_flush(conn.get());

    REQUIRE(wait_for_window_geometry(conn, window, 60, 60, 220, 160));
}

TEST_CASE("Integration: _NET_SUPPORTED does not overclaim visible-name atoms", "[integration][ewmh][root]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_atom_t net_supported = intern_atom(conn.get(), "_NET_SUPPORTED");
    xcb_window_t window = create_window(conn, 20, 20, 300, 200);
    REQUIRE(map_until_active(conn, window));

    for (auto name : { "_NET_WM_VISIBLE_NAME", "_NET_WM_VISIBLE_ICON_NAME" })
    {
        CAPTURE(name);
        auto atom = intern_atom(conn.get(), name);
        REQUIRE_FALSE(property_has_atom(conn.get(), conn.root(), net_supported, atom));
        REQUIRE_FALSE(get_window_property_string(conn.get(), window, atom).has_value());
    }
}

TEST_CASE("Integration: rules apply explicit actions without undo on match removal", "[integration][rules][map]")
{
    bool floating = false;
    SECTION("tiled") { floating = false; }
    SECTION("floating") { floating = true; }
    auto config = std::string(
                      R"(
[appearance]
border_width = 4
[[rules]]
match = { title = "ruled" }
apply = { borderless = true, sticky = false, fullscreen = false, layer = "normal", skip_taskbar = false, skip_pager = false, floating = )"
                  )
        + (floating ? "true" : "false") + " }\n";
    auto test_env = TestEnvironment::create(config);
    auto& conn = test_env.conn;
    std::vector<xcb_atom_t> requested;
    for (auto name : { "_NET_WM_STATE_STICKY",
                       "_NET_WM_STATE_FULLSCREEN",
                       "_NET_WM_STATE_ABOVE",
                       "_NET_WM_STATE_SKIP_TASKBAR",
                       "_NET_WM_STATE_SKIP_PAGER" })
        requested.push_back(intern_atom(conn.get(), name));

    auto window = create_window(conn, 60, 60, 220, 160);
    set_window_title(conn, window, "ruled");
    set_atoms(conn, window, "_NET_WM_STATE", requested);
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    auto correct_state = [&]()
    {
        auto atoms = read_property32(conn.get(), window, intern_atom(conn.get(), "_NET_WM_STATE"), XCB_ATOM_ATOM);
        REQUIRE(atoms);
        return get_window_border_width(conn, window) == 0
            && std::ranges::none_of(
                   requested,
                   [&](auto atom) { return std::ranges::find(*atoms, atom) != atoms->end(); }
            );
    };
    REQUIRE(wait_for_condition(correct_state));
    // Losing a match does not undo its previous actions.
    observe_title_after_events(conn, window);
    REQUIRE(correct_state());
    set_window_title(conn, window, "ruled");
    REQUIRE(wait_for_condition(correct_state));
}

TEST_CASE("Integration: rule reload preserves unspecified effective state", "[integration][rules][reload]")
{
    auto test_env = TestEnvironment::create(R"(
[[rules]]
apply = { floating = true, borderless = true, layer = "below", sticky = true, skip_taskbar = true, skip_pager = true }
)");
    auto& conn = test_env.conn;
    auto window = create_window(conn, 60, 60, 220, 160);
    REQUIRE(map_until_active(conn, window));
    REQUIRE(has_state(conn, window, "_NET_WM_STATE_SKIP_TASKBAR"));
    REQUIRE(test_env.wm.write_config("[[rules]]\napply = { skip_taskbar = false }\n"));
    ipc_ok("config reload");
    REQUIRE_FALSE(has_state(conn, window, "_NET_WM_STATE_SKIP_TASKBAR"));
    for (auto name : { "_NET_WM_STATE_STICKY", "_NET_WM_STATE_BELOW", "_NET_WM_STATE_SKIP_PAGER" })
        REQUIRE(has_state(conn, window, name));
    REQUIRE(get_window_border_width(conn, window) == 0);
}

TEST_CASE(
    "Integration: class changes refresh classification and rule matching together",
    "[integration][property][rules]"
)
{
    auto env = TestEnvironment::create(R"(
[[rules]]
match = { class = "FloatNow" }
apply = { floating = true, borderless = true }
)");
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 300, 200);
    set_window_wm_class(conn, window, "test", "TileNow");
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    set_window_wm_class(conn, window, "test", "FloatNow");
    REQUIRE(wait_for_window_class(conn, window, "floating"));
    set_window_wm_class(conn, window, "test", "TileNow");
    observe_title_after_events(conn, window);
    CHECK(window_class(conn, window) == "floating");
    CHECK(get_window_border_width(conn, window) == 0);
}

// Frames saturate at the X11 extent; the window inside keeps the default border.
constexpr uint16_t kWidestFramedWindow = 65535 - 2 * 2;

TEST_CASE("Integration: oversized normal hints do not wrap floating dimensions", "[integration][property][bounds]")
{
    auto env = TestEnvironment::create(R"(
[[rules]]
match = { class = "HugeHints" }
apply = { floating = true }
)");
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 300, 200);
    set_window_wm_class(conn, window, "test", "HugeHints");
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    // Initial hint sizes are obsolete; runtime hints resize.
    for (auto [at, width, height] : {
             std::tuple{ 10, 65536u, 32 },
             std::tuple{ 20, 65537u, 33 }
    })
    {
        set_wm_normal_hints(conn, window, at, at, width, height);
        REQUIRE(wait_for_condition(
            [&]
            {
                auto g = get_window_geometry(conn, window);
                return g && g->height == height;
            }
        ));
        CHECK(require_window_geometry(conn, window).width == kWidestFramedWindow);
    }
}

TEST_CASE("Integration: moveresize messages saturate geometry instead of wrapping", "[integration][bounds]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 300, 40);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    auto atom = intern_atom(conn.get(), "_NET_MOVERESIZE_WINDOW");
    auto resize = [&](uint32_t width, uint32_t height, uint16_t expected_width)
    {
        send_client_message(conn, window, atom, (1u << 10) | (1u << 11), 0, 0, width, height);
        REQUIRE(wait_for_condition(
            [&]
            {
                auto geometry = get_window_geometry(conn, window);
                return geometry && geometry->width == expected_width && geometry->height == height;
            }
        ));
    };
    resize(65536, 41, kWidestFramedWindow);
    resize(UINT32_MAX, 42, kWidestFramedWindow);
    resize(0, 43, 1);
    send_client_message(conn, window, atom, (1u << 8) | (1u << 9), static_cast<uint32_t>(-40000), 40000);
    REQUIRE(wait_for_condition(
        [&]
        {
            auto geometry = get_window_geometry(conn, window);
            return geometry && geometry->x == -32768 && geometry->y == 32767;
        }
    ));
}

TEST_CASE("Integration: pointer resize saturates an oversized floating extent", "[integration][bounds][drag]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    require_xtest(conn);
    auto window = create_window(conn, 0, 0, 65530, 50);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    REQUIRE(require_window_geometry(conn, window).width == 65530);
    auto atom = intern_atom(conn.get(), "_NET_WM_MOVERESIZE");
    send_client_message(conn, window, atom, 100, 100, 4);
    observe_title_after_events(conn, window);
    xcb_test_fake_input(conn.get(), XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, conn.root(), 120, 100, 0);
    observe_title_after_events(conn, window);
    auto resized = require_window_geometry(conn, window);
    CHECK(resized.width == kWidestFramedWindow);
    CHECK(resized.height == 50);
    send_client_message(conn, window, atom, 120, 100, 11);
}

TEST_CASE(
    "Integration: unchanged metadata rule results preserve user placement",
    "[integration][property][rules][metadata]"
)
{
    std::string config;
    SECTION("no rules") { }
    SECTION("unrelated rule") { config = "[[rules]]\nmatch = { class = 'Other' }\napply = { floating = true }\n"; }
    SECTION("same matching title rule")
    {
        config = "[[rules]]\nmatch = { title = 'work-.*' }\napply = { floating = true, geometry = { } }\n";
    }
    SECTION("same matching class rule")
    {
        config = "[[rules]]\nmatch = { class = 'Stable.*' }\napply = { floating = true, geometry = { } }\n";
    }
    auto env = TestEnvironment::create(config);
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 300, 200);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    set_window_title(conn, window, "work-one");
    set_window_wm_class(conn, window, "instance", "StableOne");
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    send_client_message(
        conn,
        window,
        intern_atom(conn.get(), "_NET_MOVERESIZE_WINDOW"),
        (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11),
        123,
        87,
        345,
        234
    );
    REQUIRE(wait_for_condition(
        [&]
        {
            auto geometry = get_window_geometry(conn, window);
            return geometry && geometry->x == 123 && geometry->y == 87 && geometry->width == 345;
        }
    ));
    auto previous = require_window_geometry(conn, window);
    set_window_title(conn, window, "work-two");
    set_window_wm_class(conn, window, "instance", "StableTwo");
    REQUIRE(wait_for_condition(
        [&]
        {
            auto windows = ipc_json("window list").at("windows");
            return windows.size() == 1 && windows.at(0).at("id") == window && windows.at(0).at("title") == "work-two"
                && windows.at(0).at("class") == "StableTwo";
        }
    ));
    CHECK(require_window_geometry(conn, window) == previous);
    REQUIRE(wait_for_active_window(conn, window));
}

TEST_CASE(
    "Integration: malformed transient properties do not make clients floating",
    "[integration][property][malformed]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto parent = create_window(conn, 10, 10, 200, 150);
    auto child = create_window(conn, 20, 20, 200, 150);
    map_window(conn, parent);
    REQUIRE(wait_for_active_window(conn, parent));
    map_window(conn, child);
    REQUIRE(wait_for_active_window(conn, child));
    auto property = intern_atom(conn.get(), "WM_TRANSIENT_FOR");
    auto actions = intern_atom(conn.get(), "_NET_WM_ALLOWED_ACTIONS");
    auto move = intern_atom(conn.get(), "_NET_WM_ACTION_MOVE");
    auto check = [&](xcb_atom_t type, uint8_t format, uint32_t count)
    {
        set_transient_for(conn, child, parent);
        REQUIRE(wait_for_condition([&] { return property_has_atom(conn.get(), child, actions, move); }));
        uint32_t values[] = { parent, parent };
        xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, child, property, type, format, count, values);
        observe_title_after_events(conn, child);
        CHECK_FALSE(property_has_atom(conn.get(), child, actions, move));
    };
    check(XCB_ATOM_WINDOW, 8, 4);
    check(XCB_ATOM_WINDOW, 16, 2);
    check(XCB_ATOM_CARDINAL, 32, 1);
    check(XCB_ATOM_WINDOW, 32, 2);
    check(XCB_ATOM_WINDOW, 32, 0);
}

TEST_CASE(
    "Integration: malformed user timestamps cannot reject legitimate activation",
    "[integration][property][malformed]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto target = create_window(conn, 10, 10, 200, 150);
    auto active = create_window(conn, 20, 20, 200, 150);
    map_window(conn, target);
    REQUIRE(wait_for_active_window(conn, target));
    map_window(conn, active);
    REQUIRE(wait_for_active_window(conn, active));
    auto time = intern_atom(conn.get(), "_NET_WM_USER_TIME");
    auto activate = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");
    auto attention = intern_atom(conn.get(), "_NET_WM_STATE_DEMANDS_ATTENTION");
    uint32_t values[] = { 2000, 2000 };
    xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, active, time, XCB_ATOM_CARDINAL, 32, 1, values);
    observe_title_after_events(conn, active);
    send_client_message(conn, target, activate, 1, 1500);
    REQUIRE(wait_for_condition([&] { return has_state(conn, target, attention); }));
    REQUIRE(wait_for_active_window(conn, active));
    auto check = [&](xcb_atom_t type, uint8_t format, uint32_t count)
    {
        xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, active, time, type, format, count, values);
        observe_title_after_events(conn, active);
        send_client_message(conn, target, activate, 1, 1500);
        REQUIRE(wait_for_active_window(conn, target));
        send_client_message(conn, active, activate, 2, 0);
        REQUIRE(wait_for_active_window(conn, active));
    };
    check(XCB_ATOM_CARDINAL, 8, 4);
    check(XCB_ATOM_CARDINAL, 16, 2);
    check(XCB_ATOM_WINDOW, 32, 1);
    check(XCB_ATOM_CARDINAL, 32, 2);
}

TEST_CASE("Integration: titles validate format and retain bounded text fallback", "[integration][property][malformed]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));
    auto name = intern_atom(conn.get(), "_NET_WM_NAME");
    auto utf8 = intern_atom(conn.get(), "UTF8_STRING");
    std::string fallback = "legacy title";
    xcb_change_property(
        conn.get(),
        XCB_PROP_MODE_REPLACE,
        window,
        XCB_ATOM_WM_NAME,
        XCB_ATOM_STRING,
        8,
        fallback.size(),
        fallback.data()
    );
    auto check = [&](std::string const& expected)
    {
        xcb_flush(conn.get());
        REQUIRE(wait_for_condition(
            [&]
            {
                return std::ranges::any_of(
                    ipc_json("window list").at("windows"),
                    [&](auto const& entry) { return entry.at("id") == window && entry.at("title") == expected; }
                );
            }
        ));
    };
    uint32_t invalid = 0x41414141;
    xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, window, name, utf8, 32, 1, &invalid);
    check(fallback);
    std::string long_title(5000, 'b');
    xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, window, name, utf8, 8, long_title.size(), long_title.data());
    check(long_title.substr(0, 4096));
    xcb_delete_property(conn.get(), window, name);
    check(fallback);
}

TEST_CASE(
    "Integration: class and size hints decode only the bytes a property holds",
    "[integration][property][malformed]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 200, 150);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    map_window(conn, window);
    REQUIRE(wait_for_active_window(conn, window));
    auto shown = require_window_geometry(conn, window);
    // Flags claim a position and size that a three-word property cannot hold.
    uint32_t const hints[] = { XCB_ICCCM_SIZE_HINT_US_POSITION | XCB_ICCCM_SIZE_HINT_US_SIZE, 123, 77 };
    xcb_change_property(
        conn.get(), XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 32, 3, hints
    );
    observe_title_after_events(conn, window);
    CHECK(require_window_geometry(conn, window) == shown);
    // Instance and class end at the value's last byte, even without terminators.
    auto identity = [&](std::string_view value)
    {
        xcb_change_property(
            conn.get(), XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, value.size(), value.data()
        );
        observe_title_after_events(conn, window);
        for (auto const& entry : ipc_json("window list").at("windows"))
            if (entry.at("id") == window)
                return entry.at("instance").get<std::string>() + "/" + entry.at("class").get<std::string>();
        return std::string("unlisted");
    };
    CHECK(identity({ "inst\0Class\0", 11 }) == "inst/Class");
    CHECK(identity("") == "/");
    CHECK(identity("abcdefgh") == "abcdefgh/");
    CHECK(identity({ "abc\0", 4 }) == "abc/");
}

TEST_CASE("Integration: admission subscribes before identity and dependent property reads", "[integration][property][observation]")
{
    bool adopting = GENERATE(false, true);
    auto conn = connect_display();
    auto parent = create_window(conn, 10, 10, 200, 150);
    auto child = create_window(conn, 20, 20, 200, 150);
    auto type = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE");
    xcb_atom_t property = XCB_ATOM_WM_TRANSIENT_FOR, property_type = XCB_ATOM_WINDOW;
    xcb_window_t target = child;
    uint32_t value = parent;
    SECTION("Transient identity") { }
    SECTION("Type identity")
    {
        property = type;
        property_type = XCB_ATOM_ATOM;
        value = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG");
    }
    // Keep the pointer outside all tile frames so crossing focus cannot alter focus.
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0,
                     conn.screen()->width_in_pixels - 1, conn.screen()->height_in_pixels - 1);
    if (adopting)
    {
        map_window(conn, parent);
        map_window(conn, child);
    }
    REQUIRE(get_window_geometry(conn, child));
    auto wm = start_wm(
        conn,
        "[workspaces]\nnames = [\"1\", \"2\"]\n",
        { },
        -1,
        LWM_OBSERVATION_PROBE_PATH,
        { { "LWM_TEST_WINDOW", std::to_string(target) },
          { "LWM_TEST_PROPERTY", std::to_string(property) },
          { "LWM_TEST_TYPE", std::to_string(property_type) },
          { "LWM_TEST_VALUE", std::to_string(value) } }
    );
    if (!adopting)
    {
        map_window(conn, parent);
        REQUIRE(wait_for_active_window(conn, parent));
        map_window(conn, child);
    }
    REQUIRE(wait_for_active_window(conn, child));
    observe_title_after_events(conn, child);
    REQUIRE(read_property32(conn.get(), target, property, property_type) == std::optional{ std::vector<uint32_t>{ value } });
    CHECK(ipc_json("window list").at("windows").at(1).at("kind") == "floating");
}
