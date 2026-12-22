#include "restart_handoff.hpp"
#include <X11/Xlib.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <optional>
#include <xcb/xtest.h>

using namespace lwm::test;

namespace {

std::string scratchpad_match_config()
{
    return R"(
[workspaces]
names = ["1"]

[[scratchpads]]
name = "terminal"
spawn = ["/bin/true"]
match = { class = "ScratchpadClass", instance = "scratchpad-instance" }
size = { width = 0.8, height = 0.6 }
)";
}

std::string title_scratchpad_match_config()
{
    return R"(
[workspaces]
names = ["1"]

[[scratchpads]]
name = "terminal"
spawn = ["/bin/true"]
match = { class = "ScratchpadClass", title = "dropdown" }
size = { width = 0.8, height = 0.6 }
)";
}

} // namespace

TEST_CASE(
    "Integration: named scratchpads match WM_CLASS class and instance in the documented order",
    "[integration][scratchpad]"
)
{
    auto test_env = TestEnvironment::create(scratchpad_match_config());
    auto& conn = test_env.conn;

    xcb_window_t window = create_window(conn, 10, 10, 240, 160);
    set_window_wm_class(conn, window, "scratchpad-instance", "ScratchpadClass");
    map_window(conn, window);

    REQUIRE(wait_for_condition([&]() { return is_hidden(conn, window); }));
}

TEST_CASE(
    "Integration: named scratchpads can finish a pending launch after a late title update",
    "[integration][scratchpad]"
)
{
    auto test_env = TestEnvironment::create(title_scratchpad_match_config());
    auto& conn = test_env.conn;
    REQUIRE(send_ipc_command("scratchpad toggle terminal") == "ok");

    xcb_window_t window = create_window(conn, 10, 10, 240, 160);
    set_window_wm_class(conn, window, "scratchpad-instance", "ScratchpadClass");
    map_window(conn, window);

    REQUIRE(wait_for_active_window(conn, window));

    set_window_title(conn, window, "dropdown");
    bool shown = wait_for_window_geometry(conn, window, 128, 144, 1020, 428);
    INFO(test_env.wm.diagnostics());
    INFO(send_ipc_command("window list").value_or("no window reply"));
    INFO(send_ipc_command("scratchpad list").value_or("no scratchpad reply"));
    REQUIRE(shown);
}

TEST_CASE(
    "Integration: scratchpad regains focus on pointer enter after keyboard focus change",
    "[integration][scratchpad]"
)
{
    auto test_env = TestEnvironment::create(scratchpad_match_config());
    auto& conn = test_env.conn;

    // Create a tiled window as background
    xcb_window_t tiled = create_window(conn, 10, 10, 400, 300);
    set_window_wm_class(conn, tiled, "tiled-inst", "TiledClass");
    REQUIRE(map_until_active(conn, tiled));

    // Trigger scratchpad toggle → pending launch
    REQUIRE(send_ipc_command("scratchpad toggle terminal") == "ok");

    // Create scratchpad window that selects ButtonPress (like Iced/winit apps).
    // ButtonPress is exclusive in X11 — if the WM also selects it, the WM's
    // ChangeWindowAttributes fails atomically with BadAccess, dropping all
    // event selections including ENTER_WINDOW and breaking focus-follows-mouse.
    xcb_window_t sp = create_window(conn, 10, 10, 240, 160);
    set_window_wm_class(conn, sp, "scratchpad-instance", "ScratchpadClass");
    uint32_t app_mask = XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(conn.get(), sp, XCB_CW_EVENT_MASK, &app_mask);
    REQUIRE(map_until_active(conn, sp));
    auto sp_geom = require_window_geometry(conn, sp);
    REQUIRE_FALSE(is_hidden(conn, sp));

    // Use _NET_ACTIVE_WINDOW to focus the tiled window (simulating keyboard focus change)
    xcb_atom_t net_active_window = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");
    send_client_message(conn, tiled, net_active_window, 2, XCB_CURRENT_TIME, 0);
    REQUIRE(wait_for_active_window(conn, tiled));

    // Scratchpad should still be on-screen (not hidden)
    REQUIRE_FALSE(is_hidden(conn, sp));

    // Warp to root (away), then to scratchpad center — should trigger EnterNotify and refocus
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, 0, 0);
    observe_title_after_events(conn, tiled);

    int16_t sp_cx = static_cast<int16_t>(sp_geom.x + sp_geom.width / 2);
    int16_t sp_cy = static_cast<int16_t>(sp_geom.y + sp_geom.height / 2);
    xcb_warp_pointer(conn.get(), XCB_NONE, conn.root(), 0, 0, 0, 0, sp_cx, sp_cy);
    xcb_flush(conn.get());
    REQUIRE(wait_for_active_window(conn, sp));
}

TEST_CASE(
    "Integration: a named scratchpad keeps its kind, geometry and visibility across restart",
    "[integration][scratchpad][restart]"
)
{
    auto test_env = TestEnvironment::create(scratchpad_match_config());
    auto& conn = test_env.conn;

    xcb_window_t tiled = create_window(conn, 10, 10, 400, 300);
    set_window_wm_class(conn, tiled, "tiled-inst", "TiledClass");
    REQUIRE(map_until_active(conn, tiled));

    REQUIRE(send_ipc_command("scratchpad toggle terminal") == "ok");
    xcb_window_t sp = create_window(conn, 10, 10, 240, 160);
    set_window_wm_class(conn, sp, "scratchpad-instance", "ScratchpadClass");
    REQUIRE(map_until_active(conn, sp));

    // The WM centered the floating scratchpad; restart keeps that placement.
    auto geom_before = require_window_geometry(conn, sp);
    REQUIRE_FALSE(is_hidden(conn, sp));
    restart_wm(conn);
    REQUIRE(wait_for_active_window(conn, sp));
    REQUIRE(require_window_geometry(conn, sp) == geom_before);
    REQUIRE(window_class(conn, sp) == "floating");

    // A hidden scratchpad stays hidden, with focus left on the tile.
    REQUIRE(send_ipc_command("scratchpad toggle terminal") == "ok");
    REQUIRE(wait_for_condition([&]() { return is_hidden(conn, sp); }));
    REQUIRE(wait_for_active_window(conn, tiled));
    restart_wm(conn);
    REQUIRE(wait_for_condition([&]() { return is_hidden(conn, sp); }));
    REQUIRE(wait_for_active_window(conn, tiled));
}

TEST_CASE("Integration: tiled scratchpad pool preserves prior floating geometry", "[integration][scratchpad][floating]")
{
    auto test_env = TestEnvironment::create(scratchpad_match_config() + "[mousebinds]\n\"super+2\" = \"window float\"\n");
    auto& conn = test_env.conn;
    require_xtest(conn);

    xcb_atom_t net_moveresize_window = intern_atom(conn.get(), "_NET_MOVERESIZE_WINDOW");

    xcb_window_t window = create_window(conn, 10, 10, 300, 220);
    set_window_wm_class(conn, window, "pool-prior", "PoolWindow");
    REQUIRE(map_until_active(conn, window));

    auto toggle_float_at_window_center = [&]()
    {
        auto geometry = require_window_geometry(conn, window);
        int16_t center_x = static_cast<int16_t>(geometry.x + geometry.width / 2);
        int16_t center_y = static_cast<int16_t>(geometry.y + geometry.height / 2);
        return send_mouse_chord(conn, XStringToKeysym("Super_L"), XCB_BUTTON_INDEX_2, center_x, center_y);
    };

    REQUIRE(toggle_float_at_window_center());

    lwm::Geometry saved_float{ 123, 87, 345, 234 };
    constexpr uint32_t move_resize_flags = (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11);
    send_client_message(
        conn,
        window,
        net_moveresize_window,
        move_resize_flags,
        static_cast<uint32_t>(saved_float.x),
        static_cast<uint32_t>(saved_float.y),
        saved_float.width,
        saved_float.height
    );
    REQUIRE(wait_for_window_geometry(conn, window, saved_float.x, saved_float.y, saved_float.width, saved_float.height)
    );

    REQUIRE(toggle_float_at_window_center());
    REQUIRE(wait_for_condition(
        [&]()
        {
            auto geometry = get_window_geometry(conn, window);
            return geometry.has_value() && *geometry != saved_float;
        }
    ));

    REQUIRE(send_ipc_command("scratchpad stash") == "ok");
    REQUIRE(wait_for_condition([&]() { return is_hidden(conn, window); }));

    REQUIRE(send_ipc_command("scratchpad cycle") == "ok");
    REQUIRE(wait_for_active_window(conn, window));
    REQUIRE(wait_for_condition([&]() { return !is_hidden(conn, window); }));

    REQUIRE(toggle_float_at_window_center());
    lwm::Geometry final_geometry{};
    bool restored_saved_geometry = wait_for_condition(
        [&]()
        {
            auto geometry = get_window_geometry(conn, window);
            if (!geometry)
                return false;
            final_geometry = *geometry;
            return *geometry == saved_float;
        }
    );
    INFO(
        "restored floating geometry was " << final_geometry.x << "," << final_geometry.y << " " << final_geometry.width
                                          << "x" << final_geometry.height
    );
    REQUIRE(restored_saved_geometry);
}

TEST_CASE("Integration: scratchpad launch failure remains retryable", "[integration][scratchpad][launch]")
{
    auto env = TestEnvironment::create(R"(
[[scratchpads]]
name = "broken"
spawn = ["/definitely/missing/lwm-test-program"]
match = { class = "LaunchTest" }
)");
    for (int i = 0; i < 2; ++i)
    {
        REQUIRE(send_ipc_command("scratchpad toggle broken") == "error launch failed");
        CHECK(ipc_json("scratchpad list")["named"][0]["pending"] == false);
    }
}

TEST_CASE("Integration: a held key launches once and a late window is still summoned", "[integration][scratchpad][launch]")
{
    auto env = TestEnvironment::create(R"(
[[scratchpads]]
name = "late"
spawn = ["sh", "-c", 'printf "launch\n" >> "$XDG_RUNTIME_DIR/launches"']
match = { class = "LaunchTest" }
)");
    auto launches = std::filesystem::path(env.wm.runtime_dir()) / "launches";
    for (int i = 0; i < 5; ++i) ipc_ok("scratchpad toggle late");
    // Toggles return after spawning. Wait for any child to finish before counting.
    auto children = std::filesystem::path("/proc") / std::to_string(env.wm.pid()) / "task"
        / std::to_string(env.wm.pid()) / "children";
    REQUIRE(wait_for_condition([&] { return read_text_file(children).empty(); }));
    CHECK(read_text_file(launches) == "launch\n");
    CHECK(ipc_json("scratchpad list")["named"][0]["pending"] == true);
    auto window = create_window(env.conn, 10, 10, 240, 160);
    set_window_wm_class(env.conn, window, "launch", "LaunchTest");
    REQUIRE(map_until_active(env.conn, window));
    CHECK(ipc_json("scratchpad list")["named"][0]["window"] == window);
}

TEST_CASE("Integration: a scratchpad and its dialog show over a fullscreen window", "[integration][scratchpad][stacking]")
{
    auto env = TestEnvironment::create(scratchpad_match_config());
    auto& conn = env.conn;
    auto video = create_window(conn, 10, 10, 240, 160);
    REQUIRE(map_until_active(conn, video));
    request_state(conn, video, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_state(conn, video, "_NET_WM_STATE_FULLSCREEN"));
    auto pad = create_window(conn, 10, 10, 240, 160);
    set_window_wm_class(conn, pad, "scratchpad-instance", "ScratchpadClass");
    map_window(conn, pad);
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, pad); }));
    ipc_ok("scratchpad toggle terminal");
    REQUIRE(wait_for_active_window(conn, pad));
    CHECK_FALSE(is_hidden(conn, pad));
    CHECK(is_stacked_above(conn, pad, video));
    auto dialog = create_window(conn, 10, 10, 100, 80);
    set_transient_for(conn, dialog, pad);
    REQUIRE(map_until_active(conn, dialog));
    CHECK(is_stacked_above(conn, dialog, pad));
    // Dismissing takes the dialog along and leaves the fullscreen window in charge.
    ipc_ok("window focus " + std::to_string(pad));
    ipc_ok("scratchpad toggle terminal");
    CHECK(is_hidden(conn, pad));
    CHECK(is_hidden(conn, dialog));
    REQUIRE(wait_for_active_window(conn, video));
    ipc_ok("scratchpad toggle terminal");
    CHECK_FALSE(is_hidden(conn, pad));
    CHECK_FALSE(is_hidden(conn, dialog));
    // A newer fullscreen request covers it again.
    request_state(conn, video, StateAction::add, "_NET_WM_STATE_FULLSCREEN");
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, pad); }));
}

TEST_CASE("Integration: spawned commands do not inherit WM descriptors", "[integration][launch]")
{
    auto env = TestEnvironment::create(R"(
[[scratchpads]]
name = "probe"
spawn = ["sh", "-c", 'exec 3>"$XDG_RUNTIME_DIR/child-marker"; for fd in /proc/$$/fd/*; do case "${fd##*/}" in 0|1|2) continue;; esac; readlink "$fd" >> "$XDG_RUNTIME_DIR/child-fds"; done; printf done > "$XDG_RUNTIME_DIR/child-done"']
match = { title = "never-matches" }
)");
    ipc_ok("scratchpad toggle probe");
    auto runtime = std::filesystem::path(env.wm.runtime_dir());
    REQUIRE(wait_for_condition([&] { return std::filesystem::exists(runtime / "child-done"); }));
    auto descriptors = read_text_file(runtime / "child-fds");
    REQUIRE(descriptors.find("child-marker") != std::string::npos);
    INFO(descriptors);
    CHECK(descriptors.find("socket:") == std::string::npos);
    CHECK(descriptors.find(".log") == std::string::npos);
}

TEST_CASE("Integration: pending scratchpad launches continue through restart", "[integration][scratchpad][restart]")
{
    bool failed_exec = GENERATE(false, true);
    auto env = TestEnvironment::create(R"(
[[scratchpads]]
name = "late"
spawn = ["sh", "-c", 'printf "launch\n" >> "$XDG_RUNTIME_DIR/launches"']
match = { class = "LaunchTest", title = "ready" }
)");
    auto& conn = env.conn;
    ipc_ok("scratchpad toggle late");
    auto launches = std::filesystem::path(env.wm.runtime_dir()) / "launches";
    REQUIRE(wait_for_condition([&] { return read_text_file(launches) == "launch\n"; }));
    restart_wm(conn, failed_exec ? "exec /definitely/missing/lwm" : "restart");
    auto scratchpads = [&] { return ipc_json("scratchpad list"); };
    REQUIRE(scratchpads()["named"][0]["pending"] == true);
    ipc_ok("scratchpad toggle late");
    auto children = std::filesystem::path("/proc") / std::to_string(env.wm.pid()) / "task"
        / std::to_string(env.wm.pid()) / "children";
    REQUIRE(wait_for_condition([&] { return read_text_file(children).empty(); }));
    CHECK(read_text_file(launches) == "launch\n");
    auto arrival = GENERATE("map", "metadata");
    CAPTURE(failed_exec, arrival);
    bool late_metadata = std::string_view(arrival) == "metadata";
    auto window = create_window(conn, 10, 10, 240, 160);
    set_window_wm_class(conn, window, "launch", "LaunchTest");
    // A matching title arrives after registration; this must fulfill the same
    // pending request retained through exec, rather than launch another process.
    if (!late_metadata)
        set_window_title(conn, window, "ready");
    map_window(conn, window);
    if (late_metadata)
    {
        REQUIRE(wait_for_window_class(conn, window, "tiled"));
        set_window_title(conn, window, "ready");
    }
    REQUIRE(wait_for_condition([&] { return scratchpads()["named"][0]["window"] == window; }));
    CHECK(scratchpads()["named"][0]["pending"] == false);
    REQUIRE(wait_for_active_window(conn, window));
    CHECK_FALSE(is_hidden(conn, window));
}

TEST_CASE("Integration: a pending scratchpad can arrive during exec handoff", "[integration][scratchpad][restart]")
{
    auto config = title_scratchpad_match_config();
    config += R"(
[[scratchpads]]
name = "second"
spawn = ["/bin/true"]
match = { class = "ScratchpadClass", title = "dropdown" }
size = { width = 0.8, height = 0.6 }
)";
    auto env = TestEnvironment::create(config);
    auto& conn = env.conn;
    auto claimed = create_window(conn, 20, 20, 240, 160);
    set_window_wm_class(conn, claimed, "scratchpad-instance", "ScratchpadClass");
    set_window_title(conn, claimed, "dropdown");
    map_window(conn, claimed);
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, claimed); }));
    ipc_ok("scratchpad toggle second");
    PausedRestart restart(conn, env.wm);
    auto window = create_window(conn, 10, 10, 240, 160);
    set_window_wm_class(conn, window, "scratchpad-instance", "ScratchpadClass");
    set_window_title(conn, window, "dropdown");
    map_window(conn, window);
    restart.resume();
    auto slots = ipc_json("scratchpad list")["named"];
    REQUIRE(slots.size() == 2);
    CHECK(slots[0]["window"] == claimed);
    CHECK(is_hidden(conn, claimed));
    auto slot = slots[1];
    CHECK(slot["window"] == window);
    CHECK(slot["pending"] == false);
    REQUIRE(wait_for_active_window(conn, window));
    REQUIRE(wait_for_window_geometry(conn, window, 128, 144, 1020, 428));
    CHECK_FALSE(is_hidden(conn, window));
    ipc_ok("scratchpad toggle second");
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, window); }));
}

TEST_CASE(
    "Integration: pool rotation reaches every member and survives restart and removal",
    "[integration][scratchpad][restart][pool-rotation]"
)
{
    auto env = TestEnvironment::create(scratchpad_match_config());
    auto& conn = env.conn;
    std::vector<xcb_window_t> windows;
    for (int i = 0; i < 3; ++i)
    {
        auto window = create_window(conn, 10, 10, 240, 160);
        windows.push_back(window);
        REQUIRE(map_until_active(conn, window));
        if (i == 1)
            ipc_ok("window float");
        ipc_ok("scratchpad stash");
    }
    auto expect_selected = [&](size_t index)
    {
        REQUIRE(wait_for_active_window(conn, windows[index]));
        for (size_t i = 0; i < windows.size(); ++i) REQUIRE(is_hidden(conn, windows[i]) == (i != index));
    };
    auto cycle_to = [&](size_t index)
    {
        ipc_ok("scratchpad cycle");
        expect_selected(index);
    };
    cycle_to(2);
    cycle_to(1);

    // The visible member, floating and then tiled, and the rotation survive restart.
    restart_wm(conn);
    expect_selected(1);
    cycle_to(0);
    restart_wm(conn);
    expect_selected(0);
    for (auto index : { 2, 1, 0, 2 }) cycle_to(index);

    // Removing the selected entry leaves the next surviving member recallable.
    destroy_window(conn, windows[2]);
    REQUIRE(wait_for_condition([&] { return ipc_json("scratchpad list").at("pool").size() == 2; }));
    windows.pop_back();
    for (auto index : { 1, 0, 1 }) cycle_to(index);
}

TEST_CASE(
    "Integration: pool selection survives workspace hiding and focus changes",
    "[integration][scratchpad][pool-rotation]"
)
{
    bool floating = GENERATE(false, true);
    auto hidden_by = GENERATE("workspace", "cycle");
    CAPTURE(floating, hidden_by);
    auto env = TestEnvironment::create("[workspaces]\nnames = [\"1\", \"2\"]\n");
    auto& conn = env.conn;
    ipc_ok("scratchpad cycle"); // Empty pool is a no-op.
    auto window = create_window(conn, 10, 10, 240, 160);
    REQUIRE(map_until_active(conn, window));
    if (floating)
        ipc_ok("window float");
    ipc_ok("scratchpad stash");
    ipc_ok("scratchpad cycle");
    REQUIRE(wait_for_active_window(conn, window));

    if (std::string_view(hidden_by) == "workspace")
        ipc_ok("workspace switch 1");
    else
        ipc_ok("scratchpad cycle");
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, window); }));
    ipc_ok("scratchpad cycle");
    REQUIRE(wait_for_active_window(conn, window));
    REQUIRE_FALSE(is_hidden(conn, window));
    auto desktop = intern_atom(conn.get(), "_NET_WM_DESKTOP");
    REQUIRE(
        wait_for_property_cardinal(conn.get(), window, desktop, std::string_view(hidden_by) == "workspace" ? 1 : 0)
    );

    // Losing focus does not advance or hide the current selection.
    auto other = create_window(conn, 10, 10, 200, 100);
    REQUIRE(map_until_active(conn, other));
    ipc_ok("scratchpad cycle");
    REQUIRE(wait_for_active_window(conn, window));
    ipc_ok("scratchpad cycle");
    REQUIRE(wait_for_condition([&] { return is_hidden(conn, window); }));
    ipc_ok("scratchpad cycle");
    REQUIRE(wait_for_active_window(conn, window));
}

TEST_CASE("Integration: restart hiding comes from the accepted snapshot alone", "[integration][scratchpad][restart]")
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto saved = create_window(conn, 10, 10, 200, 150);
    REQUIRE(map_until_active(conn, saved));
    ipc_ok("scratchpad stash");
    REQUIRE(is_hidden(conn, saved));
    PausedRestart restart(conn, env.wm);
    auto graph = nlohmann::json::parse(restart.snapshot());
    bool accepted = true;
    SECTION("Saved intent survives a removed HIDDEN atom") { }
    SECTION("A rejected snapshot cannot hide windows")
    {
        accepted = false;
        graph["clients"][0]["iconic"] = "invalid";
    }
    SECTION("A rank without restoration headroom rejects the whole snapshot")
    {
        accepted = false;
        graph["clients"][0]["fullscreen_claim"] = UINT64_MAX - 1;
    }
    if (accepted)
        set_atoms(conn, saved, "_NET_WM_STATE", { });
    else
        restart.replace_snapshot(graph.dump());
    auto newcomer = create_window(conn, 20, 20, 200, 150);
    auto hidden = intern_atom(conn.get(), "_NET_WM_STATE_HIDDEN");
    set_atoms(conn, newcomer, "_NET_WM_STATE", { hidden });
    map_window(conn, newcomer);
    restart.resume();
    auto windows = ipc_json("window list").at("windows");
    for (auto const& window : windows) CHECK(window.at("iconic") == (accepted && window.at("id") == saved));
    CHECK(is_hidden(conn, saved) == accepted);
    CHECK_FALSE(is_hidden(conn, newcomer));
    CHECK_FALSE(has_state(conn, newcomer, hidden));
    CHECK(ipc_json("scratchpad list").at("pool").size() == (accepted ? 1 : 0));
}
