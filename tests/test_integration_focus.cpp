#include "wm_observations.hpp"
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <optional>
#include <xcb/xtest.h>

using namespace lwm::test;

namespace {

void request_activation(X11Connection& conn, xcb_window_t window, uint32_t source = 2)
{
    send_client_message(conn, window, intern_atom(conn.get(), "_NET_ACTIVE_WINDOW"), source, XCB_CURRENT_TIME);
}

void request_restack_above(X11Connection& conn, xcb_window_t window, xcb_window_t sibling)
{
    send_client_message(conn, window, intern_atom(conn.get(), "_NET_RESTACK_WINDOW"), 2, sibling, XCB_STACK_MODE_ABOVE);
}

void make_fullscreen(X11Connection& conn, xcb_window_t window)
{
    request_state(conn, window, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_FULLSCREEN"));
}

xcb_window_t map_dialog(X11Connection& conn, int16_t x, int16_t y, uint16_t width, uint16_t height)
{
    xcb_window_t window = create_window(conn, x, y, width, height);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    REQUIRE(map_until_active(conn, window));
    return window;
}

// Managed windows among `windows`, bottom to top, in server stacking order.
std::vector<xcb_window_t> server_order(X11Connection& conn, std::vector<xcb_window_t> const& windows)
{
    auto reply = lwm::reply(xcb_query_tree_reply(conn.get(), xcb_query_tree(conn.get(), conn.root()), nullptr));
    REQUIRE(reply);
    std::vector<xcb_window_t> result;
    auto* children = xcb_query_tree_children(reply.get());
    for (int i = 0; i < xcb_query_tree_children_length(reply.get()); ++i)
        if (std::ranges::find(windows, children[i]) != windows.end())
            result.push_back(children[i]);
    return result;
}

std::vector<xcb_window_t> published_order(X11Connection& conn)
{
    return get_window_property_windows(conn.get(), conn.root(), intern_atom(conn.get(), "_NET_CLIENT_LIST_STACKING"));
}

} // namespace

TEST_CASE("Integration: focus restores to previous tiled window after destroy", "[integration][focus]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));
    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);
    REQUIRE(map_until_active(conn, w2));
    destroy_window(conn, w2);
    REQUIRE(wait_for_active_window(conn, w1));
}

TEST_CASE(
    "Integration: tiled activation restacks, but _NET_RESTACK_WINDOW does not override managed stack policy",
    "[integration][focus][stacking]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));
    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);
    REQUIRE(map_until_active(conn, w2));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, w2, w1); }));

    request_restack_above(conn, w1, w2);
    observe_title_after_events(conn, w1);
    REQUIRE(wait_for_active_window(conn, w2));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, w2, w1); }));

    request_activation(conn, w1);
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, w1, w2); }));
}

TEST_CASE(
    "Integration: neither _NET_RESTACK_WINDOW nor focus raises a tiled window above a floating dialog",
    "[integration][focus][stacking]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t tiled = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, tiled));
    xcb_window_t floating = map_dialog(conn, 60, 60, 180, 120);
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, floating, tiled); }));

    request_restack_above(conn, tiled, floating);
    observe_title_after_events(conn, tiled);
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, floating, tiled); }));

    request_activation(conn, tiled);
    REQUIRE(wait_for_active_window(conn, tiled));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, floating, tiled); }));
}

TEST_CASE(
    "Integration: tiled window mapped after a floating dialog stays below it",
    "[integration][focus][stacking][regression]"
)
{
    // Regression test for the floating-behind-tile bug:
    // when a fresh tiled window is mapped while a floating dialog already
    // exists, the X server places the new window at the top of the stack by
    // default.  The WM must restack so the dialog ends up above the new tile.
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t parent_tile = create_window(conn, 10, 10, 200, 150);

    REQUIRE(map_until_active(conn, parent_tile));

    xcb_window_t floating = create_window(conn, 60, 60, 180, 120);
    set_window_type(conn, floating, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    set_transient_for(conn, floating, parent_tile);
    REQUIRE(map_until_active(conn, floating));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, floating, parent_tile); }));

    // Map a second tile.  Without global stacking, this freshly mapped X
    // window would sit at the top of the stack and obscure the floating
    // dialog.
    xcb_window_t intruder_tile = create_window(conn, 30, 30, 220, 170);
    REQUIRE(map_until_active(conn, intruder_tile));

    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, floating, intruder_tile); }));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, floating, parent_tile); }));
}

TEST_CASE("Integration: floating window grabs focus and yields on destroy", "[integration][focus][floating]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t tiled = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, tiled));
    xcb_window_t floating = map_dialog(conn, 60, 60, 180, 120);
    REQUIRE(wait_for_window_class(conn, floating, "floating"));
    destroy_window(conn, floating);
    REQUIRE(wait_for_active_window(conn, tiled));
}

TEST_CASE(
    "Integration: a hidden floating rule window takes no focus and defers configure requests until shown",
    "[integration][focus][floating][rules][workspace][configure]"
)
{
    auto test_env = TestEnvironment::create(R"(
[workspaces]
names = ["one", "two"]

[[rules]]
match = { class = "FloatHidden" }
apply = { floating = true, workspace = 1 }
)");
    auto& conn = test_env.conn;

    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");

    xcb_window_t fallback = create_window(conn, 10, 10, 220, 160);

    REQUIRE(map_until_active(conn, fallback));

    xcb_window_t floating = create_window(conn, 60, 60, 220, 160);
    set_window_wm_class(conn, floating, "float-hidden", "FloatHidden");
    map_window(conn, floating);

    REQUIRE(wait_for_property_cardinal(conn.get(), floating, intern_atom(conn.get(), "_NET_WM_DESKTOP"), 1));
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 0));
    REQUIRE(wait_for_condition([&]() { return is_hidden(conn, floating); }));
    REQUIRE(wait_for_active_window(conn, fallback));

    uint32_t values[] = { 100, 110, 260, 180 };
    xcb_configure_window(
        conn.get(),
        floating,
        XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
        values
    );
    xcb_flush(conn.get());

    observe_title_after_events(conn, floating);
    REQUIRE(is_hidden(conn, floating));
    REQUIRE(wait_for_active_window(conn, fallback));

    send_client_message(conn, conn.root(), net_current_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 1));
    REQUIRE(wait_for_window_geometry(conn, floating, 100, 110, 260, 180));
    REQUIRE_FALSE(is_hidden(conn, floating));
}

TEST_CASE(
    "Integration: a hidden client that echoes its known position stays on screen",
    "[integration][focus][floating][workspace][configure]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    uint32_t const structure = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn.get(), window, XCB_CW_EVENT_MASK, &structure);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    REQUIRE(map_until_active(conn, window));
    auto shown = require_window_geometry(conn, window);
    ipc_ok("workspace switch 1");
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, window); }));
    ipc_ok("version");
    (void)get_input_focus(conn);
    // Like toolkits, the client takes the last ConfigureNotify as its position.
    std::optional<std::pair<int16_t, int16_t>> known;
    for (auto const& configure : drain_events<xcb_configure_notify_event_t>(conn, XCB_CONFIGURE_NOTIFY))
        if (configure.window == window)
            known = std::pair{ configure.x, configure.y };
    REQUIRE(known);
    CHECK(*known == std::pair{ shown.x, shown.y });
    // Whatever it was told, a resize at its hiding place keeps it reachable.
    for (int16_t x : { known->first, int16_t{ INT16_MAX } })
    {
        uint32_t values[] = {
            static_cast<uint32_t>(x), static_cast<uint32_t>(known->second), shown.width + 20u, shown.height
        };
        xcb_configure_window(
            conn.get(),
            window,
            XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
            values
        );
        observe_title_after_events(conn, window);
    }
    ipc_ok("workspace switch 0");
    REQUIRE(wait_for_condition([&] { return !is_hidden(conn, window); }));
    CHECK(require_window_geometry(conn, window)
          == lwm::Geometry{ shown.x, shown.y, static_cast<uint16_t>(shown.width + 20), shown.height });
}

TEST_CASE(
    "Integration: focused initially urgent floating window clears urgency",
    "[integration][focus][floating][urgent]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    REQUIRE(map_until_active(conn, create_window(conn, 10, 10, 220, 160)));
    xcb_window_t floating = create_window(conn, 60, 60, 220, 160);
    set_window_type(conn, floating, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    set_wm_hints(conn, floating, true, true);
    REQUIRE(map_until_active(conn, floating));
    REQUIRE(wait_for_state(conn, floating, "_NET_WM_STATE_DEMANDS_ATTENTION", false));
}

TEST_CASE("Integration: a mouse command acts on the clicked window, never another", "[integration][focus][mouse]")
{
    bool focusable = GENERATE(true, false);
    CAPTURE(focusable);
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    require_xtest(conn);

    xcb_window_t clicked = create_window(conn, 10, 10, 320, 220);
    if (!focusable)
        set_wm_hints(conn, clicked, false);
    map_window(conn, clicked);
    REQUIRE(wait_for_window_class(conn, clicked, "tiled"));
    xcb_window_t other = create_window(conn, 10, 10, 320, 220);
    REQUIRE(map_until_active(conn, other));

    // The default Super+Button2 binding is the command "window float".
    auto geometry = require_window_geometry(conn, clicked);
    int16_t center_x = static_cast<int16_t>(geometry.x + geometry.width / 2);
    int16_t center_y = static_cast<int16_t>(geometry.y + geometry.height / 2);
    REQUIRE(send_mouse_chord(conn, XStringToKeysym("Super_L"), XCB_BUTTON_INDEX_2, center_x, center_y));
    observe_title_after_events(conn, other);

    if (focusable)
    {
        REQUIRE(wait_for_active_window(conn, clicked));
        CHECK(wait_for_window_class(conn, clicked, "floating"));
    }
    else
    {
        // A window that refuses focus runs nothing, and the command cannot reach another window.
        CHECK(window_class(conn, clicked) == "tiled");
        CHECK(wait_for_active_window(conn, other));
    }
    CHECK(window_class(conn, other) == "tiled");
}

TEST_CASE("Integration: a mouse command over no window acts on no window", "[integration][focus][mouse]")
{
    auto test_env = TestEnvironment::create(R"(
[mousebinds]
"super+2" = "window float"
"super+3" = "workspace next"
)");
    auto& conn = test_env.conn;
    require_xtest(conn);
    xcb_window_t window = create_window(conn, 10, 10, 320, 220);
    REQUIRE(map_until_active(conn, window));
    // The padding at the monitor's corner is bare root.
    REQUIRE(send_mouse_chord(conn, XStringToKeysym("Super_L"), XCB_BUTTON_INDEX_2, 2, 2));
    observe_title_after_events(conn, window);
    CHECK(window_class(conn, window) == "tiled");
    CHECK(wait_for_active_window(conn, window));
    // Commands that need no window still run there.
    REQUIRE(send_mouse_chord(conn, XStringToKeysym("Super_L"), XCB_BUTTON_INDEX_3, 2, 2));
    auto current = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    CHECK(wait_for_property_cardinal(conn.get(), conn.root(), current, 1));
}

TEST_CASE(
    "Integration: fullscreen window keeps zero border width when focus leaves and returns",
    "[integration][focus][fullscreen]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 640, 360);
    REQUIRE(map_until_active(conn, w1));
    make_fullscreen(conn, w1);
    auto border_width_is_zero = [&] { return get_window_border_width(conn, w1) == 0; };
    REQUIRE(wait_for_condition(border_width_is_zero));

    // A transient may take focus above its fullscreen parent.
    xcb_window_t w2 = create_window(conn, 60, 60, 320, 180);
    set_window_type(conn, w2, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    xcb_icccm_set_wm_transient_for(conn.get(), w2, w1);
    REQUIRE(map_until_active(conn, w2));
    REQUIRE(wait_for_x_input_focus(conn, w2));
    REQUIRE(border_width_is_zero());
    request_activation(conn, w1);
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_x_input_focus(conn, w1));
    REQUIRE(has_state(conn, w1, "_NET_WM_STATE_FULLSCREEN"));
    REQUIRE(border_width_is_zero());
}

TEST_CASE(
    "Integration: floating fullscreen window keeps fullscreen geometry across restart",
    "[integration][focus][fullscreen][restart]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t window = map_dialog(conn, 10, 10, 320, 220);
    auto floating_geometry = require_window_geometry(conn, window);
    REQUIRE(floating_geometry.width < conn.screen()->width_in_pixels);
    REQUIRE(floating_geometry.height < conn.screen()->height_in_pixels);

    // Floating fullscreen geometry is applied immediately, not only after hide/show.
    auto const* screen = conn.screen();
    make_fullscreen(conn, window);
    REQUIRE(wait_for_window_geometry(conn, window, 0, 0, screen->width_in_pixels, screen->height_in_pixels));

    restart_wm(conn);
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_FULLSCREEN"));
    REQUIRE(wait_for_window_geometry(conn, window, 0, 0, screen->width_in_pixels, screen->height_in_pixels));
}

TEST_CASE(
    "Integration: fullscreen round-trip preserves below layer request",
    "[integration][focus][fullscreen][stacking]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t window = create_window(conn, 10, 10, 360, 240);

    REQUIRE(map_until_active(conn, window));

    request_state(conn, window, StateAction::add, "_NET_WM_STATE_BELOW");
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_BELOW"));

    make_fullscreen(conn, window);

    request_state(conn, window, StateAction::remove, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_FULLSCREEN", false));
    REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_BELOW"));
}

TEST_CASE(
    "Integration: map-time initial fullscreen request replaces current fullscreen owner",
    "[integration][focus][fullscreen][manage]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t w1 = create_window(conn, 10, 10, 640, 360);

    REQUIRE(map_until_active(conn, w1));
    make_fullscreen(conn, w1);

    xcb_window_t w2 = create_window(conn, 40, 40, 640, 360);
    set_atoms(conn, w2, "_NET_WM_STATE", { intern_atom(conn.get(), "_NET_WM_STATE_FULLSCREEN") });
    REQUIRE(map_until_active(conn, w2));
    REQUIRE(wait_for_state(conn, w2, "_NET_WM_STATE_FULLSCREEN"));
    // Old fullscreen window keeps its state — suppressed, not stripped
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_FULLSCREEN"));
}

TEST_CASE(
    "Integration: a fullscreen owner hides and keeps above its suppressed sibling",
    "[integration][focus][fullscreen][visibility][activation][stacking][transient][diagnostic]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 640, 360);
    REQUIRE(map_until_active(conn, w1));
    make_fullscreen(conn, w1);
    xcb_window_t w2 = create_window(conn, 80, 80, 320, 180);
    map_window(conn, w2);
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_condition([&]() { return is_hidden(conn, w2); }));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, w1, w2); }));

    SECTION("_NET_ACTIVE_WINDOW ignores the sibling and marks attention")
    {
        request_activation(conn, w2, 1);
        REQUIRE(wait_for_active_window(conn, w1));
        REQUIRE(wait_for_state(conn, w2, "_NET_WM_STATE_DEMANDS_ATTENTION"));
    }
    SECTION("_NET_RESTACK_WINDOW cannot raise the sibling above the owner")
    {
        request_restack_above(conn, w2, w1);
        observe_title_after_events(conn, w1);
        REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, w1, w2); }));
    }
    SECTION("The sibling's transient stays hidden")
    {
        xcb_window_t w3 = create_window(conn, 120, 120, 200, 120);
        set_window_type(conn, w3, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
        set_transient_for(conn, w3, w2);
        map_window(conn, w3);
        REQUIRE(wait_for_active_window(conn, w1));
        REQUIRE(wait_for_condition([&]() { return is_hidden(conn, w3); }));
        REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, w1, w2); }));
    }
}

TEST_CASE(
    "Integration: a sticky fullscreen owner keeps focus from windows it covers elsewhere",
    "[integration][focus][fullscreen][activation][ipc]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");

    xcb_window_t owner = create_window(conn, 10, 10, 640, 360);

    REQUIRE(map_until_active(conn, owner));

    request_state(conn, owner, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    request_state(conn, owner, StateAction::add, "_NET_WM_STATE_STICKY");
    REQUIRE(wait_for_state(conn, owner, "_NET_WM_STATE_FULLSCREEN"));
    REQUIRE(wait_for_state(conn, owner, "_NET_WM_STATE_STICKY"));

    xcb_window_t target = create_window(conn, 80, 80, 320, 180);
    map_window(conn, target);
    REQUIRE(wait_for_active_window(conn, owner));

    send_client_message(conn, target, net_wm_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), target, net_wm_desktop, 1));
    REQUIRE(wait_for_active_window(conn, owner));

    uint32_t desktop = 1; // The user's own command still goes to the window's workspace.
    SECTION("_NET_ACTIVE_WINDOW")
    {
        request_activation(conn, target);
        observe_title_after_events(conn, target);
        desktop = 0; // A request that cannot show its window moves nothing.
    }
    SECTION("lwmctl reports the redirected focus as failure")
    {
        auto result = run_lwmctl(test_env.wm, { "window", "focus", std::to_string(target) });
        REQUIRE(result);
        REQUIRE(result->exit_code != 0);
        REQUIRE(result->stderr_text.find("focus request refused") != std::string::npos);
    }

    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), intern_atom(conn.get(), "_NET_CURRENT_DESKTOP"), desktop));
    REQUIRE(wait_for_active_window(conn, owner));
}

TEST_CASE(
    "Integration: fullscreen suppression stays scoped to the visible workspace",
    "[integration][focus][fullscreen][workspace]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");

    xcb_window_t w1 = create_window(conn, 10, 10, 640, 360);

    REQUIRE(map_until_active(conn, w1));
    make_fullscreen(conn, w1);

    xcb_window_t w2 = create_window(conn, 80, 80, 320, 180);
    map_window(conn, w2);
    REQUIRE(wait_for_active_window(conn, w1));

    send_client_message(conn, w2, net_wm_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), w2, net_wm_desktop, 1));

    request_activation(conn, w2);

    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 1));
    REQUIRE(wait_for_active_window(conn, w2));
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_FULLSCREEN"));
}

TEST_CASE(
    "Integration: suppressed floating sibling cannot restack above fullscreen owner",
    "[integration][focus][fullscreen][stacking]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t w1 = create_window(conn, 10, 10, 640, 360);

    REQUIRE(map_until_active(conn, w1));
    make_fullscreen(conn, w1);

    xcb_window_t w2 = create_window(conn, 80, 80, 320, 180);
    set_window_type(conn, w2, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    map_window(conn, w2);
    REQUIRE(wait_for_window_class(conn, w2, "floating"));
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, w1, w2); }));

    uint32_t values[] = { w1, XCB_STACK_MODE_ABOVE };
    xcb_configure_window(conn.get(), w2, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, values);
    xcb_flush(conn.get());
    observe_title_after_events(conn, w1);

    REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, w1, w2); }));
}

TEST_CASE(
    "Integration: sticky window on another workspace can take focus and yields it to the fallback",
    "[integration][focus][sticky]"
)
{
    auto test_env = TestEnvironment::create(kHiding);
    auto& conn = test_env.conn;

    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");

    xcb_window_t fallback = create_window(conn, 10, 10, 220, 160);

    REQUIRE(map_until_active(conn, fallback));
    xcb_window_t sticky = create_window(conn, 40, 40, 220, 160);
    REQUIRE(map_until_active(conn, sticky));

    send_client_message(conn, sticky, net_wm_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), sticky, net_wm_desktop, 1));
    REQUIRE(wait_for_active_window(conn, fallback));

    request_state(conn, sticky, StateAction::add, "_NET_WM_STATE_STICKY");
    REQUIRE(wait_for_state(conn, sticky, "_NET_WM_STATE_STICKY"));
    request_activation(conn, sticky);
    REQUIRE(wait_for_active_window(conn, sticky));
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), intern_atom(conn.get(), "_NET_CURRENT_DESKTOP"), 0));

    SECTION("Dismissing the visible sticky window")
    {
        hide(conn, sticky);
        REQUIRE(wait_for_state(conn, sticky, "_NET_WM_STATE_HIDDEN"));
    }
    SECTION("Removing sticky from the off-workspace active window")
    {
        request_state(conn, sticky, StateAction::remove, "_NET_WM_STATE_STICKY");
        REQUIRE(wait_for_state(conn, sticky, "_NET_WM_STATE_STICKY", false));
        REQUIRE(wait_for_condition([&]() { return is_hidden(conn, sticky); }));
    }
    REQUIRE(wait_for_active_window(conn, fallback));
}

TEST_CASE(
    "Integration: fullscreen loser is hidden when a new owner takes over and regains ownership after it exits",
    "[integration][focus][fullscreen][handoff][floating]"
)
{
    bool floating = GENERATE(false, true);
    CAPTURE(floating);
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t w1 = floating ? map_dialog(conn, 100, 120, 320, 180) : create_window(conn, 10, 10, 640, 360);
    if (!floating)
        REQUIRE(map_until_active(conn, w1));
    make_fullscreen(conn, w1);

    xcb_window_t w2 = create_window(conn, 20, 20, 640, 360);
    map_window(conn, w2);
    // w2 is suppressed by w1's fullscreen until w2 claims ownership via fullscreen request
    request_state(conn, w2, StateAction::add, "_NET_WM_STATE_FULLSCREEN");

    REQUIRE(wait_for_state(conn, w2, "_NET_WM_STATE_FULLSCREEN"));
    // Old fullscreen window keeps state but is hidden (suppressed)
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_FULLSCREEN"));
    REQUIRE(wait_for_condition([&]() { return is_hidden(conn, w1); }));

    // After destroying the owner, the suppressed fullscreen window regains ownership
    destroy_window(conn, w2);
    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_FULLSCREEN"));
    REQUIRE(wait_for_condition([&]() { return !is_hidden(conn, w1); }));
}

TEST_CASE("Integration: applications cannot minimize themselves", "[integration][focus][fullscreen][iconify]")
{
    bool fullscreen = GENERATE(false, true);
    CAPTURE(fullscreen);
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    auto atom = [&](char const* name) { return intern_atom(conn.get(), name); };
    xcb_atom_t hidden = atom("_NET_WM_STATE_HIDDEN");
    xcb_atom_t wm_state = atom("WM_STATE");

    // LWM neither offers minimizing nor the features it removed, and advertises every state it keeps.
    for (auto name : { "_NET_WM_ACTION_MINIMIZE", "_NET_SHOWING_DESKTOP", "_NET_WM_PING" })
    {
        CAPTURE(name);
        CHECK_FALSE(property_has_atom(conn.get(), conn.root(), atom("_NET_SUPPORTED"), atom(name)));
    }
    for (auto name : { "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_ABOVE", "_NET_WM_STATE_BELOW",
                       "_NET_WM_STATE_STICKY", "_NET_WM_STATE_MODAL", "_NET_WM_STATE_SKIP_TASKBAR",
                       "_NET_WM_STATE_SKIP_PAGER", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT",
                       "_NET_WM_STATE_HIDDEN", "_NET_WM_STATE_DEMANDS_ATTENTION", "_NET_WM_STATE_FOCUSED" })
    {
        CAPTURE(name);
        CHECK(property_has_atom(conn.get(), conn.root(), atom("_NET_SUPPORTED"), atom(name)));
    }

    // An iconic initial state is ignored at map.
    xcb_window_t w1 = create_window(conn, 10, 10, 640, 360);
    xcb_icccm_wm_hints_t hints{ };
    hints.flags = XCB_ICCCM_WM_HINT_STATE;
    hints.initial_state = XCB_ICCCM_WM_STATE_ICONIC;
    xcb_icccm_set_wm_hints(conn.get(), w1, &hints);
    REQUIRE(map_until_active(conn, w1));
    CHECK(get_wm_state(conn, w1, wm_state) == XCB_ICCCM_WM_STATE_NORMAL);
    CHECK_FALSE(has_state(conn, w1, hidden));
    CHECK_FALSE(property_has_atom(conn.get(), w1, atom("_NET_WM_ALLOWED_ACTIONS"), atom("_NET_WM_ACTION_MINIMIZE")));
    if (fullscreen)
        make_fullscreen(conn, w1);

    // Neither _NET_WM_STATE_HIDDEN nor ICCCM WM_CHANGE_STATE hides a window.
    request_state(conn, w1, StateAction::add, "_NET_WM_STATE_HIDDEN");
    send_client_message(conn, w1, atom("WM_CHANGE_STATE"), XCB_ICCCM_WM_STATE_ICONIC);
    observe_title_after_events(conn, w1);
    CHECK(get_wm_state(conn, w1, wm_state) == XCB_ICCCM_WM_STATE_NORMAL);
    CHECK_FALSE(has_state(conn, w1, hidden));
    CHECK_FALSE(is_hidden(conn, w1));
    CHECK(wait_for_active_window(conn, w1));
}

TEST_CASE("Integration: a window that asks for no focus maps without taking it", "[integration][focus][user_time]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto active = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, active));
    auto window = create_window(conn, 10, 10, 200, 200);
    // Toolkits keep the time on the window itself or on one it names.
    auto holder = window;
    uint32_t time = 0;
    SECTION("On the window") { }
    SECTION("On its user-time window")
    {
        holder = create_window(conn, -10, -10, 1, 1);
        set_property(conn, window, "_NET_WM_USER_TIME_WINDOW", XCB_ATOM_WINDOW, { &holder, 1 });
    }
    set_property(conn, holder, "_NET_WM_USER_TIME", XCB_ATOM_CARDINAL, { &time, 1 });
    map_window(conn, window);
    REQUIRE(wait_for_window_class(conn, window, "tiled"));
    observe_title_after_events(conn, window);
    CHECK_FALSE(is_hidden(conn, window));
    CHECK(wait_for_active_window(conn, active));
    // The user can still choose it.
    ipc_ok("window focus " + std::to_string(window));
    REQUIRE(wait_for_active_window(conn, window));
}

TEST_CASE("Integration: a focus change clears _NET_WM_STATE_FOCUSED from the previous window", "[integration][focus][ewmh]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t w1 = create_window(conn, 20, 20, 320, 200);

    REQUIRE(map_until_active(conn, w1));
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_FOCUSED"));

    xcb_window_t w2 = create_window(conn, 80, 80, 320, 200);

    REQUIRE(map_until_active(conn, w2));

    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_FOCUSED", false));
    REQUIRE(wait_for_state(conn, w2, "_NET_WM_STATE_FOCUSED"));
}

TEST_CASE(
    "Integration: transients stack above their parent and follow its visibility across workspace switch",
    "[integration][transient][workspace][stacking]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    xcb_atom_t net_number_of_desktops = intern_atom(conn.get(), "_NET_NUMBER_OF_DESKTOPS");

    uint32_t num_desktops = require_property_cardinal(conn.get(), conn.root(), net_number_of_desktops);
    REQUIRE(num_desktops >= 2);

    // Start on workspace 0.
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 0));

    // A tiled parent with two transients, each with WM_TRANSIENT_FOR set before mapping.
    xcb_window_t parent = create_window(conn, 10, 10, 300, 200);
    REQUIRE(map_until_active(conn, parent));
    std::vector<xcb_window_t> transients;
    for (int16_t offset : { 40, 70 })
    {
        xcb_window_t transient = create_window(conn, offset, offset, 180, 120);
        set_transient_for(conn, transient, parent);
        REQUIRE(map_until_active(conn, transient));
        transients.push_back(transient);
    }
    std::vector<xcb_window_t> family = { parent, transients[0], transients[1] };

    // Both transients must be stacked above the parent.
    for (auto transient : transients)
        REQUIRE(wait_for_condition([&]() { return is_stacked_above(conn, transient, parent); }));

    // Switch to workspace 1: the parent and its transients are hidden.
    send_client_message(conn, conn.root(), net_current_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 1));
    for (auto window : family) REQUIRE(wait_for_condition([&]() { return is_hidden(conn, window); }));

    // Switch back to workspace 0: they are shown again.
    send_client_message(conn, conn.root(), net_current_desktop, 0);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 0));
    for (auto window : family) REQUIRE(wait_for_condition([&]() { return !is_hidden(conn, window); }));
}

TEST_CASE("Integration: unchanged stacking policy repairs an external server restack", "[integration][stacking]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 0, 0);
    xcb_flush(conn.get());
    std::vector<xcb_window_t> windows;
    for (int i = 0; i < 6; ++i)
    {
        windows.push_back(create_window(conn, 10, 10, 100, 100));
        REQUIRE(map_until_active(conn, windows.back()));
    }
    auto actual_order = [&] { return server_order(conn, windows); };
    REQUIRE(wait_for_condition([&] { return actual_order() == windows; }));
    // Bypass SubstructureRedirect to mutate server order outside the WM funnel.
    uint32_t override_redirect = 1, above = XCB_STACK_MODE_ABOVE;
    xcb_change_window_attributes(conn.get(), windows.front(), XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
    xcb_configure_window(conn.get(), windows.front(), XCB_CONFIG_WINDOW_STACK_MODE, &above);
    override_redirect = 0;
    xcb_change_window_attributes(conn.get(), windows.front(), XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition(
        [&]
        {
            auto order = actual_order();
            return !order.empty() && order.back() == windows.front();
        }
    ));
    ipc_ok("window focus " + std::to_string(windows.back()));
    REQUIRE(wait_for_condition([&] { return actual_order() == windows; }));
}

TEST_CASE(
    "Integration: focus replaces client-written state atoms and reasserts unchanged focus",
    "[integration][focus][ewmh]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto a = create_window(conn, 10, 10, 100, 100);
    REQUIRE(map_until_active(conn, a));
    auto b = create_window(conn, 10, 10, 100, 100);
    REQUIRE(map_until_active(conn, b));
    auto unknown = intern_atom(conn.get(), "_LWM_TEST_UNKNOWN_STATE");
    auto focused = intern_atom(conn.get(), "_NET_WM_STATE_FOCUSED");
    set_atoms(conn, a, "_NET_WM_STATE", { unknown });
    set_atoms(conn, b, "_NET_WM_STATE", { unknown, focused });
    for (auto target : { a, b })
    {
        ipc_ok("window focus " + std::to_string(target));
        CHECK(has_state(conn, target, focused));
        CHECK_FALSE(has_state(conn, target == a ? b : a, focused));
        CHECK_FALSE(has_state(conn, a, unknown));
        CHECK_FALSE(has_state(conn, b, unknown));
    }
    set_atoms(conn, b, "_NET_WM_STATE", { unknown });
    xcb_set_input_focus(conn.get(), XCB_INPUT_FOCUS_POINTER_ROOT, conn.root(), XCB_CURRENT_TIME);
    xcb_flush(conn.get());
    REQUIRE(wait_for_x_input_focus(conn, conn.root()));
    ipc_ok("window focus " + std::to_string(b));
    REQUIRE(wait_for_x_input_focus(conn, b));
    CHECK(has_state(conn, b, focused));
    CHECK_FALSE(has_state(conn, b, unknown));
}

TEST_CASE(
    "Integration: consecutive focus cycling walks stable MRU and resets after activation",
    "[integration][focus][cycle]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 0, 0);
    xcb_flush(conn.get());
    std::vector<xcb_window_t> windows;
    for (int i = 0; i < 4; ++i)
    {
        auto w = create_window(conn, 20, 20, 200, 150);
        if (i == 1)
            set_transient_for(conn, w, windows.front());
        windows.push_back(w);
        REQUIRE(map_until_active(conn, w));
    }
    auto command = [&](std::string argument, xcb_window_t expected)
    {
        REQUIRE(send_ipc_command("window focus " + argument) == "ok");
        REQUIRE(wait_for_active_window(conn, expected));
        REQUIRE(wait_for_x_input_focus(conn, expected));
    };
    // Establish recency independently of mapping/layout order: 0, 2, 1, 3.
    for (int i : { 3, 1, 2, 0 }) command(std::to_string(windows[i]), windows[i]);
    for (int i : { 2, 1, 3, 0, 2 }) command("next", windows[i]);
    for (int i : { 0, 3, 1, 2 }) command("prev", windows[i]);
    // Explicit same-window activation also starts a fresh MRU traversal.
    command(std::to_string(windows[2]), windows[2]);
    command("next", windows[1]);
    command("next", windows[3]);
    // Destruction of an inactive member must not leave a stale target.
    destroy_window(conn, windows[0]);
    observe_title_after_events(conn, windows[3]);
    command("next", windows[2]);
    REQUIRE(map_until_active(conn, create_window(conn, 20, 20, 200, 150)));
    command("next", windows[2]);
    command("next", windows[3]);
}

TEST_CASE(
    "Integration: keyboard cycling includes sticky tiles and observes changed input hints",
    "[integration][focus][cycle]"
)
{
    auto env = TestEnvironment::create(R"(
[workspaces]
names = ["1", "2"]
[binds]
"F5" = "window focus next"
"F6" = "window focus prev"
)");
    auto& conn = env.conn;
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 0, 0);
    xcb_flush(conn.get());
    auto sticky = create_window(conn, 20, 20, 200, 150);
    set_atoms(conn, sticky, "_NET_WM_STATE", { intern_atom(conn.get(), "_NET_WM_STATE_STICKY") });
    REQUIRE(map_until_active(conn, sticky));
    auto current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    send_client_message(conn, conn.root(), current_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), current_desktop, 1));
    auto a = create_window(conn, 20, 20, 200, 150);
    REQUIRE(map_until_active(conn, a));
    auto b = create_window(conn, 20, 20, 200, 150);
    REQUIRE(map_until_active(conn, b));
    auto key = [&](xcb_keysym_t symbol, xcb_window_t expected)
    {
        REQUIRE(send_key(conn, symbol));
        observe_title_after_events(conn, b);
        REQUIRE(wait_for_active_window(conn, expected));
    };
    key(XK_F5, a);
    key(XK_F5, sticky);
    key(XK_F6, a);
    set_wm_hints(conn, sticky, false);
    observe_title_after_events(conn, b);
    key(XK_F5, b);
    set_wm_hints(conn, sticky, true);
    observe_title_after_events(conn, b);
    key(XK_F6, sticky);
}

TEST_CASE(
    "Integration: transient chains and cycles have stable server and published order",
    "[integration][stacking][transient][stack_order]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 0, 0);
    xcb_flush(conn.get());
    std::vector<xcb_window_t> windows;
    for (int i = 0; i < 3; ++i) windows.push_back(map_dialog(conn, 20, 20, 200, 150));
    auto [a, b, c] = std::tuple{ windows[0], windows[1], windows[2] };
    auto require_order = [&](std::vector<xcb_window_t> const& expected)
    {
        observe_title_after_events(conn, c);
        REQUIRE(wait_for_condition(
            [&] { return published_order(conn) == expected && server_order(conn, windows) == expected; }
        ));
    };
    set_transient_for(conn, a, b);
    set_transient_for(conn, b, c);
    require_order({ c, b, a });
    set_transient_for(conn, c, a);
    // The link that would close the cycle is ignored.
    require_order({ c, b, a });
    for (int i = 0; i < 3; ++i)
    {
        ipc_ok("window focus " + std::to_string(c));
        require_order({ c, b, a });
    }
    set_transient_for(conn, b, b);
    require_order({ b, a, c });
    set_transient_for(conn, b, 0x7fffffff);
    require_order({ b, a, c });
    set_transient_for(conn, c, b);
    for (auto target : { a, c })
    {
        ipc_ok("window focus " + std::to_string(target));
        require_order(target == a ? std::vector<xcb_window_t>{ b, c, a } : std::vector<xcb_window_t>{ b, a, c });
    }
    set_transient_for(conn, c, a);
    require_order({ b, a, c });
    // Removing an actual parent releases its child's ordering constraint.
    destroy_window(conn, b);
    windows = { a, c };
    require_order({ a, c });
}

TEST_CASE(
    "Integration: fullscreen-suppressed clients precede visible desktops in published order",
    "[integration][stacking][fullscreen][stack_order]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto desktop = create_window(conn, 0, 0, 100, 100);
    set_window_type(conn, desktop, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DESKTOP"));
    map_window(conn, desktop);
    auto suppressed = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, suppressed));
    auto owner = create_window(conn, 20, 20, 200, 150);
    REQUIRE(map_until_active(conn, owner));
    request_state(conn, owner, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    observe_title_after_events(conn, owner);
    REQUIRE(is_hidden(conn, suppressed));
    REQUIRE(published_order(conn) == std::vector<xcb_window_t>{ suppressed, desktop, owner });
    REQUIRE(is_stacked_above(conn, owner, desktop));
    REQUIRE(is_stacked_above(conn, desktop, suppressed));
    auto current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    send_client_message(conn, conn.root(), current_desktop, 1);
    observe_title_after_events(conn, owner);
    REQUIRE(is_hidden(conn, owner));
    REQUIRE(published_order(conn) == std::vector<xcb_window_t>{ suppressed, owner, desktop });
    REQUIRE(is_stacked_above(conn, desktop, owner));
    REQUIRE(is_stacked_above(conn, owner, suppressed));
    send_client_message(conn, conn.root(), current_desktop, 0);
    observe_title_after_events(conn, owner);
    REQUIRE_FALSE(is_hidden(conn, owner));
    REQUIRE(is_stacked_above(conn, owner, desktop));
}

TEST_CASE("Integration: focus that restacks windows under a still pointer stays", "[integration][focus][stacking]")
{
    auto env = TestEnvironment::create("[layout]\nstrategy = \"monocle\"\n");
    auto& conn = env.conn;
    std::vector<xcb_window_t> tiles;
    for (int i = 0; i < 3; ++i)
    {
        tiles.push_back(create_window(conn, 10, 10, 200, 150));
        REQUIRE(map_until_active(conn, tiles.back()));
    }
    auto floating = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, floating));
    ipc_ok("window float");
    // Keep the floating window away from the pointer, which rests over the tiles.
    uint32_t const corner[] = { 1000, 600 };
    xcb_configure_window(conn.get(), floating, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, corner);
    ipc_ok("window focus " + std::to_string(tiles.front()));
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 300, 300);
    xcb_flush(conn.get());
    observe_title_after_events(conn, tiles.front());
    REQUIRE(ipc_json("window list").at("focused") == tiles.front());
    // Focusing the floating window lowers the first tile below the last one, which
    // the pointer now enters without moving.
    ipc_ok("window focus " + std::to_string(floating));
    observe_title_after_events(conn, floating);
    CHECK(ipc_json("window list").at("focused") == floating);
}
