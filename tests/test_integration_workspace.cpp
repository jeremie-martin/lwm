#include "restart_handoff.hpp"
#include "lwm/core/restart.hpp"
#include <X11/Xlib.h>
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>
#include <unistd.h>
#include <vector>

using namespace lwm::test;

namespace {

using JsonValue = nlohmann::json;

JsonValue const* json_member(JsonValue const& value, std::string_view name)
{
    if (!value.is_object())
        return nullptr;
    auto it = value.find(std::string(name));
    return it == value.end() ? nullptr : &*it;
}

bool has_json_fields(
    JsonValue const& value,
    std::initializer_list<std::pair<std::string_view, JsonValue::value_t>> fields
)
{
    for (auto const& [name, type] : fields)
    {
        auto const* member = json_member(value, name);
        if (!member || member->type() != type)
            return false;
    }
    return true;
}

bool has_object_array_fields(
    JsonValue const& value,
    std::string_view array_name,
    std::initializer_list<std::pair<std::string_view, JsonValue::value_t>> fields
)
{
    auto const* array = json_member(value, array_name);
    if (!array || !array->is_array() || array->empty())
        return false;
    for (auto const& item : *array)
    {
        if (!has_json_fields(item, fields))
            return false;
    }
    return true;
}

bool has_typed_array(JsonValue const& value, std::string_view array_name, JsonValue::value_t item_type)
{
    auto const* array = json_member(value, array_name);
    if (!array || !array->is_array() || array->empty())
        return false;
    return std::all_of(
        array->begin(),
        array->end(),
        [item_type](JsonValue const& item) { return item.type() == item_type; }
    );
}

bool workspace_list_has_documented_shape(JsonValue const& value)
{
    if (!has_json_fields(
            value,
            {
                { "focused_monitor", JsonValue::value_t::number_unsigned },
                {        "monitors",           JsonValue::value_t::array }
    }
        ))
        return false;
    auto const* monitors = json_member(value, "monitors");
    if (!monitors || monitors->empty())
        return false;
    for (auto const& monitor : *monitors)
    {
        if (!has_json_fields(
                monitor,
                {
                    {             "index", JsonValue::value_t::number_unsigned },
                    {              "name",          JsonValue::value_t::string },
                    { "current_workspace", JsonValue::value_t::number_unsigned },
                    {        "workspaces",           JsonValue::value_t::array },
        }
            )
            || !has_object_array_fields(
                monitor,
                "workspaces",
                {
                    { "index", JsonValue::value_t::number_unsigned },
                    { "name", JsonValue::value_t::string },
                    { "current", JsonValue::value_t::boolean },
                    { "layout", JsonValue::value_t::string },
                }
            ))
        {
            return false;
        }
    }
    return true;
}

bool window_list_has_documented_shape(JsonValue const& value)
{
    return has_json_fields(
               value,
               {
                   { "focused", JsonValue::value_t::number_unsigned },
                   { "windows",           JsonValue::value_t::array }
    }
           )
        && has_object_array_fields(
               value,
               "windows",
               {
                   { "id", JsonValue::value_t::number_unsigned },
                   { "monitor", JsonValue::value_t::number_unsigned },
                   { "workspace", JsonValue::value_t::number_unsigned },
                   { "kind", JsonValue::value_t::string },
                   { "class", JsonValue::value_t::string },
                   { "instance", JsonValue::value_t::string },
                   { "title", JsonValue::value_t::string },
                   { "focused", JsonValue::value_t::boolean },
                   { "fullscreen", JsonValue::value_t::boolean },
                   { "urgent", JsonValue::value_t::boolean },
                   { "sticky", JsonValue::value_t::boolean },
                   { "iconic", JsonValue::value_t::boolean },
               }
        );
}

bool scratchpad_list_has_documented_shape(JsonValue const& value)
{
    return has_json_fields(
               value,
               {
                   { "named", JsonValue::value_t::array },
                   {  "pool", JsonValue::value_t::array }
    }
           )
        && has_object_array_fields(
               value,
               "named",
               {
                   { "name", JsonValue::value_t::string },
                   { "window", JsonValue::value_t::number_unsigned },
                   { "pending", JsonValue::value_t::boolean },
               }
        )
        && has_typed_array(value, "pool", JsonValue::value_t::number_unsigned);
}

} // namespace

TEST_CASE("Integration: windows persist across workspace switches", "[integration][workspace]")
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");
    xcb_atom_t net_number_of_desktops = intern_atom(conn.get(), "_NET_NUMBER_OF_DESKTOPS");

    REQUIRE(require_property_cardinal(conn.get(), conn.root(), net_number_of_desktops) == 2);
    REQUIRE(require_property_cardinal(conn.get(), conn.root(), net_current_desktop) == 0);

    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));
    REQUIRE(require_property_cardinal(conn.get(), w1, net_wm_desktop) == 0);

    send_client_message(conn, conn.root(), net_current_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 1));
    REQUIRE(require_property_cardinal(conn.get(), w1, net_wm_desktop) == 0);

    send_client_message(conn, conn.root(), net_current_desktop, 0);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 0));
    REQUIRE(wait_for_active_window(conn, w1));
}

TEST_CASE(
    "Integration: fullscreen window maintains state across workspace switch",
    "[integration][workspace][fullscreen]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");

    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));
    request_state(conn, w1, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_FULLSCREEN"));

    send_client_message(conn, conn.root(), net_current_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 1));
    send_client_message(conn, conn.root(), net_current_desktop, 0);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 0));

    REQUIRE(wait_for_active_window(conn, w1));
    REQUIRE(has_state(conn, w1, "_NET_WM_STATE_FULLSCREEN"));

    request_state(conn, w1, StateAction::remove, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, w1, "_NET_WM_STATE_FULLSCREEN", false));
}

// =============================================================================
// Desktop move: moving the focused window to a hidden workspace via
// _NET_WM_DESKTOP should transfer focus to a remaining window.
// =============================================================================
TEST_CASE(
    "Integration: moving focused window to hidden workspace preserves normal WM_STATE",
    "[integration][workspace][focus][visibility]"
)
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;

    xcb_atom_t net_current_desktop = intern_atom(conn.get(), "_NET_CURRENT_DESKTOP");
    xcb_atom_t net_wm_desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");
    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");
    xcb_atom_t net_client_list = intern_atom(conn.get(), "_NET_CLIENT_LIST");
    xcb_atom_t wm_state = intern_atom(conn.get(), "WM_STATE");

    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));

    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);
    uint32_t event_mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn.get(), w2, XCB_CW_EVENT_MASK, &event_mask);
    xcb_flush(conn.get());
    REQUIRE(map_until_active(conn, w2));
    REQUIRE(wait_for_x_input_focus(conn, w2));
    // UnmapNotify shares MapNotify's layout up to the window field.
    auto visibility_changed = [&]
    {
        return std::ranges::any_of(
            drain_events<xcb_map_notify_event_t>(conn),
            [&](auto const& event)
            {
                auto type = event.response_type & 0x7f;
                return (type == XCB_MAP_NOTIFY || type == XCB_UNMAP_NOTIFY) && event.window == w2;
            }
        );
    };
    visibility_changed();

    auto client_list_before = get_window_property_windows(conn.get(), conn.root(), net_client_list);
    REQUIRE(std::ranges::contains(client_list_before, w1));
    REQUIRE(std::ranges::contains(client_list_before, w2));
    REQUIRE(get_wm_state(conn, w2, wm_state) == XCB_ICCCM_WM_STATE_NORMAL);

    // Move w2 to desktop 1 while desktop 0 remains current.
    send_client_message(conn, w2, net_wm_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), w2, net_wm_desktop, 1));
    REQUIRE(wait_for_condition(
        [&]()
        {
            auto current = get_window_property_cardinal(conn.get(), conn.root(), net_current_desktop);
            return current && *current == 0 && is_hidden(conn, w2);
        }
    ));
    REQUIRE(wait_for_condition(
        [&]()
        {
            auto active = get_window_property_window(conn.get(), conn.root(), net_active_window);
            return is_hidden(conn, w2) && get_wm_state(conn, w2, wm_state) == XCB_ICCCM_WM_STATE_NORMAL
                && !has_state(conn, w2, "_NET_WM_STATE_HIDDEN")
                && get_window_property_windows(conn.get(), conn.root(), net_client_list) == client_list_before
                && active == w1 && get_input_focus(conn) == w1;
        }
    ));
    CHECK_FALSE(visibility_changed());

    send_client_message(conn, conn.root(), net_current_desktop, 1);
    REQUIRE(wait_for_property_cardinal(conn.get(), conn.root(), net_current_desktop, 1));
    REQUIRE(wait_for_condition([&]() { return !is_hidden(conn, w2); }));
    REQUIRE(wait_for_condition(
        [&]()
        {
            auto active = get_window_property_window(conn.get(), conn.root(), net_active_window);
            return !is_hidden(conn, w2) && get_wm_state(conn, w2, wm_state) == XCB_ICCCM_WM_STATE_NORMAL
                && !has_state(conn, w2, "_NET_WM_STATE_HIDDEN")
                && get_window_property_windows(conn.get(), conn.root(), net_client_list) == client_list_before
                && active == w2 && get_input_focus(conn) == w2;
        }
    ));
    CHECK_FALSE(visibility_changed());
}

// =============================================================================
// Monocle layout: every tiled window should occupy the same content rect after
// `lwmctl layout set monocle`. Stacking decides which is visible on top.
// =============================================================================
TEST_CASE("Integration: monocle layout assigns identical geometries", "[integration][layout][monocle]")
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));

    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);
    REQUIRE(map_until_active(conn, w2));

    xcb_window_t w3 = create_window(conn, 70, 70, 200, 150);
    REQUIRE(map_until_active(conn, w3));

    auto g1 = require_window_geometry(conn, w1);
    auto g2 = require_window_geometry(conn, w2);
    auto g3 = require_window_geometry(conn, w3);
    REQUIRE_FALSE((g1 == g2 && g2 == g3));

    ipc_ok("layout set monocle");
    bool ok = wait_for_condition(
        [&]()
        {
            auto a = get_window_geometry(conn, w1);
            auto b = get_window_geometry(conn, w2);
            auto c = get_window_geometry(conn, w3);
            return a && b && c && *a == *b && *b == *c;
        }
    );
    REQUIRE(ok);
    ipc_ok("layout set master-stack");
}

TEST_CASE("Integration: JSON list IPC replies match the documented schema", "[integration][ipc][json]")
{
    auto test_env = TestEnvironment::create(R"(
[workspaces]
names = ["1", "2"]

[[scratchpads]]
name = "terminal"
spawn = ["/bin/true"]
match = { class = "ScratchpadClass" }
)");
    auto& conn = test_env.conn;
    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));

    ipc_ok("scratchpad stash");
    REQUIRE(workspace_list_has_documented_shape(ipc_json("workspace list")));
    REQUIRE(window_list_has_documented_shape(ipc_json("window list")));
    REQUIRE(scratchpad_list_has_documented_shape(ipc_json("scratchpad list")));
}

TEST_CASE("Integration: managed windows publish zero frame extents", "[integration][ewmh][frame_extents]")
{
    auto test_env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = test_env.conn;
    xcb_atom_t frame_extents = intern_atom(conn.get(), "_NET_FRAME_EXTENTS");

    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));
    auto extents = [&] { return read_property32(conn.get(), window, frame_extents, XCB_ATOM_CARDINAL); };
    REQUIRE(wait_for_condition([&]() { return extents().has_value(); }));
    CHECK(*extents() == std::vector<uint32_t>{ 0, 0, 0, 0 });
}

TEST_CASE("Integration: monocle swap focuses adjacent tiled window", "[integration][layout][monocle][swap]")
{
    auto test_env = TestEnvironment::create(R"(
[workspaces]
names = ["1", "2"]

[binds]
"super+j" = "window swap next"
)");
    auto& conn = test_env.conn;
    xcb_window_t w1 = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, w1));
    xcb_window_t w2 = create_window(conn, 40, 40, 200, 150);
    REQUIRE(map_until_active(conn, w2));
    xcb_window_t w3 = create_window(conn, 70, 70, 200, 150);
    REQUIRE(map_until_active(conn, w3));

    xcb_atom_t dialog = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG");
    xcb_window_t floating = create_window(conn, 100, 100, 180, 120);
    set_window_type(conn, floating, dialog);
    REQUIRE(map_until_active(conn, floating));

    ipc_ok("layout set monocle");
    ipc_ok("window focus " + std::to_string(w1));
    REQUIRE(wait_for_active_window(conn, w1));

    REQUIRE(send_key_chord(conn, XStringToKeysym("Super_L"), XStringToKeysym("j")));
    REQUIRE(wait_for_active_window(conn, w2));
}

TEST_CASE("Integration: workspace, fullscreen, scratchpad and restart transitions compose", "[integration][sequence][restart]")
{
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = env.conn;
    xcb_window_t a = create_window(conn, 20, 20, 200, 200);
    xcb_window_t b = create_window(conn, 40, 40, 200, 200);
    REQUIRE(map_until_active(conn, a));
    REQUIRE(map_until_active(conn, b));
    auto desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");
    auto visible = [&](xcb_window_t w)
    {
        return !is_hidden(conn, w);
    };
    for (int iteration = 0; iteration < 3; ++iteration)
    {
        CAPTURE(iteration);
        ipc_ok("window focus " + std::to_string(b));
        request_state(conn, b, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
        REQUIRE(wait_for_condition([&] { return visible(b) && !visible(a); }));
        // Moving the owner away restores the old workspace; activating it again
        // resolves destination visibility before committing focus.
        send_client_message(conn, b, desktop, 1);
        REQUIRE(wait_for_condition([&] { return visible(a) && !visible(b); }));
        REQUIRE(wait_for_active_window(conn, a));
        ipc_ok("window focus " + std::to_string(b));
        REQUIRE(wait_for_active_window(conn, b));
        REQUIRE(wait_for_condition([&] { return visible(b) && !visible(a); }));
        request_state(conn, b, StateAction::remove, "_NET_WM_STATE_FULLSCREEN");
        // Wait for the state request before issuing a command on another connection.
        REQUIRE(wait_for_condition(
            [&]
            {
                auto geometry = get_window_geometry(conn, b);
                return geometry && geometry->x > 0;
            }
        ));
        ipc_ok(iteration == 0 ? "scratchpad stash" : "scratchpad cycle");
        REQUIRE(wait_for_condition([&] { return !visible(b); }));
        ipc_ok("workspace switch 0");
        REQUIRE(wait_for_active_window(conn, a));
        ipc_ok("scratchpad cycle");
        REQUIRE(wait_for_active_window(conn, b));
        REQUIRE(wait_for_condition([&] { return visible(a) && visible(b); }));
        restart_wm(conn);
        REQUIRE(wait_for_active_window(conn, b));
        REQUIRE(wait_for_condition([&] { return visible(a) && visible(b); }));
    }
    destroy_window(conn, b);
    REQUIRE(wait_for_active_window(conn, a));
    destroy_window(conn, a);
    REQUIRE(wait_for_active_window(conn, XCB_NONE));
}

TEST_CASE("Integration: invalid ratio commands cannot poison layout state", "[integration][layout][ipc]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 20, 20, 200, 200);
    REQUIRE(map_until_active(conn, window));
    auto geometry = require_window_geometry(conn, window);
    for (std::string action : { "set", "adjust" })
        for (std::string value : { "nan", "inf", "-inf", "0.5junk", "1e9999" })
        {
            CAPTURE(action, value);
            auto response = send_ipc_command("ratio " + action + " " + value);
            REQUIRE(response);
            CHECK(response->starts_with("error "));
        }
    CHECK(send_ipc_command("version").value_or("").starts_with("ok "));
    CHECK(get_window_geometry(conn, window) == geometry);
}

TEST_CASE("Integration: restart consumes its handoff and rejects damaged snapshots", "[integration][restart][malformed][layout][monocle]")
{
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = env.conn;
    ipc_ok("workspace switch 1");
    auto first = create_window(conn, 10, 10, 200, 150);
    auto second = create_window(conn, 40, 40, 200, 150);
    for (auto window : { first, second }) REQUIRE(map_until_active(conn, window));
    ipc_ok("layout set monocle");
    REQUIRE(require_window_geometry(conn, first) == require_window_geometry(conn, second));
    PausedRestart restart(conn, env.wm);
    auto snapshot = restart.snapshot();
    auto graph = JsonValue::parse(snapshot);
    bool intact = false;
    SECTION("Intact handoff preserves layout") { intact = true; }
    SECTION("Incompatible format")
    {
        graph["format"] = lwm::restart::format + 1;
        snapshot = graph.dump();
    }
    SECTION("Current format with a truncated record") { snapshot.pop_back(); }
    SECTION("Current format with trailing data") { snapshot += "{}"; }
    SECTION("Current format with conflicting scratchpad ownership")
    {
        graph["named_scratchpads"] = JsonValue::array({ { { "name", "saved" }, { "window", first } } });
        graph["pool"] = JsonValue::array({ first });
        snapshot = graph.dump();
    }
    restart.replace_snapshot(snapshot);
    restart.resume();
    CHECK_FALSE(get_window_property_string(conn.get(), conn.root(), intern_atom(conn.get(), "_LWM_RESTART")));
    auto workspaces = ipc_json("workspace list");
    CHECK(
        workspaces.at("monitors").at(0).at("workspaces").at(1).at("layout")
        == (intact ? "monocle" : "master-stack")
    );
    // A rejected handoff still adopts both clients on their EWMH desktop and
    // arranges them afresh; it must neither lose them nor apply partial state.
    ipc_ok("workspace switch 1");
    auto desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");
    for (auto window : { first, second })
    {
        CHECK(require_property_cardinal(conn.get(), window, desktop) == 1);
        CHECK(get_window_border_width(conn, window) == 2);
        CHECK_FALSE(is_hidden(conn, window));
    }
    CHECK((require_window_geometry(conn, first) == require_window_geometry(conn, second)) == intact);
}

TEST_CASE("Integration: restart places unrecorded windows on the restored workspace", "[integration][restart]")
{
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\", \"3\"]\n");
    auto& conn = env.conn;
    ipc_ok("workspace switch 2");
    // A viewable window the old WM never managed, like one mapped during the exec gap.
    auto window = create_window(conn, 10, 10, 200, 150);
    uint32_t override_redirect = 1;
    xcb_change_window_attributes(conn.get(), window, XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
    map_window(conn, window);
    override_redirect = 0;
    xcb_change_window_attributes(conn.get(), window, XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
    xcb_flush(conn.get());
    restart_wm(conn);
    REQUIRE(wait_for_condition(
        [&]
        {
            auto reply = send_ipc_command("window list");
            return reply && reply->find("\"id\":" + std::to_string(window) + ",\"monitor\":0,\"workspace\":2")
                != std::string::npos;
        }
    ));
    CHECK_FALSE(is_hidden(conn, window));
}

TEST_CASE("Integration: restart preserves the selected workspace and previous-workspace key binding", "[integration][restart][workspace][keybind]")
{
    auto env = TestEnvironment::create(R"(
[workspaces]
names = ["1", "2", "3", "4"]
[binds]
"super+Tab" = "workspace toggle"
"super+r" = "restart"
)");
    auto& conn = env.conn;
    bool populated = false;
    SECTION("Empty workspaces") { }
    SECTION("Workspaces with clients") { populated = true; }
    std::vector<xcb_window_t> windows;
    for (size_t workspace : { 1, 2 })
    {
        ipc_ok("workspace switch " + std::to_string(workspace));
        if (populated)
        {
            auto window = create_window(conn, 20, 20, 200, 150);
            windows.push_back(window);
            REQUIRE(map_until_active(conn, window));
        }
    }
    auto current = [&] { return ipc_json("workspace list").at("monitors").at(0).at("current_workspace"); };
    for (int iteration = 0; iteration < 2; ++iteration)
    {
        CAPTURE(iteration, populated);
        auto instance = wm_instance(conn);
        REQUIRE(instance);
        REQUIRE(send_key_chord(conn, XStringToKeysym("Super_L"), XStringToKeysym("r")));
        REQUIRE(wait_for_wm_restart(conn, *instance));
        CHECK(current() == 2);
        if (populated)
            CHECK(wait_for_active_window(conn, windows[1]));
        REQUIRE(send_key_chord(conn, XStringToKeysym("Super_L"), XStringToKeysym("Tab")));
        REQUIRE(wait_for_condition([&] { return current() == 1; }));
        if (populated)
            CHECK(wait_for_active_window(conn, windows[0]));
        ipc_ok("workspace toggle");
        CHECK(current() == 2);
    }
}

TEST_CASE("Integration: startup replaces client lists left by a previous manager", "[integration][ewmh]")
{
    auto conn = connect_display();
    xcb_window_t stale = 0x1234567;
    for (auto name : { "_NET_CLIENT_LIST", "_NET_CLIENT_LIST_STACKING" })
        set_property(conn, conn.root(), name, XCB_ATOM_WINDOW, { &stale, 1 });
    auto wm = start_wm(conn);
    for (auto name : { "_NET_CLIENT_LIST", "_NET_CLIENT_LIST_STACKING" })
    {
        CAPTURE(name);
        auto list = read_property32(conn.get(), conn.root(), intern_atom(conn.get(), name), XCB_ATOM_WINDOW);
        CHECK((!list || list->empty()));
    }
}

TEST_CASE("Integration: fresh adoption ignores a previous manager's hidden state", "[integration][ewmh][adoption]")
{
    auto conn = connect_display();
    auto window = create_window(conn, 10, 10, 200, 150);
    auto hidden = intern_atom(conn.get(), "_NET_WM_STATE_HIDDEN");
    set_atoms(conn, window, "_NET_WM_STATE", { &hidden, 1 });
    map_window(conn, window);
    REQUIRE(get_window_geometry(conn, window)); // Mapping precedes startup.
    auto wm = start_wm(conn, "[workspaces]\nnames = ['1']\n");
    REQUIRE(wait_for_active_window(conn, window));
    CHECK_FALSE(is_hidden(conn, window));
    CHECK_FALSE(has_state(conn, window, hidden));
    CHECK(get_wm_state(conn, window, intern_atom(conn.get(), "WM_STATE")) == XCB_ICCCM_WM_STATE_NORMAL);
}

TEST_CASE(
    "Integration: hiding large clients preserves normal geometry across restart and withdrawal",
    "[integration][ewmh][restart][visibility]"
)
{
    auto env =
        TestEnvironment::create("[workspaces]\nnames = ['one', 'two']\n[[rules]]\napply = { floating = true }\n");
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 65535, 150);
    REQUIRE(map_until_active(conn, window));
    auto normal = require_window_geometry(conn, window);
    auto border = get_window_border_width(conn, window);
    REQUIRE(normal.width > 20000);
    SECTION("Workspace visibility") { ipc_ok("workspace switch 1"); }
    SECTION("Scratchpad visibility") { ipc_ok("scratchpad stash"); }
    REQUIRE(is_hidden(conn, window));
    auto attributes =
        lwm::reply(xcb_get_window_attributes_reply(conn.get(), xcb_get_window_attributes(conn.get(), window), nullptr));
    REQUIRE(attributes);
    CHECK(attributes->map_state == XCB_MAP_STATE_VIEWABLE);
    restart_wm(conn);
    REQUIRE(is_hidden(conn, window));
    ipc_ok("window focus " + std::to_string(window));
    CHECK_FALSE(is_hidden(conn, window));
    CHECK(require_window_geometry(conn, window) == normal);
    CHECK(get_window_border_width(conn, window) == border);
    // ICCCM synthetic withdrawal alone withdraws a hidden client.
    ipc_ok("scratchpad stash");
    // A recalled pool member is already pooled; cycle hides its active target.
    if (!is_hidden(conn, window))
        ipc_ok("scratchpad cycle");
    REQUIRE(is_hidden(conn, window));
    send_withdrawal(conn, window);
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition([&] { return ipc_json("window list").at("windows").empty(); }));
    CHECK(require_window_geometry(conn, window) == normal);
    CHECK(get_window_border_width(conn, window) == border);
    REQUIRE(map_until_active(conn, window));
    CHECK_FALSE(is_hidden(conn, window));
    CHECK(require_window_geometry(conn, window) == normal);
    CHECK(get_window_border_width(conn, window) == border);
}

TEST_CASE(
    "Integration: malformed hidden ownership recovers full geometry on fresh adoption",
    "[integration][restart][malformed][visibility]"
)
{
    auto env = TestEnvironment::create("[workspaces]\nnames = ['one']\n[[rules]]\napply = { floating = true }\n");
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 65535, 150);
    REQUIRE(map_until_active(conn, window));
    auto normal = require_window_geometry(conn, window);
    ipc_ok("scratchpad stash");
    REQUIRE(is_hidden(conn, window));
    PausedRestart restart(conn, env.wm);
    CHECK_FALSE(is_hidden(conn, window));
    CHECK(require_window_geometry(conn, window) == normal);
    auto graph = JsonValue::parse(restart.snapshot());
    REQUIRE(graph.at("clients").at(0).at("iconic") == true);
    graph["pool"] = JsonValue::array();
    restart.replace_snapshot(graph.dump());
    restart.resume();
    REQUIRE(wait_for_active_window(conn, window));
    CHECK_FALSE(is_hidden(conn, window));
    CHECK(require_window_geometry(conn, window) == normal);
    CHECK_FALSE(ipc_json("window list").at("windows").at(0).at("iconic").get<bool>());
}

TEST_CASE("Integration: transferring WM ownership restores hidden client geometry", "[integration][visibility][ownership]")
{
    auto env = TestEnvironment::create("[workspaces]\nnames = ['one']\n[[rules]]\napply = { floating = true }\n");
    auto& conn = env.conn;
    auto window = create_window(conn, 20, 30, 400, 300);
    REQUIRE(map_until_active(conn, window));
    auto normal = require_window_geometry(conn, window);
    auto border = get_window_border_width(conn, window);
    ipc_ok("scratchpad stash");
    REQUIRE(is_hidden(conn, window));
    auto successor = create_window(conn, 0, 0, 1, 1);
    xcb_set_selection_owner(conn.get(), successor, intern_atom(conn.get(), "WM_S0"), XCB_CURRENT_TIME);
    xcb_flush(conn.get());
    auto status = env.wm.wait_for_exit(kTimeout);
    REQUIRE(status);
    REQUIRE(WIFEXITED(*status));
    CHECK(WEXITSTATUS(*status) == 0);
    CHECK_FALSE(is_hidden(conn, window));
    CHECK(require_window_geometry(conn, window) == normal);
    CHECK(get_window_border_width(conn, window) == border);
}

TEST_CASE("Integration: crash recovery shows clients the predecessor hid", "[integration][adoption][visibility]")
{
    std::string config = "[workspaces]\nnames = ['one', 'two']\n[[rules]]\napply = { floating = true }\n";
    auto env = TestEnvironment::create(config);
    auto& conn = env.conn;
    auto window = create_window(conn, 100, 90, 320, 220);
    REQUIRE(map_until_active(conn, window));
    auto normal = require_window_geometry(conn, window);
    auto border = get_window_border_width(conn, window);
    SECTION("NormalState client on an inactive workspace") { ipc_ok("workspace switch 1"); }
    SECTION("IconicState scratchpad client") { ipc_ok("scratchpad stash"); }
    REQUIRE(is_hidden(conn, window));
    REQUIRE(kill(env.wm.pid(), SIGKILL) == 0);
    auto status = env.wm.wait_for_exit(kTimeout);
    REQUIRE(status);
    REQUIRE(WIFSIGNALED(*status));
    CHECK(WTERMSIG(*status) == SIGKILL);
    // No cooperative handoff ran: the client is still mapped right of the root, and
    // fresh adoption places it back on a monitor at its own size.
    REQUIRE(is_hidden(conn, window));
    REQUIRE(wait_for_condition([&] { return wm_owner(conn) == XCB_NONE; }));
    auto successor = start_wm(conn, config);
    REQUIRE(wait_for_active_window(conn, window));
    CHECK_FALSE(is_hidden(conn, window));
    CHECK(require_window_geometry(conn, window).width == normal.width);
    CHECK(require_window_geometry(conn, window).height == normal.height);
    CHECK(get_window_border_width(conn, window) == border);
    CHECK(get_wm_state(conn, window, intern_atom(conn.get(), "WM_STATE")) == XCB_ICCCM_WM_STATE_NORMAL);
}

TEST_CASE("Integration: synthetic destruction and reparenting leave a client managed", "[integration][workspace]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));
    // Any client can send these to the root; only the server's own notifications count.
    alignas(4) char event[32]{ };
    SECTION("DestroyNotify")
    {
        *reinterpret_cast<xcb_destroy_notify_event_t*>(event) = {
            .response_type = XCB_DESTROY_NOTIFY, .event = conn.root(), .window = window };
    }
    SECTION("ReparentNotify")
    {
        *reinterpret_cast<xcb_reparent_notify_event_t*>(event) = {
            .response_type = XCB_REPARENT_NOTIFY, .event = conn.root(), .window = window,
            .parent = create_window(conn, 0, 0, 1, 1) };
    }
    xcb_send_event(conn.get(), 0, conn.root(),
        XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT, event);
    // After this round trip, the IPC request reaches LWM behind the forged notification.
    (void)get_input_focus(conn);
    CHECK(ipc_json("window list").at("windows").size() == 1);
}

TEST_CASE("Integration: a window reparented before LWM maps it leaves management", "[integration][workspace]")
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;
    xcb_atom_t net_client_list = intern_atom(conn.get(), "_NET_CLIENT_LIST");
    auto marker = create_window(conn, 300, 300, 100, 100);
    REQUIRE(map_until_active(conn, marker));
    // An override-redirect host, like a tray, is not managed itself.
    xcb_window_t host = xcb_generate_id(conn.get());
    uint32_t override_redirect = 1;
    xcb_create_window(conn.get(), XCB_COPY_FROM_PARENT, host, conn.root(), 0, 0, 50, 50, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    // One read carries the map request and the reparenting, which sends no UnmapNotify.
    xcb_map_window(conn.get(), window);
    xcb_reparent_window(conn.get(), window, host, 0, 0);
    xcb_flush(conn.get());
    // A marker on the same connection proves both events were handled.
    observe_title_after_events(conn, marker);
    CHECK_FALSE(std::ranges::contains(get_window_property_windows(conn.get(), conn.root(), net_client_list), window));
}

TEST_CASE("Integration: window requests queued behind a restart reach the successor", "[integration][restart][adoption]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto* c = conn.get();
    auto withdrawn = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, withdrawn));
    stash(withdrawn);
    REQUIRE(is_hidden(conn, withdrawn));
    auto previous = wm_instance(conn);
    REQUIRE(previous);

    // One read carries the restart request, a hidden client's ICCCM withdrawal and a
    // new window's map request; the predecessor must honor both window requests.
    auto command = intern_atom(c, "_LWM_COMMAND");
    auto requester = create_window(conn, 0, 0, 1, 1);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, requester, command, intern_atom(c, "UTF8_STRING"), 8, 7, "restart");
    auto fresh = create_window(conn, 20, 20, 200, 150);
    lwm::send_message(c, wm_owner(conn), command, XCB_EVENT_MASK_NO_EVENT, { .data32 = { requester } });
    send_withdrawal(conn, withdrawn);
    xcb_map_window(c, fresh);
    xcb_flush(c);

    REQUIRE(wait_for_wm_restart(conn, *previous));
    REQUIRE(wait_for_active_window(conn, fresh));
    CHECK_FALSE(is_hidden(conn, fresh));
    CHECK_FALSE(is_mapped(conn, withdrawn));
    CHECK(get_wm_state(conn, withdrawn, intern_atom(c, "WM_STATE")) == XCB_ICCCM_WM_STATE_WITHDRAWN);
    auto windows = ipc_json("window list").at("windows");
    CHECK(std::ranges::none_of(windows, [&](auto const& window) { return window.at("id") == withdrawn; }));
}

TEST_CASE("Integration: a withdrawal before LWM maps a window undoes LWM mapping it", "[integration][visibility]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto* c = conn.get();
    auto window = create_window(conn, 10, 10, 200, 150);
    // One read carries the map request and the ICCCM withdrawal of the still
    // unmapped window, which only the synthetic notification reports.
    xcb_map_window(c, window);
    xcb_unmap_window(c, window);
    send_withdrawal(conn, window);
    xcb_flush(c);
    REQUIRE(wait_for_condition(
        [&] { return get_wm_state(conn, window, intern_atom(c, "WM_STATE")) == XCB_ICCCM_WM_STATE_WITHDRAWN; }
    ));
    CHECK_FALSE(is_mapped(conn, window));
    CHECK(ipc_json("window list").at("windows").empty());
    // The application can map it again.
    REQUIRE(map_until_active(conn, window));
    CHECK_FALSE(is_hidden(conn, window));
}

TEST_CASE("Integration: a popup withdrawn before LWM maps it stays unmapped", "[integration][visibility]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto* c = conn.get();
    auto marker = create_window(conn, 300, 300, 100, 100);
    REQUIRE(map_until_active(conn, marker));
    auto popup = create_window(conn, 10, 10, 200, 150);
    set_window_type(conn, popup, intern_atom(c, "_NET_WM_WINDOW_TYPE_POPUP_MENU"));
    // One read carries the map request and the withdrawal of the still unmapped popup.
    xcb_map_window(c, popup);
    xcb_unmap_window(c, popup);
    send_withdrawal(conn, popup);
    xcb_flush(c);
    observe_title_after_events(conn, marker);
    CHECK_FALSE(is_mapped(conn, popup));
}

TEST_CASE("Integration: LWM keeps no event selection on a window it no longer manages", "[integration][visibility]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto* c = conn.get();
    auto marker = create_window(conn, 300, 300, 100, 100);
    REQUIRE(map_until_active(conn, marker));
    auto others = [&](xcb_window_t window)
    {
        auto attributes = lwm::reply(xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, window), nullptr));
        REQUIRE(attributes);
        return attributes->all_event_masks & ~attributes->your_event_mask;
    };
    auto window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));
    REQUIRE(others(window) != 0);
    xcb_unmap_window(c, window);
    xcb_flush(c);
    REQUIRE(wait_for_condition(
        [&] { return get_wm_state(conn, window, intern_atom(c, "WM_STATE")) == XCB_ICCCM_WM_STATE_WITHDRAWN; }
    ));
    CHECK(others(window) == 0);

    auto popup = create_window(conn, 10, 10, 200, 150);
    set_window_type(conn, popup, intern_atom(c, "_NET_WM_WINDOW_TYPE_POPUP_MENU"));
    map_window(conn, popup);
    observe_title_after_events(conn, marker);
    REQUIRE(is_mapped(conn, popup));
    CHECK(others(popup) == 0);
}

TEST_CASE("Integration: reparenting a hidden client keeps the position its new parent gives", "[integration][visibility]")
{
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = env.conn;
    auto* c = conn.get();
    auto window = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, window));
    ipc_ok("workspace switch 1");
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, window); }));
    auto host = create_window(conn, 0, 0, 400, 300);
    uint32_t override_redirect = 1;
    xcb_change_window_attributes(c, host, XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
    xcb_map_window(c, host);
    xcb_reparent_window(c, window, host, 5, 7);
    xcb_flush(c);
    REQUIRE(wait_for_condition([&] { return ipc_json("window list").at("windows").empty(); }));
    auto geometry = require_window_geometry(conn, window);
    CHECK(geometry.x == 5);
    CHECK(geometry.y == 7);
}
