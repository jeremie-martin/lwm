#include "restart_handoff.hpp"
#include "state_watch.hpp"
#include "wm_observations.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>
#include <random>
#include <xcb/xcb_icccm.h>

using namespace lwm::test;

TEST_CASE(
    "Integration: kind transitions preserve normal geometry across presentation states",
    "[integration][transition][geometry][rules]"
)
{
    bool rules = GENERATE(false, true);
    auto presentation = GENERATE("normal", "fullscreen", "hidden", "maximized");
    CAPTURE(rules, presentation);
    auto env = TestEnvironment::create(R"(
[workspaces]
names = ["1", "2"]
[[rules]]
match = { title = 'float' }
apply = { floating = true, fullscreen = false }
[[rules]]
match = { title = 'tile' }
apply = { floating = false }
)");
    auto& conn = env.conn;
    auto instance = wm_instance(conn);
    auto peer = create_window(conn, 20, 30, 400, 300);
    REQUIRE(map_until_active(conn, peer));
    auto window = create_window(conn, 60, 70, 320, 240);
    REQUIRE(map_until_active(conn, window));
    auto normal = require_window_geometry(conn, window);
    auto peer_tiled = require_window_geometry(conn, peer);
    auto kind = [&](bool floating)
    {
        if (rules)
            set_window_title(conn, window, floating ? "float" : "tile");
        else
            set_window_type(
                conn,
                window,
                intern_atom(conn.get(), floating ? "_NET_WM_WINDOW_TYPE_DIALOG" : "_NET_WM_WINDOW_TYPE_NORMAL")
            );
        REQUIRE(wait_for_window_class(conn, window, floating ? "floating" : "tiled"));
    };
    if (std::string_view(presentation) == "fullscreen")
    {
        request_state(conn, window, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
        REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_FULLSCREEN"));
    }
    else if (std::string_view(presentation) == "hidden")
    {
        ipc_ok("workspace switch 1");
        REQUIRE(wait_for_condition([&] { return is_hidden(conn, window); }));
    }
    else if (std::string_view(presentation) == "maximized")
    {
        kind(true);
        request_state(conn, window, StateAction::add, "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT");
        REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_MAXIMIZED_HORZ"));
        kind(false);
    }
    kind(true);
    // Metadata changes keep fullscreen intent; the rule explicitly clears it.
    request_state(conn, window, StateAction::remove, "_NET_WM_STATE_FULLSCREEN");
    request_state(conn, window, StateAction::remove, "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT");
    ipc_ok("workspace switch 0");
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, window) == normal; }));
    REQUIRE(get_window_geometry(conn, peer) != peer_tiled);
    lwm::Geometry moved{ 55, 66, 311, 217 };
    uint32_t values[] = { 55, 66, 311, 217 };
    xcb_configure_window(
        conn.get(),
        window,
        XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
        values
    );
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, window) == moved; }));
    kind(false);
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, peer) == peer_tiled; }));
    kind(true);
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, window) == moved; }));
    REQUIRE(wm_instance(conn) == instance);
}

TEST_CASE(
    "Integration: transient parent changes reconcile fullscreen visibility",
    "[integration][transition][property][fullscreen]"
)
{
    bool initially_transient = false;
    SECTION("Attach a suppressed dialog to the fullscreen owner") { initially_transient = false; }
    SECTION("Detach a visible dialog from the fullscreen owner") { initially_transient = true; }
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto owner = create_window(conn, 20, 30, 400, 300);
    REQUIRE(map_until_active(conn, owner));
    auto dialog = create_window(conn, 60, 70, 320, 240);
    set_window_type(conn, dialog, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    if (initially_transient)
        set_transient_for(conn, dialog, owner);
    REQUIRE(map_until_active(conn, dialog));
    request_state(conn, owner, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, owner, "_NET_WM_STATE_FULLSCREEN"));
    auto has_visibility = [&](bool visible)
    {
        auto rect = get_window_geometry(conn, dialog);
        return visible ? !is_hidden(conn, dialog) && rect && rect->width == 320 && rect->height == 240 && rect->x >= 0 && rect->y >= 0
                       : is_hidden(conn, dialog);
    };
    REQUIRE(wait_for_condition([&] { return has_visibility(initially_transient); }));

    if (initially_transient)
        set_property(conn, dialog, "WM_TRANSIENT_FOR", XCB_ATOM_WINDOW, { });
    else
        set_transient_for(conn, dialog, owner);
    observe_title_after_events(conn, dialog);
    REQUIRE(wait_for_condition([&] { return has_visibility(!initially_transient); }));
    REQUIRE(has_state(conn, owner, "_NET_WM_STATE_FULLSCREEN"));
}

TEST_CASE(
    "Integration: fullscreen descendants share visibility activation and stacking rules",
    "[integration][transition][fullscreen][ancestry]"
)
{
    auto env = TestEnvironment::create(kHiding);
    auto& conn = env.conn;
    // Keep pointer focus from affecting explicit activation assertions.
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 0, 0);
    xcb_flush(conn.get());
    auto owner = create_window(conn, 20, 30, 400, 300);
    REQUIRE(map_until_active(conn, owner));
    auto unrelated = create_window(conn, 60, 70, 320, 240);
    set_window_type(conn, unrelated, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    REQUIRE(map_until_active(conn, unrelated));
    ipc_ok("window focus " + std::to_string(owner));
    ipc_ok("window fullscreen");
    auto dialog = create_window(conn, 60, 70, 320, 240);
    set_transient_for(conn, dialog, owner);
    REQUIRE(map_until_active(conn, dialog));
    auto child = create_window(conn, 80, 90, 200, 150);
    set_transient_for(conn, child, dialog);
    REQUIRE(map_until_active(conn, child));
    REQUIRE(wait_for_x_input_focus(conn, child));
    REQUIRE_FALSE(is_hidden(conn, child));
    REQUIRE(is_hidden(conn, unrelated));
    REQUIRE(is_stacked_above(conn, child, dialog));
    REQUIRE(is_stacked_above(conn, dialog, owner));

    auto activate = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");
    ipc_ok("window focus " + std::to_string(owner));
    send_client_message(conn, child, activate, 2);
    REQUIRE(wait_for_active_window(conn, child));
    REQUIRE(wait_for_x_input_focus(conn, child));
    send_client_message(conn, unrelated, activate, 2);
    observe_title_after_events(conn, child);
    REQUIRE(wait_for_active_window(conn, child));
    REQUIRE(is_hidden(conn, unrelated));

    // Ancestry exempts suppression; it does not prevent dismissal. An
    // explicit activation must also recognize the ancestry before restoring.
    hide(conn, child);
    observe_title_after_events(conn, child);
    REQUIRE(is_hidden(conn, child));
    send_client_message(conn, child, activate, 2);
    REQUIRE(wait_for_active_window(conn, child));
    REQUIRE_FALSE(is_hidden(conn, child));

    // Changing an intermediate link updates the whole chain without changing
    // the child's hint, and focus repairs when that child becomes suppressed.
    xcb_delete_property(conn.get(), dialog, XCB_ATOM_WM_TRANSIENT_FOR);
    observe_title_after_events(conn, dialog);
    REQUIRE(is_hidden(conn, dialog));
    REQUIRE(is_hidden(conn, child));
    REQUIRE(wait_for_active_window(conn, owner));
    set_transient_for(conn, dialog, owner);
    observe_title_after_events(conn, dialog);
    REQUIRE_FALSE(is_hidden(conn, child));
    REQUIRE(is_stacked_above(conn, child, dialog));
    REQUIRE(is_stacked_above(conn, dialog, owner));

    destroy_window(conn, dialog);
    observe_title_after_events(conn, child);
    REQUIRE(is_hidden(conn, child));
}

TEST_CASE(
    "Integration: nested dialog families follow fullscreen claims across rule reloads",
    "[integration][transition][fullscreen][ancestry][rules][reload]"
)
{
    auto env = TestEnvironment::create(R"(
[[rules]]
match = { class = "FullscreenRoot" }
apply = { fullscreen = true }
)");
    auto& conn = env.conn;
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 0, 0);
    xcb_flush(conn.get());
    struct Family
    {
        xcb_window_t root, dialog, child;
    };
    auto create_family = [&]
    {
        Family family{ create_window(conn, 20, 30, 400, 300),
                       create_window(conn, 60, 70, 320, 240),
                       create_window(conn, 80, 90, 200, 150) };
        set_window_wm_class(conn, family.root, "test", "FullscreenRoot");
        set_transient_for(conn, family.dialog, family.root);
        set_transient_for(conn, family.child, family.dialog);
        for (auto window : { family.root, family.dialog, family.child }) REQUIRE(map_until_active(conn, window));
        return family;
    };
    auto first = create_family();
    auto second = create_family();
    ipc_ok("version");
    auto expect_families = [&](Family const& shown, Family const& hidden)
    {
        for (auto window : { shown.root, shown.dialog, shown.child })
            CHECK_FALSE(is_hidden(conn, window));
        for (auto window : { hidden.root, hidden.dialog, hidden.child })
            CHECK(is_hidden(conn, window));
        CHECK(is_stacked_above(conn, shown.child, shown.dialog));
        CHECK(is_stacked_above(conn, shown.dialog, shown.root));
    };
    auto fullscreen = "_NET_WM_STATE_FULLSCREEN";
    expect_families(second, first);

    // Explicit requests renew ownership; rule assignments must not. Choose the
    // older root so replay in registration order would expose a regression.
    request_state(conn, first.root, StateAction::add, fullscreen);
    observe_title_after_events(conn, first.child);
    expect_families(first, second);
    ipc_ok("config reload");
    expect_families(first, second);
    REQUIRE(has_state(conn, first.root, fullscreen));
    REQUIRE(has_state(conn, second.root, fullscreen));

    request_state(conn, second.root, StateAction::add, fullscreen);
    observe_title_after_events(conn, second.child);
    expect_families(second, first);
    send_client_message(conn, second.child, intern_atom(conn.get(), "_NET_ACTIVE_WINDOW"), 2);
    REQUIRE(wait_for_active_window(conn, second.child));
    REQUIRE(wait_for_x_input_focus(conn, second.child));
    // Leaving fullscreen restores the other owner's entire family and repairs
    // focus away from its newly suppressed competitor's descendant.
    request_state(conn, second.root, StateAction::remove, fullscreen);
    observe_title_after_events(conn, first.child);
    expect_families(first, second);
    REQUIRE(wait_for_active_window(conn, first.child));
    REQUIRE(wait_for_x_input_focus(conn, first.child));
}

TEST_CASE(
    "Integration: reclassifying a hidden tile derives its workspace geometry",
    "[integration][transition][geometry][property]"
)
{
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = env.conn;
    auto window = create_window(conn, 60, 70, 320, 240);
    set_window_desktop(conn, window, 1);
    map_window(conn, window);
    REQUIRE(wait_for_window_class(conn, window, "tiled"));
    observe_title_after_events(conn, window);
    REQUIRE(require_property_cardinal(conn.get(), window, intern_atom(conn.get(), "_NET_WM_DESKTOP")) == 1);
    REQUIRE(get_window_geometry(conn, window));
    REQUIRE(is_hidden(conn, window));

    SECTION("Window type changes to dialog")
    {
        set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    }
    SECTION("Window becomes transient") { set_transient_for(conn, window, conn.root()); }
    observe_title_after_events(conn, window);
    ipc_ok("workspace switch 1");
    REQUIRE(wait_for_condition(
        [&] { return get_window_geometry(conn, window)
                == lwm::Geometry{ 10, 10, static_cast<uint16_t>(conn.screen()->width_in_pixels - 24),
                                   static_cast<uint16_t>(conn.screen()->height_in_pixels - 24) }; }
    ));
}

TEST_CASE(
    "Integration: compound rules compose placement kind visibility and focus",
    "[integration][transition][rules][sequence]"
)
{
    auto env = TestEnvironment::create(R"(
[workspaces]
names = ["1", "2"]
[[rules]]
match = { title = 'hidden' }
apply = { floating = false, workspace = 1, sticky = false, fullscreen = true }
[[rules]]
match = { title = 'shown' }
apply = { floating = true, workspace = 0, sticky = true, fullscreen = false, geometry = { x = 60, y = 70, width = 310, height = 210 } }
)");
    auto& conn = env.conn;
    auto background = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, background));
    auto window = create_window(conn, 60, 70, 310, 210);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    set_window_title(conn, window, "shown");
    REQUIRE(map_until_active(conn, window));
    for (int iteration = 0; iteration < 12; ++iteration)
    {
        CAPTURE(iteration);
        for (bool hidden : { true, false })
        {
            set_window_title(conn, window, hidden ? "hidden" : "shown");
            REQUIRE(wait_for_condition(
                [&]
                {
                    auto reply = send_ipc_command("window list");
                    if (!reply || !reply->starts_with("ok "))
                        return false;
                    auto data = nlohmann::json::parse(reply->substr(3));
                    for (auto const& client : data.at("windows"))
                        if (client.at("id") == window)
                            return client.at("title") == (hidden ? "hidden" : "shown")
                                && client.at("workspace") == (hidden ? 1 : 0)
                                && client.at("kind") == (hidden ? "tiled" : "floating")
                                && client.at("fullscreen") == hidden && client.at("sticky") == !hidden;
                    return false;
                }
            ));
            REQUIRE(wait_for_condition(
                [&]
                {
                    auto rect = get_window_geometry(conn, window);
                    return rect && (hidden ? is_hidden(conn, window)
                        : !is_hidden(conn, window) && *rect == lwm::Geometry{ 60, 70, 310, 210 });
                }
            ));
            REQUIRE(wait_for_active_window(conn, background));
        }
        ipc_ok("window focus " + std::to_string(window));
        REQUIRE(wait_for_active_window(conn, window));
    }
}

TEST_CASE(
    "Integration: fullscreen and maximize preserve one normal rectangle",
    "[integration][transition][geometry][wm_state]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 60, 70, 310, 210);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    auto hints = [&](int x, int y, int width, int height)
    {
        xcb_size_hints_t value{ };
        value.flags = XCB_ICCCM_SIZE_HINT_US_POSITION | XCB_ICCCM_SIZE_HINT_US_SIZE;
        value.x = x;
        value.y = y;
        value.width = width;
        value.height = height;
        xcb_icccm_set_wm_normal_hints(conn.get(), window, &value);
        xcb_flush(conn.get());
    };
    hints(60, 70, 310, 210);
    REQUIRE(map_until_active(conn, window));
    auto horizontal = "_NET_WM_STATE_MAXIMIZED_HORZ";
    auto vertical = "_NET_WM_STATE_MAXIMIZED_VERT";
    auto fullscreen = "_NET_WM_STATE_FULLSCREEN";
    request_state(conn, window, StateAction::add, horizontal, vertical);
    REQUIRE(wait_for_condition(
        [&] { return has_state(conn, window, horizontal) && has_state(conn, window, vertical); }
    ));
    request_state(conn, window, StateAction::add, fullscreen, horizontal);
    REQUIRE(wait_for_condition(
        [&]
        {
            return has_state(conn, window, fullscreen) && !has_state(conn, window, horizontal)
                && !has_state(conn, window, vertical);
        }
    ));
    hints(140, 150, 420, 280);
    // Observe completion of the hints before the following request on the same X connection.
    request_state(conn, window, StateAction::remove, fullscreen);
    REQUIRE(wait_for_condition(
        [&] { return get_window_geometry(conn, window) == lwm::Geometry{ 140, 150, 420, 280 }; }
    ));
    request_state(conn, window, StateAction::add, horizontal);
    REQUIRE(wait_for_condition(
        [&]
        {
            auto rect = get_window_geometry(conn, window);
            return rect && rect->width == conn.screen()->width_in_pixels - 4 && rect->y == 150 && rect->height == 280;
        }
    ));
    request_state(conn, window, StateAction::remove, horizontal);
    REQUIRE(wait_for_condition(
        [&] { return get_window_geometry(conn, window) == lwm::Geometry{ 140, 150, 420, 280 }; }
    ));
}

TEST_CASE(
    "Integration: managed configure requests receive exactly one synthetic acknowledgement",
    "[integration][transition][configure]"
)
{
    bool changed = GENERATE(false, true);
    std::string_view mode = GENERATE("floating", "fullscreen", "hidden", "hidden_tiled");
    CAPTURE(changed, mode);
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = env.conn;
    auto window = create_window(conn, 60, 70, 310, 210);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn.get(), window, XCB_CW_EVENT_MASK, &mask);
    REQUIRE(map_until_active(conn, window));
    if (mode == "fullscreen")
    {
        request_state(conn, window, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
        REQUIRE(wait_for_state(conn, window, "_NET_WM_STATE_FULLSCREEN"));
    }
    auto rect = require_window_geometry(conn, window);
    bool hidden = mode == "hidden" || mode == "hidden_tiled";
    if (hidden)
    {
        ipc_ok("workspace switch 1");
        if (mode == "hidden_tiled")
            set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_NORMAL"));
    }
    observe_title_after_events(conn, window);
    REQUIRE(get_window_geometry(conn, window));
    drain_events(conn);
    uint32_t values[] = { static_cast<uint32_t>(rect.width + (changed ? 100 : 0)), rect.height };
    xcb_configure_window(conn.get(), window, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, values);
    observe_title_after_events(conn, window);
    REQUIRE(get_window_geometry(conn, window)); // Roundtrip also collects queued X events.
    auto expected = rect;
    if (mode == "hidden_tiled")
        expected = { 10, 10, static_cast<uint16_t>(conn.screen()->width_in_pixels - 24),
                     static_cast<uint16_t>(conn.screen()->height_in_pixels - 24) };
    else if (mode != "fullscreen")
        expected.width = values[0];
    // Only synthetic notifications acknowledge a request.
    auto acknowledgements = drain_events<xcb_configure_notify_event_t>(conn, XCB_CONFIGURE_NOTIFY);
    std::erase_if(acknowledgements, [](auto const& configure) { return !(configure.response_type & 0x80); });
    REQUIRE(acknowledgements.size() == 1);
    REQUIRE(acknowledgements[0].window == window);
    CHECK(acknowledgements[0].width == expected.width);
    CHECK(acknowledgements[0].x == expected.x);
    CHECK(acknowledgements[0].y == expected.y);
    CHECK(acknowledgements[0].height == expected.height);
    if (hidden)
        ipc_ok("workspace switch 0");
    REQUIRE(wait_for_condition([&] { return get_window_geometry(conn, window) == expected; }));
}

TEST_CASE("Integration: focusing a window on another workspace settles focus and visibility", "[integration][transition]")
{
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = env.conn;
    auto first = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, first));
    ipc_ok("workspace switch 1");
    auto second = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, second));
    Watcher watcher;
    REQUIRE(watcher.line());
    ipc_ok("window focus " + std::to_string(first));
    // One operation publishes one settled state: the switch and focus together.
    auto state = watcher.state();
    CHECK(state.at("workspaces").at("monitors").at(0).at("current_workspace") == 0);
    CHECK(state.at("windows").at("focused") == first);
    REQUIRE(wait_for_active_window(conn, first));
    REQUIRE(get_window_geometry(conn, first));
    REQUIRE(get_window_geometry(conn, second));
    CHECK_FALSE(is_hidden(conn, first));
    CHECK(is_hidden(conn, second));
    CHECK(ipc_json("window list").at("focused") == first);
    CHECK(watcher.quiet());
}

TEST_CASE("Integration: tiled resize motion stops at queued button release", "[integration][transition][drag]")
{
    auto env = TestEnvironment::create("[appearance]\npadding = 10\nborder_width = 1\n");
    auto& conn = env.conn;
    auto first = create_window(conn, 10, 10, 200, 200);
    auto second = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, first));
    REQUIRE(map_until_active(conn, second));
    auto left = require_window_geometry(conn, first);
    auto right = require_window_geometry(conn, second);
    xcb_window_t left_window = first;
    if (left.x > right.x)
    {
        std::swap(left, right);
        left_window = second;
    }
    int16_t start_x = (left.x + left.width + right.x) / 2;
    int16_t y = left.y + left.height / 2;
    auto pointer = [&](uint8_t type, int16_t x)
    {
        xcb_button_press_event_t event{ };
        event.response_type = type;
        event.detail = type == XCB_MOTION_NOTIFY ? 0 : 1;
        event.root = conn.root();
        event.event = conn.root();
        event.root_x = event.event_x = x;
        event.root_y = event.event_y = y;
        event.same_screen = 1;
        uint32_t mask = type == XCB_MOTION_NOTIFY ? XCB_EVENT_MASK_POINTER_MOTION
            : type == XCB_BUTTON_PRESS            ? XCB_EVENT_MASK_BUTTON_PRESS
                                                  : XCB_EVENT_MASK_BUTTON_RELEASE;
        xcb_send_event(conn.get(), 0, conn.root(), mask, reinterpret_cast<char*>(&event));
    };
    pointer(XCB_BUTTON_PRESS, start_x);
    pointer(XCB_MOTION_NOTIFY, start_x + 40);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition(
        [&]
        {
            auto current = get_window_geometry(conn, left_window);
            return current && current->width > left.width + 30;
        }
    ));
    for (int offset = 41; offset <= 80; ++offset) pointer(XCB_MOTION_NOTIFY, start_x + offset);
    pointer(XCB_BUTTON_RELEASE, start_x + 80);
    pointer(XCB_MOTION_NOTIFY, start_x + 250);
    // The unflushed pointer sequence and this marker reach the WM together, in order.
    observe_title_after_events(conn, first);
    auto current = require_window_geometry(conn, left_window);
    CHECK(std::abs(static_cast<int>(current.width) - left.width - 80) <= 2);
}

TEST_CASE(
    "Integration: withdrawal clears focused state and remapping uses normal registration",
    "[integration][transition][lifecycle]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto first = create_window(conn, 10, 10, 200, 200);
    auto second = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, first));
    REQUIRE(map_until_active(conn, second));
    REQUIRE(wait_for_state(conn, second, "_NET_WM_STATE_FOCUSED"));
    xcb_unmap_window(conn.get(), second);
    xcb_flush(conn.get());
    REQUIRE(wait_for_active_window(conn, first));
    REQUIRE(wait_for_state(conn, second, "_NET_WM_STATE_FOCUSED", false));
    REQUIRE(map_until_active(conn, second));
    REQUIRE(wait_for_state(conn, second, "_NET_WM_STATE_FOCUSED"));
    destroy_window(conn, second);
    REQUIRE(wait_for_active_window(conn, first));
}

TEST_CASE("Integration: state requests leave dock and desktop windows alone", "[integration][transition][geometry]")
{
    char const* type = nullptr;
    SECTION("dock") { type = "_NET_WM_WINDOW_TYPE_DOCK"; }
    SECTION("desktop") { type = "_NET_WM_WINDOW_TYPE_DESKTOP"; }
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 15, 25, 500, 40);
    set_window_type(conn, window, intern_atom(conn.get(), type));
    map_window(conn, window);
    REQUIRE(wait_for_condition([&] { return window_class(conn, window).has_value(); }));
    auto before = require_window_geometry(conn, window);
    auto marker = create_window(conn, 10, 10, 100, 100);
    REQUIRE(map_until_active(conn, marker));
    request_state(conn, window, StateAction::add, "_NET_WM_STATE_MAXIMIZED_HORZ");
    // A marker on the same connection proves the request was handled.
    observe_title_after_events(conn, marker);
    // Fixtures have no maximized presentation, so none is advertised.
    CHECK_FALSE(has_state(conn, window, "_NET_WM_STATE_MAXIMIZED_HORZ"));
    CHECK(get_window_geometry(conn, window) == before);
}

TEST_CASE(
    "Integration: restart does not resurrect clients withdrawn during handoff",
    "[integration][transition][adoption][restart][visibility]"
)
{
    auto snapshot_kind = GENERATE("valid", "malformed", "missing");
    CAPTURE(snapshot_kind);
    auto env = TestEnvironment::create(kHiding);
    auto& conn = env.conn;
    auto retained = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, retained));
    hide(conn, retained);
    REQUIRE(is_hidden(conn, retained));
    auto withdrawn = create_window(conn, 30, 30, 250, 200);
    REQUIRE(map_until_active(conn, withdrawn));

    PausedRestart restart(conn, env.wm);
    // The predecessor has restored even its hidden clients before releasing X.
    REQUIRE_FALSE(is_hidden(conn, retained));
    REQUIRE_FALSE(is_hidden(conn, withdrawn));
    auto snapshot = restart.snapshot();
    if (std::string_view(snapshot_kind) == "malformed")
        // Damage the current format, rather than testing an obsolete version.
        restart.replace_snapshot(std::string_view(snapshot).substr(0, snapshot.size() - 1));
    else if (std::string_view(snapshot_kind) == "missing")
        // An oversized outgoing snapshot is likewise not saved at all.
        restart.replace_snapshot(std::nullopt);
    xcb_unmap_window(conn.get(), withdrawn);
    REQUIRE_FALSE(is_mapped(conn, withdrawn));
    REQUIRE(get_wm_state(conn, withdrawn, intern_atom(conn.get(), "WM_STATE")) == XCB_ICCCM_WM_STATE_NORMAL);

    restart.resume();
    auto windows = ipc_json("window list").at("windows");
    REQUIRE(windows.size() == 1);
    CHECK(windows.at(0).at("id") == retained);
    CHECK_FALSE(is_mapped(conn, withdrawn));
    CHECK(is_hidden(conn, retained) == (std::string_view(snapshot_kind) == "valid"));
    // An actual subsequent MapRequest remains ordinary application admission.
    REQUIRE(map_until_active(conn, withdrawn));
    CHECK(ipc_json("window list").at("windows").size() == 2);
}

TEST_CASE(
    "Integration: restart adoption preserves restored non-active clients",
    "[integration][transition][adoption][restart]"
)
{
    auto env = TestEnvironment::create(kHiding);
    auto& conn = env.conn;
    auto first = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, first));
    hide(conn, first);
    auto clients = [&] { return ipc_json("window list"); };
    REQUIRE(wait_for_condition([&] { return clients().at("windows").size() == 1; }));
    CHECK(clients().at("windows").at(0).at("iconic") == true);
    ipc_ok("window focus " + std::to_string(first));
    REQUIRE(wait_for_active_window(conn, first));
    auto second = create_window(conn, 10, 10, 200, 200);
    REQUIRE(map_until_active(conn, second));
    restart_wm(conn);
    REQUIRE(wait_for_active_window(conn, second));
    auto snapshot = clients();
    REQUIRE(snapshot.at("windows").size() == 2);
    for (auto const& client : snapshot.at("windows")) CHECK(client.at("iconic") == false);
    CHECK_FALSE(is_hidden(conn, first));
}

TEST_CASE(
    "Integration: dock batches preserve adoption placement and refresh workareas",
    "[integration][transition][dock][adoption]"
)
{
    auto conn = connect_display();
    auto set_strut = [&](xcb_window_t window, char const* property, uint32_t top)
    {
        uint32_t values[12] = { 0, 0, top, 0 };
        bool partial = std::string_view(property) == "_NET_WM_STRUT_PARTIAL";
        set_property(conn, window, property, XCB_ATOM_CARDINAL, std::span(values).first(partial ? 12 : 4));
    };
    auto dock = [&](uint32_t top)
    {
        auto window = create_window(conn, 0, 0, 200, 20);
        set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DOCK"));
        set_strut(window, "_NET_WM_STRUT", top);
        map_window(conn, window);
        return window;
    };
    auto dialog = [&]
    {
        auto window = create_window(conn, 0, 0, 200, 100);
        set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
        map_window(conn, window);
        return window;
    };
    auto first_dock = dock(20);
    auto second_dock = dock(40);
    auto first = dialog();
    auto third_dock = dock(80);
    auto second = dialog();
    // A reply on this connection ensures all windows exist before the startup scan.
    REQUIRE(get_window_geometry(conn, second));
    auto wm = start_wm(conn, R"(
[appearance]
padding = 0
border_width = 0
[[rules]]
match = { type = "dialog" }
apply = { geometry = { } }
)");
    auto screen_height = conn.screen()->height_in_pixels;
    CHECK(require_window_geometry(conn, first).y == 80 + (screen_height - 80 - 100) / 2);
    CHECK(require_window_geometry(conn, second).y == 80 + (screen_height - 80 - 100) / 2);
    auto workarea_top = [&]
    {
        auto atom = intern_atom(conn.get(), "_NET_WORKAREA");
        auto workarea = read_property32(conn.get(), conn.root(), atom, XCB_ATOM_CARDINAL);
        return workarea && workarea->size() >= 4 ? (*workarea)[1] : UINT32_MAX;
    };
    REQUIRE(wait_for_condition([&] { return workarea_top() == 80; }));
    auto tiled = create_window(conn, 10, 10, 200, 100);
    REQUIRE(map_until_active(conn, tiled));
    auto check_area = [&](uint32_t top)
    {
        REQUIRE(wait_for_condition(
            [&]
            {
                auto rect = get_window_geometry(conn, tiled);
                return workarea_top() == top && rect && rect->y == top && rect->height == screen_height - top;
            }
        ));
    };
    check_area(80);
    set_strut(second_dock, "_NET_WM_STRUT_PARTIAL", 120);
    check_area(120);
    set_property(conn, second_dock, "_NET_WM_STRUT_PARTIAL", XCB_ATOM_CARDINAL, { });
    check_area(80);
    destroy_window(conn, third_dock);
    check_area(40);
    destroy_window(conn, second_dock);
    check_area(20);
    destroy_window(conn, first_dock);
    check_area(0);
}

TEST_CASE("Integration: application state requests do not replay rule placement", "[integration][transition][rules]")
{
    auto env = TestEnvironment::create(R"(
[[rules]]
match = { class = "Positioned" }
apply = { floating = true, layer = "below", geometry = { x = 60, y = 70, width = 300, height = 200 } }
)");
    auto& conn = env.conn;
    auto window = create_window(conn, 60, 70, 300, 200);
    set_window_wm_class(conn, window, "test", "Positioned");
    REQUIRE(map_until_active(conn, window));
    auto state = intern_atom(conn.get(), "_NET_WM_STATE");
    auto above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");
    auto below = intern_atom(conn.get(), "_NET_WM_STATE_BELOW");
    auto fullscreen = intern_atom(conn.get(), "_NET_WM_STATE_FULLSCREEN");
    send_client_message(
        conn,
        window,
        intern_atom(conn.get(), "_NET_MOVERESIZE_WINDOW"),
        (1u << 8) | (1u << 9),
        360,
        270,
        0,
        0
    );
    REQUIRE(wait_for_condition(
        [&] { return get_window_geometry(conn, window) == lwm::Geometry{ 360, 270, 300, 200 }; }
    ));
    send_client_message(conn, window, state, 1, above, above, 0, 0);
    observe_title_after_events(conn, window);
    CHECK(get_window_geometry(conn, window) == lwm::Geometry{ 360, 270, 300, 200 });
    CHECK(has_state(conn, window, above));
    CHECK_FALSE(has_state(conn, window, below));
    // A duplicate toggle is one operation; invalid actions are ignored.
    send_client_message(conn, window, state, 2, above, above, 0, 0);
    observe_title_after_events(conn, window);
    CHECK_FALSE(has_state(conn, window, above));
    send_client_message(conn, window, state, 99, below, 0, 0, 0);
    observe_title_after_events(conn, window);
    CHECK_FALSE(has_state(conn, window, below));
    send_client_message(conn, window, state, 1, below, 0, 0, 0);
    send_client_message(conn, window, state, 1, fullscreen, 0, 0, 0);
    observe_title_after_events(conn, window);
    CHECK(has_state(conn, window, fullscreen));
    send_client_message(conn, window, state, 0, fullscreen, 0, 0, 0);
    observe_title_after_events(conn, window);
    CHECK(has_state(conn, window, below));
    CHECK(get_window_geometry(conn, window) == lwm::Geometry{ 360, 270, 300, 200 });
    // Reload explicitly reapplies even unchanged placement actions.
    REQUIRE(send_ipc_command("config reload") == "ok");
    CHECK(get_window_geometry(conn, window) == lwm::Geometry{ 60, 70, 300, 200 });
}

TEST_CASE(
    "Integration: explicit preferences survive defaults modal fullscreen and restart",
    "[integration][transition][rules][restart]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 60, 70, 300, 200);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_UTILITY"));
    REQUIRE(map_until_active(conn, window));
    auto state = intern_atom(conn.get(), "_NET_WM_STATE");
    auto taskbar = intern_atom(conn.get(), "_NET_WM_STATE_SKIP_TASKBAR");
    auto below = intern_atom(conn.get(), "_NET_WM_STATE_BELOW");
    auto modal = intern_atom(conn.get(), "_NET_WM_STATE_MODAL");
    auto above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");
    send_client_message(conn, window, state, 0, taskbar, 0, 0, 0);
    send_client_message(conn, window, state, 1, below, modal, 0, 0);
    observe_title_after_events(conn, window);
    CHECK_FALSE(has_state(conn, window, taskbar));
    CHECK(has_state(conn, window, above));
    restart_wm(conn);
    send_client_message(conn, window, state, 0, modal, 0, 0, 0);
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_NORMAL"));
    observe_title_after_events(conn, window);
    CHECK_FALSE(has_state(conn, window, taskbar));
    CHECK(has_state(conn, window, below));
    CHECK_FALSE(has_state(conn, window, above));
}

TEST_CASE(
    "Integration: generated state requests converge to the declared preferences",
    "[integration][transition][sequence][restart]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 60, 70, 300, 200);
    REQUIRE(map_until_active(conn, window));
    auto state = intern_atom(conn.get(), "_NET_WM_STATE");
    auto taskbar = intern_atom(conn.get(), "_NET_WM_STATE_SKIP_TASKBAR");
    auto pager = intern_atom(conn.get(), "_NET_WM_STATE_SKIP_PAGER");
    auto modal = intern_atom(conn.get(), "_NET_WM_STATE_MODAL");
    auto above = intern_atom(conn.get(), "_NET_WM_STATE_ABOVE");
    auto below = intern_atom(conn.get(), "_NET_WM_STATE_BELOW");
    auto fullscreen = intern_atom(conn.get(), "_NET_WM_STATE_FULLSCREEN");
    uint32_t seed = 0x14537;
    if (auto* value = std::getenv("LWM_TEST_SEQUENCE_SEED"))
        seed = static_cast<uint32_t>(std::stoul(value));
    size_t steps = 160;
    if (auto* value = std::getenv("LWM_TEST_SEQUENCE_STEPS"))
        steps = std::stoul(value);
    REQUIRE(steps > 0);
    CAPTURE(seed, steps);
    // Unlike xorshift, the standard generator also explores with seed zero.
    std::mt19937 random(seed);
    bool skip_taskbar = false, skip_pager = false, is_modal = false, is_fullscreen = false;
    int layer = 0;
    // Establish explicit false choices before varying classification defaults.
    send_client_message(conn, window, state, 0, taskbar, pager, 0, 0);
    send_client_message(conn, window, state, 0, above, below, 0, 0);
    std::string trace;
    for (size_t step = 0; step < steps; ++step)
    {
        auto before_instance = wm_instance(conn);
        REQUIRE(before_instance);
        auto op = random() % 9;
        bool enable = (random() & 1) != 0;
        trace += std::to_string(op) + ":" + std::to_string(enable) + " ";
        INFO("Replay operations: " << trace);
        CAPTURE(step);
        if (op < 6)
        {
            auto atom = std::array{ taskbar, pager, modal, above, below, fullscreen }[op];
            send_client_message(conn, window, state, enable ? 1 : 0, atom, atom, 0, 0);
            if (op == 0)
                skip_taskbar = enable;
            if (op == 1)
                skip_pager = enable;
            if (op == 2)
                is_modal = enable;
            if (op == 3)
            {
                if (enable)
                    layer = 1;
                else if (layer == 1)
                    layer = 0;
            }
            if (op == 4)
            {
                if (enable)
                    layer = -1;
                else if (layer == -1)
                    layer = 0;
            }
            if (op == 5)
                is_fullscreen = enable;
        }
        else if (op == 6)
        {
            set_window_type(
                conn,
                window,
                intern_atom(conn.get(), enable ? "_NET_WM_WINDOW_TYPE_UTILITY" : "_NET_WM_WINDOW_TYPE_NORMAL")
            );
        }
        else if (op == 7)
        {
            restart_wm(conn);
        }
        else
        {
            send_client_message(conn, window, state, 42, fullscreen, modal, 0, 0);
        }
        observe_title_after_events(conn, window);
        if (op != 7)
            CHECK(wm_instance(conn) == before_instance);
        CHECK(has_state(conn, window, taskbar) == skip_taskbar);
        CHECK(has_state(conn, window, pager) == skip_pager);
        CHECK(has_state(conn, window, modal) == is_modal);
        CHECK(has_state(conn, window, fullscreen) == is_fullscreen);
        CHECK(has_state(conn, window, above) == (!is_fullscreen && (is_modal || layer == 1)));
        CHECK(has_state(conn, window, below) == (!is_fullscreen && !is_modal && layer == -1));
    }
}

TEST_CASE(
    "Integration: repeated fullscreen request selects its existing fullscreen client",
    "[integration][transition][fullscreen]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto first = create_window(conn, 10, 10, 200, 150), second = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, first));
    REQUIRE(map_until_active(conn, second));
    for (auto owner : { first, second, first })
    {
        request_state(conn, owner, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
        observe_title_after_events(conn, owner);
        REQUIRE(get_window_geometry(conn, owner == first ? second : first));
        CHECK(require_window_geometry(conn, owner).x == 0);
        CHECK_FALSE(is_hidden(conn, owner));
        CHECK(is_hidden(conn, owner == first ? second : first));
    }
}

TEST_CASE(
    "Integration: floating a hidden tile ignores obsolete X-requested geometry",
    "[integration][transition][geometry]"
)
{
    auto env = TestEnvironment::create(R"(
[workspaces]
names = ["1", "2"]
[[rules]]
match = { class = "Parked" }
apply = { workspace = 1 }
)");
    auto& conn = env.conn;
    // A client may request a position saved from a monitor that no longer exists.
    auto window = create_window(conn, -5000, 10, 300, 200);
    set_window_wm_class(conn, window, "parked", "Parked");
    map_window(conn, window);
    REQUIRE(wait_for_window_class(conn, window, "tiled"));
    // No publication has arranged its workspace; conversion must derive its slot.
    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_UTILITY"));
    observe_title_after_events(conn, window);
    REQUIRE(window_class(conn, window) == "floating");
    send_client_message(conn, conn.root(), intern_atom(conn.get(), "_NET_CURRENT_DESKTOP"), 1);
    observe_title_after_events(conn, window);
    auto rect = require_window_geometry(conn, window);
    CHECK_FALSE(is_hidden(conn, window));
    CHECK(rect.x >= 0);
    CHECK(rect.x + rect.width <= conn.screen()->width_in_pixels);
    CHECK(rect.y >= 0);
}

TEST_CASE(
    "Integration: fullscreen rule assignments preserve claims across reload metadata and restart",
    "[integration][transition][fullscreen][rules][reload][restart]"
)
{
    auto replay = GENERATE("reload", "metadata", "restart then reload");
    bool hidden = GENERATE(false, true);
    CAPTURE(replay, hidden);
    auto env = TestEnvironment::create(R"(
[workspaces]
names = ["1", "2"]
[[rules]]
match = { class = "FullscreenChanged" }
apply = { fullscreen = true, skip_pager = true }
[[rules]]
match = { class = "Fullscreen.*" }
apply = { fullscreen = true }
[[rules]]
match = { class = "NotFullscreen" }
apply = { fullscreen = false }
)");
    auto& conn = env.conn;
    auto fullscreen = "_NET_WM_STATE_FULLSCREEN";
    auto first = create_window(conn, 10, 10, 320, 240);
    auto second = create_window(conn, 20, 20, 320, 240);
    for (auto window : { first, second })
    {
        set_window_wm_class(conn, window, "test", "FullscreenOriginal");
        REQUIRE(map_until_active(conn, window));
        REQUIRE(has_state(conn, window, fullscreen));
    }
    auto expect_owner = [&](xcb_window_t owner, xcb_window_t suppressed)
    {
        auto rectangle = require_window_geometry(conn, owner);
        CHECK(rectangle.x == 0);
        CHECK(rectangle.width == conn.screen()->width_in_pixels);
        CHECK(is_hidden(conn, suppressed));
        CHECK_FALSE(is_hidden(conn, owner));
        CHECK(has_state(conn, owner, fullscreen));
        CHECK(get_window_property_window(conn.get(), conn.root(), intern_atom(conn.get(), "_NET_ACTIVE_WINDOW")) == owner);
    };
    // Registration order disagrees with claim order. Both clients already have
    // fullscreen enabled; this explicit request gives the older one priority.
    request_state(conn, first, StateAction::add, fullscreen, fullscreen);
    observe_title_after_events(conn, first);
    expect_owner(first, second);
    if (hidden)
        ipc_ok("workspace switch 1");

    if (std::string_view(replay) == "metadata")
    {
        // Changing an unrelated rule field replays the entire rule bundle.
        set_window_wm_class(conn, second, "test", "FullscreenChanged");
        observe_title_after_events(conn, first);
        CHECK(has_state(conn, second, intern_atom(conn.get(), "_NET_WM_STATE_SKIP_PAGER")));
    }
    else
    {
        if (std::string_view(replay) == "restart then reload")
            restart_wm(conn);
        ipc_ok("config reload");
    }
    if (hidden)
        ipc_ok("workspace switch 0");
    expect_owner(first, second);
    CHECK(has_state(conn, second, fullscreen));

    // A real setting transition still creates a new claim when re-enabled.
    set_window_wm_class(conn, second, "test", "NotFullscreen");
    observe_title_after_events(conn, first);
    CHECK_FALSE(has_state(conn, second, fullscreen));
    expect_owner(first, second);
    set_window_wm_class(conn, second, "test", "FullscreenOriginal");
    observe_title_after_events(conn, first);
    expect_owner(second, first);
}

TEST_CASE(
    "Integration: restart preserves fullscreen claims across workspace visibility",
    "[integration][restart][fullscreen]"
)
{
    bool hidden = GENERATE(false, true);
    bool failed_exec = GENERATE(false, true);
    CAPTURE(hidden, failed_exec);
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = env.conn;
    auto first = create_window(conn, 10, 10, 320, 240);
    auto second = create_window(conn, 20, 20, 320, 240);
    REQUIRE(map_until_active(conn, first));
    REQUIRE(map_until_active(conn, second));
    auto fullscreen = "_NET_WM_STATE_FULLSCREEN";
    // The older window claims last: creation/adoption order cannot substitute
    // for the actual ownership history.
    request_state(conn, second, StateAction::add, fullscreen);
    request_state(conn, first, StateAction::add, fullscreen);
    observe_title_after_events(conn, first);
    auto expect_owner = [&](xcb_window_t owner, xcb_window_t suppressed)
    {
        auto shown = require_window_geometry(conn, owner);
        REQUIRE(get_window_geometry(conn, suppressed));
        CHECK(shown.x == 0);
        CHECK(shown.width == conn.screen()->width_in_pixels);
        CHECK(is_hidden(conn, suppressed));
        CHECK_FALSE(is_hidden(conn, owner));
        CHECK(has_state(conn, owner, fullscreen));
        CHECK(has_state(conn, suppressed, fullscreen));
    };
    expect_owner(first, second);
    if (hidden)
        ipc_ok("workspace switch 1");
    restart_wm(conn, failed_exec ? "exec /definitely/missing/lwm-restart" : "restart");
    ipc_ok("workspace switch 0");
    expect_owner(first, second);
    // New claims must outrank every restored claim, then withdrawing one must
    // reveal the remaining candidate rather than relying on a saved winner.
    request_state(conn, second, StateAction::add, fullscreen);
    observe_title_after_events(conn, first);
    expect_owner(second, first);
    request_state(conn, second, StateAction::remove, fullscreen);
    observe_title_after_events(conn, first);
    CHECK(require_window_geometry(conn, first).x == 0);
}

TEST_CASE(
    "Integration: geometry rules do not veto subsequent application requests",
    "[integration][transition][geometry][rules][geometry-authority][restart]"
)
{
    auto trigger = GENERATE("admission", "reload", "metadata", "restart");
    bool center = GENERATE(false, true);
    CAPTURE(trigger, center);
    std::string config = R"(
[[rules]]
match = { class = "GeometryRule" }
apply = { floating = true, geometry = { )";
    config += center ? "width = 240, height = 160 } }\n" : "x = 100, y = 100, width = 240, height = 160 } }\n";
    auto env = TestEnvironment::create(config);
    auto& conn = env.conn;
    auto window = create_window(conn, 20, 20, 180, 120);
    set_window_wm_class(
        conn,
        window,
        "geometry",
        std::string_view(trigger) == "metadata" ? "BeforeRule" : "GeometryRule"
    );
    REQUIRE(map_until_active(conn, window));
    if (std::string_view(trigger) == "metadata")
        set_window_wm_class(conn, window, "geometry", "GeometryRule");
    else if (std::string_view(trigger) == "reload")
        ipc_ok("config reload");
    else if (std::string_view(trigger) == "restart")
        restart_wm(conn);
    REQUIRE(wait_for_window_geometry(conn, window, center ? 518 : 100, center ? 278 : 100, 240, 160));

    // The very first request after each rule application must take effect.
    uint32_t values[] = { 400, 300, 320, 200 };
    xcb_configure_window(
        conn.get(),
        window,
        XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
        values
    );
    xcb_flush(conn.get());
    REQUIRE(wait_for_window_geometry(conn, window, 400, 300, 320, 200));

    // Metadata that leaves the matched actions unchanged cannot replay placement.
    observe_title_after_events(conn, window);
    REQUIRE(wait_for_window_geometry(conn, window, 400, 300, 320, 200));
    send_client_message(
        conn,
        window,
        intern_atom(conn.get(), "_NET_MOVERESIZE_WINDOW"),
        (1 << 8) | (1 << 9) | (1 << 10) | (1 << 11),
        200,
        150,
        280,
        180
    );
    REQUIRE(wait_for_window_geometry(conn, window, 200, 150, 280, 180));
}

TEST_CASE(
    "Integration: hiding a floating application never changes its size or position",
    "[integration][transition][geometry][visibility][fullscreen]"
)
{
    auto reason = GENERATE("workspace", "scratchpad", "fullscreen", "initial-fullscreen");
    CAPTURE(reason);
    auto env = TestEnvironment::create(R"(
[workspaces]
names = ['one', 'two']
[[rules]]
match = { class = '^stc$' }
apply = { floating = true, geometry = { width = 640, height = 480 } }
)" + kHiding);
    auto& conn = env.conn;
    auto floating = create_window(conn, 40, 50, 310, 210);
    set_window_wm_class(conn, floating, "stc", "stc");
    uint32_t interest = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn.get(), floating, XCB_CW_EVENT_MASK, &interest);
    REQUIRE(map_until_active(conn, floating));
    // Preserve a user-chosen position as well as the rule's initial size.
    uint32_t position[] = { 123, 87 };
    xcb_configure_window(conn.get(), floating, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, position);
    REQUIRE(wait_for_window_geometry(conn, floating, 123, 87, 640, 480));
    auto normal = require_window_geometry(conn, floating);
    auto border = get_window_border_width(conn, floating);
    if (std::string_view(reason) == "scratchpad")
    {
        // Joining shows it at the scratchpad's size once; only hiding is under test.
        hide(conn, floating);
        ipc_ok("window focus " + std::to_string(floating));
        observe_title_after_events(conn, floating);
        REQUIRE(require_window_geometry(conn, floating) == normal);
    }
    drain_events(conn);
    auto fullscreen = intern_atom(conn.get(), "_NET_WM_STATE_FULLSCREEN");
    xcb_window_t peer = XCB_NONE;
    if (std::string_view(reason).find("fullscreen") != std::string_view::npos)
    {
        peer = create_window(conn, 20, 30, 400, 300);
        if (std::string_view(reason) == "initial-fullscreen")
            set_atoms(conn, peer, "_NET_WM_STATE", { &fullscreen, 1 });
        REQUIRE(map_until_active(conn, peer));
        if (std::string_view(reason) == "fullscreen")
            request_state(conn, peer, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
        REQUIRE(wait_for_state(conn, peer, "_NET_WM_STATE_FULLSCREEN"));
    }
    else if (std::string_view(reason) == "workspace")
        ipc_ok("workspace switch 1");
    else
        hide(conn, floating);
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, floating); }));
    observe_title_after_events(conn, floating);
    auto hidden = require_window_geometry(conn, floating);
    CHECK(hidden == lwm::Geometry{ INT16_MAX, normal.y, normal.width, normal.height });
    CHECK(get_window_border_width(conn, floating) == border);
    REQUIRE(ipc_json("window list").at("windows").at(0).at("kind") == "floating");
    if (peer != XCB_NONE)
        request_state(conn, peer, StateAction::remove, "_NET_WM_STATE_FULLSCREEN");
    else if (std::string_view(reason) == "workspace")
        ipc_ok("workspace switch 0");
    else
        ipc_ok("window focus " + std::to_string(floating));
    REQUIRE(wait_for_condition([&] { return !is_hidden(conn, floating); }));
    observe_title_after_events(conn, floating);
    CHECK(require_window_geometry(conn, floating) == normal);
    CHECK(get_window_border_width(conn, floating) == border);
    // A toolkit must never receive a temporary resize it could answer with a
    // minimum-size request or copy into WM_NORMAL_HINTS. Only the server reports
    // the position left of the root.
    for (auto const& configure : drain_events<xcb_configure_notify_event_t>(conn, XCB_CONFIGURE_NOTIFY))
        if (configure.window == floating)
        {
            bool synthetic = configure.response_type & 0x80;
            CHECK((configure.x == normal.x || (!synthetic && configure.x == hidden.x)));
            CHECK(configure.y == normal.y);
            CHECK(configure.width == normal.width);
            CHECK(configure.height == normal.height);
        }
}

TEST_CASE(
    "Integration: rapid workspace switches preserve ownership while synthetic withdrawal releases it",
    "[integration][transition][visibility]"
)
{
    auto env = TestEnvironment::create("[workspaces]\nnames = ['one', 'two']\n");
    auto& conn = env.conn;
    auto window = create_window(conn, 40, 50, 310, 210);
    REQUIRE(map_until_active(conn, window));
    auto desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    for (int i = 0; i < 32; ++i)
        send_client_message(conn, conn.root(), desktop, i % 2 == 0 ? 1 : 0);
    observe_title_after_events(conn, window);
    CHECK_FALSE(is_hidden(conn, window));
    REQUIRE(ipc_json("window list").at("windows").at(0).at("id") == window);
    ipc_ok("workspace switch 1");
    REQUIRE(is_hidden(conn, window));
    send_withdrawal(conn, window);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition([&] { return ipc_json("window list").at("windows").empty(); }));
}

TEST_CASE("Integration: a snapshot left for another program is not adopted later", "[integration][restart][scratchpad]")
{
    auto conn = connect_display();
    xcb_window_t window = XCB_NONE;
    {
        auto first = start_wm(conn, kHiding);
        window = create_window(conn, 10, 10, 200, 150);
        REQUIRE(map_until_active(conn, window));
        hide(conn, window);
        REQUIRE(wait_for_condition([&] { return is_hidden(conn, window); }));
        // The program exec'd in LWM's place ignores the handoff and exits.
        REQUIRE(send_ipc_command("exec /bin/true"));
        REQUIRE(first.wait_for_exit(std::chrono::seconds(3)));
    }
    auto second = start_wm(conn, kHiding);
    CHECK_FALSE(is_hidden(conn, window));
    CHECK_FALSE(get_window_property_string(conn.get(), conn.root(), intern_atom(conn.get(), "_LWM_RESTART")));
}
