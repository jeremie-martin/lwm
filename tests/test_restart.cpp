#include "lwm/core/invariants.hpp"
#include "lwm/core/restart.hpp"
#include "lwm/core/state.hpp"
#include "lwm/core/classification.hpp"
#include "state_fixture.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

using namespace lwm;
using test::add;
using test::add_floating;

namespace {

ClientIntent const& saved_client(restart::Snapshot const& snapshot, xcb_window_t id)
{
    return *std::ranges::find(snapshot.clients, id, &ClientIntent::id);
}

restart::Snapshot sample()
{
    restart::Snapshot snapshot;
    snapshot.focused_monitor = 1;
    snapshot.active = 0x200;
    snapshot.monitors = { test::monitor("M0", 0, 2), test::monitor("M1", 1000, 1) };
    snapshot.monitors[0].current_workspace = 1;
    snapshot.monitors[0].workspaces[0] = {
        { 0x100 }, XCB_NONE, LayoutStrategy::Monocle,
        { { 0, 0.25 }, { 40, 0.75 } }
    };
    snapshot.clients = {
        { 0x100,
         0, 0,
         TiledMode{ Geometry{ -5, -6, 70, 80 } },
         { true, false, std::nullopt, LayerHint::Below },
         { true, true },  true,
         false                                                                            },
        { 0x200, 1, 0, FloatingMode{ { -32768, 32767, 65535, 1 } },     {}, 0, false, true }
    };
    snapshot.clients[1].mru_order = (uint64_t{ 1 } << 40) + 7;
    std::get<FloatingMode>(snapshot.clients[1].mode).tile_slot = TileSlot{ 7, "output with spaces", 1 };
    snapshot.named_scratchpads = {
        { "tëxt with spaces",        0x200 },
        {              "tile",        0x100 },
        {           "pending", std::nullopt }
    };
    snapshot.clients[1].fullscreen_monitors = FullscreenMonitors{ 0, 1, 0, 1 };
    snapshot.clients.push_back({ .id = 0x300, .monitor = 1, .mode = FloatingMode{ Geometry{ 20, 30, 80, 60 } } });
    snapshot.pool = { 0x300 };
    snapshot.clients[0].order = 2;
    snapshot.clients[1].order = 0;
    snapshot.clients[2].order = 1;
    snapshot.fixtures = { { 0x400, WindowRole::Dock, 3, true } };
    snapshot.clients[2].close_requested = true;
    snapshot.clients[1].fullscreen_claim = 1;
    snapshot.clients[0].iconic = true;
    snapshot.clients[0].fullscreen_claim = (uint64_t{ 1 } << 40) + 2;
    return snapshot;
}

} // namespace

TEST_CASE("Restart snapshots round-trip every field", "[restart][codec]")
{
    auto snapshot = sample();
    CHECK(restart::decode(restart::encode(snapshot)) == snapshot);
    CHECK(restart::decode(restart::encode({})) == restart::Snapshot{});
}

TEST_CASE("Restart decoding rejects other formats and malformed records", "[restart][codec]")
{
    CHECK_FALSE(restart::decode({ }));
    for (auto format : { restart::format - 1, restart::format + 1 })
    {
        auto other = sample();
        other.format = format;
        CHECK_FALSE(restart::decode(restart::encode(other)));
    }
    // Fullscreen claim ranks are distinct and bounded.
    for (auto claim : { uint64_t{ 1 }, UINT64_MAX })
    {
        auto invalid = sample();
        invalid.clients[0].fullscreen_claim = claim;
        CHECK_FALSE(restart::decode(restart::encode(invalid)));
    }
    auto invalid_recency = sample();
    invalid_recency.clients[0].mru_order = invalid_recency.clients[1].mru_order;
    CHECK_FALSE(restart::decode(restart::encode(invalid_recency)));
    invalid_recency.clients[0].mru_order = UINT64_MAX;
    CHECK_FALSE(restart::decode(restart::encode(invalid_recency)));
    // Out-of-range enumerations and ratios are rejected.
    auto snapshot = sample();
    snapshot.monitors[0].workspaces[0].split_ratios[1] = 1.5;
    CHECK_FALSE(restart::decode(restart::encode(snapshot)));
}

TEST_CASE("Restart rejects tile slots without output identity", "[restart][codec][tile-slot]")
{
    auto snapshot = sample();
    std::get<FloatingMode>(snapshot.clients[1].mode).tile_slot->output.clear();
    CHECK_FALSE(restart::decode(restart::encode(snapshot)));
}

TEST_CASE("Restored tile slots are admitted only while the original workspace exists", "[restart][state][tile-slot]")
{
    auto source = test::state();
    for (xcb_window_t id : { 1, 2, 3 }) add(source, id);
    source.floating(2, true);
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    auto const& saved = saved_client(*snapshot, 2);
    REQUIRE(std::get<FloatingMode>(saved.mode).tile_slot == TileSlot{ 1, "M0", 0 });
    auto target = test::state();
    SECTION("Original workspace exists") { }
    SECTION("Original output disappeared") { test::outputs(target, { test::output("replacement") }); }
    SECTION("Saved workspace no longer exists")
    {
        for (auto& record : snapshot->clients)
            if (record.id == 2)
                std::get<FloatingMode>(record.mode).tile_slot->workspace = 99;
    }
    auto record = saved_client(*snapshot, 2);
    add(target, 1);
    add(target, 3);
    Client client;
    client.id = 2;
    client.mode =
        FloatingMode{ std::get<FloatingMode>(record.mode).geometry, std::get<FloatingMode>(record.mode).tile_slot };
    target.insert(client);
    target.floating(2, false);
    bool valid = target.monitors()[0].name == "M0" && std::get<FloatingMode>(record.mode).tile_slot->workspace == 0;
    CHECK(
        target.monitors()[0].current().windows
        == (valid ? std::vector<xcb_window_t>{ 1, 2, 3 } : std::vector<xcb_window_t>{ 1, 3, 2 })
    );
}

TEST_CASE("State snapshots restore workspaces, order, recency and scratchpads", "[restart][state]")
{
    auto source = test::state(2);
    test::configure(source, [](Config& config) { config.scratchpads = { { .name = "term" } }; });
    add(source, 1);
    add(source, 2);
    add(source, 3);
    add_floating(source, 4, 1, 2);
    source.relocate(3, 0, 0, State::RelocationGeometry::Preserve, 0).value();
    source.layout(0, LayoutStrategy::Monocle);
    source.ratio(0, 0, 0.3);
    source.switch_workspace(1, 2).value();
    test::focus(source, 1);
    test::focus(source, 4);
    source.claim_scratchpad(2, ScratchpadConfig{ .name = "term" });
    source.pool_scratchpad(3);
    source.skip_pager(4, true);
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);

    auto target = test::state(2);
    test::configure(target, [](Config& config) { config.scratchpads = { { .name = "term" } }; });
    // Observation order differs from saved membership and registration order.
    target.restore(*snapshot);
    target.adopt({ test::observe(source.require(3)), test::observe(source.require(2)),
                   test::observe(source.require(1)), test::observe(source.require(4)) });
    auto const& saved = saved_client(*snapshot, 4);

    auto const& workspace = target.monitors()[0].workspaces[0];
    CHECK(workspace.windows == source.monitors()[0].workspaces[0].windows);
    CHECK(workspace.layout_strategy == LayoutStrategy::Monocle);
    CHECK(workspace.split_ratios.at(0) == 0.3);
    CHECK(workspace.preferred_tile == XCB_NONE);
    CHECK(target.monitors()[1].current_workspace == 2);
    CHECK(target.monitors()[1].previous_workspace == 0);
    CHECK(target.scratchpad_claim(2)->name == "term");
    CHECK(target.scratchpad_pool() == std::vector<xcb_window_t>{ 3 });
    for (auto const& [id, client] : source.clients()) CHECK(target.require(id).mru_order == client.mru_order);
    CHECK(saved.preferences.skip_pager == true);
}

TEST_CASE("Restart wire schema directly represents domain values", "[restart][codec]")
{
    // Independent literal input: no production encoder constructs this fixture.
    auto document = nlohmann::json::parse(R"({
        "focused_monitor": 0, "active": 0, "focus_released": false,
        "monitors": [{"name": "M", "geometry": {"x": 0, "y": 0, "width": 100, "height": 80},
            "current_workspace": 0, "previous_workspace": 0, "workspaces": [{"layout_strategy": "MasterStack", "split_ratios": {},
            "windows": [7], "preferred_tile": 0}]}],
        "heads": ["M"],
        "clients": [{"id": 7, "monitor": 0, "workspace": 0,
            "mode": {"TiledMode": {"floating": null}},
            "preferences": {"floating": null, "skip_taskbar": null, "skip_pager": null, "layer": null},
            "urgency": {"app": false, "wm": false}, "borderless": false, "desktop_pinned": false, "fullscreen_monitors": null, "mru_order": 0, "order": 0, "fullscreen_claim": 4, "iconic": false, "close_requested": false}],
        "fixtures": [], "named_scratchpads": [], "pool": []
    })");
    document["format"] = restart::format;
    auto decoded = restart::decode(document.dump());
    REQUIRE(decoded);
    CHECK(decoded->clients.at(0).fullscreen_claim == 4);
    CHECK(nlohmann::json::parse(restart::encode(*decoded)) == document);
}

TEST_CASE("Restart drops fullscreen monitor hints only when head order changed", "[restart][state][monitor]")
{
    auto source = test::state(2);
    add_floating(source, 1);
    source.fullscreen_monitors(1, FullscreenMonitors{ 0, 0, 1, 1 });
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    // The same outputs, left to right, in either server order.
    bool reordered = GENERATE(false, true);
    auto target = test::state();
    if (reordered)
        test::outputs(target, { test::output("M1", 1000), test::output("M0") });
    else
        test::outputs(target, { test::output("M0"), test::output("M1", 1000) });
    target.restore(*snapshot);
    target.adopt({ test::observe(source.require(1)) });
    CHECK(target.require(1).fullscreen_monitors.has_value() != reordered);
}

TEST_CASE("Restart restores claim history independently of focus and adoption order", "[restart][state]")
{
    auto source = test::state();
    for (xcb_window_t id : { 1, 2, 3 }) add(source, id);
    for (xcb_window_t id : { 2, 3, 1 }) source.fullscreen(id, true);
    test::iconic(source, 3, true);
    test::focus(source, 2); // Focus recency is deliberately not fullscreen claim order.
    source.switch_workspace(0, 1).value();
    auto snapshot = source.snapshot();
    auto claim = [&](xcb_window_t id) { return saved_client(snapshot, id).fullscreen_claim; };
    CHECK((claim(2) < claim(3) && claim(3) < claim(1)));

    auto target = test::state();
    std::vector<WindowObservation> observed{
        test::observe(source.require(3)), test::observe(source.require(1)), test::observe(source.require(2))
    };
    SECTION("hidden candidates retain their order")
    {
        target.restore(snapshot);
        target.adopt(observed);
        CHECK(target.fullscreen_owner(0) == XCB_NONE);
        target.switch_workspace(0, 0).value();
        CHECK(target.fullscreen_owner(0) == 1);
        target.fullscreen(1, false);
        CHECK(target.fullscreen_owner(0) == 2);
        test::iconic(target, 3, false);
        CHECK(target.fullscreen_owner(0) == 3);
        target.request_fullscreen(2);
        CHECK(target.fullscreen_owner(0) == 2);
    }
    SECTION("missing clients are skipped and new arrivals retain newer claims")
    {
        std::erase_if(observed, [](auto const& client) { return client.id == 1; });
        observed.front().states.set(WindowState::Fullscreen, false); // The application withdrew this saved claim.
        target.restore(snapshot);
        target.adopt(observed);
        // The application's current state wins over its saved claim.
        CHECK_FALSE(target.require(3).fullscreen());
        CHECK(target.require(2).fullscreen());
        add(target, 4);
        target.fullscreen(4, true);
        target.switch_workspace(0, 0).value();
        CHECK(target.fullscreen_owner(0) == 4);
        target.fullscreen(4, false);
        CHECK(target.fullscreen_owner(0) == 2);
        target.fullscreen(2, false);
        CHECK(target.fullscreen_owner(0) == XCB_NONE);
    }
}

TEST_CASE("Restart rebinding matches live output reconciliation", "[restart][state][hotplug]")
{
    auto source = test::state(3);
    source.switch_workspace(0, 1).value();
    source.layout(0, LayoutStrategy::Monocle);
    source.ratio(0, 0, 0.3);
    source.switch_workspace(1, 2).value();
    source.ratio(1, 0, 0.7);
    for (xcb_window_t id : { 1, 2, 3 }) add(source, id, { .workspace = 1 });
    add(source, 4, { .monitor = 1, .workspace = 2 });
    add(source, 5, { .monitor = 2, .workspace = 1 });
    add(source,
        6,
        {
            .monitor = 2,
            .workspace = 2,
            .floating = true,
            .geometry = { 2200, 80, 250, 150 }
    });
    test::focus(source, 2);
    source.floating(2, true);
    test::focus(source, 3);
    test::focus(source, 4);
    source.fullscreen_monitors(6, FullscreenMonitors{ 0, 2, 0, 2 });
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);

    std::vector<Topology::Output> discovered;
    size_t workspaces = 3;
    SECTION("Reordered outputs")
    {
        discovered = { test::output("M2"), test::output("M0", 1000), test::output("M1", 2000) };
    }
    SECTION("Removed first output") { discovered = { test::output("M1"), test::output("M2", 1000) }; }
    SECTION("Removed non-first outputs") { discovered = { test::output("M0") }; }
    SECTION("All outputs replaced") { discovered = { test::output("new") }; }
    SECTION("New output before survivors")
    {
        discovered = { test::output("new"), test::output("M0", 1000), test::output("M1", 2000), test::output("M2", 3000) };
    }
    SECTION("Fewer workspaces")
    {
        discovered = { test::output("M1"), test::output("M0", 1000) };
        workspaces = 1;
    }
    SECTION("Additional workspaces")
    {
        discovered = { test::output("M1"), test::output("M0", 1000) };
        workspaces = 4;
    }
    // Both paths see the same dock reservation. A different new-workspace
    // default ensures removed outputs cannot replace fresh workspaces.
    auto prepare = [&](State& state, size_t count)
    {
        test::configure(state, [&](Config& config) {
            config.workspaces = test::names(count);
            config.layout.strategy = LayoutStrategy::Monocle;
        });
        test::outputs(state, discovered);
    };
    // Live reconciliation uses the saved count.
    source.insert_fixture(99, WindowRole::Dock, DockStrut{ .top = { 40 } });
    prepare(source, 3);

    State restored;
    prepare(restored, workspaces);
    // Observation order deliberately differs from saved tile order. Private
    // placement is restored even though these observations carry new indices.
    std::vector<WindowObservation> observed{ { .id = 99, .properties = { .type = WindowType::Dock }, .strut = { .top = { 40 } } } };
    for (auto it = snapshot->clients.rbegin(); it != snapshot->clients.rend(); ++it)
        observed.push_back(test::observe(source.require(it->id)));
    restored.restore(*snapshot);
    restored.adopt(observed);
    CHECK(restored.focused_monitor() == source.focused_monitor());
    for (auto const& monitor : restored.monitors())
        CHECK(restored.working_area(monitor).y == monitor.geometry.y + 40);
    if (workspaces == 1)
    {
        // Retain the survivor's order, fold higher workspaces in order, then
        // append displaced output members.
        CHECK(restored.monitors()[0].current().windows == std::vector<xcb_window_t>{ 4, 5 });
        CHECK(restored.monitors()[1].current().windows == std::vector<xcb_window_t>{ 1, 3 });
        CHECK(restored.require(4).monitor == 0);
        CHECK(restored.require(5).monitor == 0);
        CHECK(restored.require(1).monitor == 1);
        for (auto const& [id, client] : restored.clients()) CHECK(client.workspace == 0);
        // The tile slot's workspace no longer exists, so the client appends.
        restored.floating(2, false);
        CHECK(restored.monitors()[1].current().windows == std::vector<xcb_window_t>{ 1, 3, 2 });
        return;
    }
    for (size_t m = 0; m < source.monitors().size(); ++m)
    {
        auto const& expected = source.monitors()[m];
        auto const& actual = restored.monitors()[m];
        CHECK(actual.name == expected.name);
        CHECK(actual.current_workspace == expected.current_workspace);
        CHECK(actual.previous_workspace == expected.previous_workspace);
        REQUIRE(actual.workspaces.size() == workspaces);
        for (size_t w = 0; w < expected.workspaces.size(); ++w)
        {
            CHECK(actual.workspaces[w].windows == expected.workspaces[w].windows);
            CHECK(actual.workspaces[w].preferred_tile == expected.workspaces[w].preferred_tile);
            CHECK(actual.workspaces[w].layout_strategy == expected.workspaces[w].layout_strategy);
            CHECK(actual.workspaces[w].split_ratios == expected.workspaces[w].split_ratios);
        }
        for (size_t w = expected.workspaces.size(); w < workspaces; ++w)
        {
            CHECK(actual.workspaces[w].windows.empty());
            CHECK(actual.workspaces[w].layout_strategy == LayoutStrategy::Monocle);
        }
    }
    for (auto const& [id, expected] : source.clients())
    {
        auto const& actual = restored.require(id);
        CHECK(actual.monitor == expected.monitor);
        CHECK(actual.workspace == expected.workspace);
        CHECK(actual.fullscreen_monitors == expected.fullscreen_monitors);
        if (auto const* mode = floating_mode(expected))
        {
            REQUIRE(floating_mode(actual));
            CHECK(floating_mode(actual)->geometry == mode->geometry);
            CHECK(floating_mode(actual)->tile_slot == mode->tile_slot);
        }
    }
    // Continuation: a floating tile returns to the same slot, or appends if its
    // original output/workspace disappeared, on both paths.
    source.floating(2, false);
    restored.floating(2, false);
    auto const& tile = source.require(2);
    CHECK(
        restored.monitors()[tile.monitor].workspaces[tile.workspace].windows
        == source.monitors()[tile.monitor].workspaces[tile.workspace].windows
    );
}

TEST_CASE("Unchanged restart topology preserves intentional floating geometry and monitor hints", "[restart][state]")
{
    auto source = test::state();
    add(source,
        1,
        {
            .floating = true,
            .geometry = { -100, -100, 1500, 1000 }
    });
    source.fullscreen_monitors(1, FullscreenMonitors{});
    auto snapshot = source.snapshot();
    auto restored = test::state();
    restored.restore(snapshot);
    restored.adopt({ test::observe(source.require(1)) });
    CHECK(restored.snapshot().clients == snapshot.clients);
}

TEST_CASE("Restart preserves pending requests only for surviving scratchpad names", "[restart][state][scratchpad]")
{
    auto source = test::state();
    test::configure(source, [](Config& config) { config.scratchpads = { { .name = "pending" }, { .name = "removed" }, { .name = "claimed" }, { .name = "empty" } }; });
    source.scratchpad_pending("pending", true);
    source.scratchpad_pending("removed", true);
    add(source, 1);
    source.claim_scratchpad(1, ScratchpadConfig{ .name = "claimed" });
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    auto restored = test::state();
    test::configure(restored, [](Config& config) { config.scratchpads = { { .name = "pending" }, { .name = "claimed" }, { .name = "empty" }, { .name = "new" } }; });
    std::vector<WindowObservation> observed;
    SECTION("Claimed client survives") { observed.push_back(test::observe(source.require(1))); }
    SECTION("Claimed client disappeared") { }
    restored.restore(*snapshot);
    restored.adopt(observed);
    CHECK(restored.named_scratchpad("pending")->pending_launch());
    CHECK_FALSE(restored.named_scratchpad("removed"));
    CHECK_FALSE(restored.named_scratchpad("empty")->pending_launch());
    CHECK_FALSE(restored.named_scratchpad("new")->pending_launch());
    CHECK_FALSE(restored.named_scratchpad("claimed")->pending_launch());
    CHECK(restored.named_scratchpad("claimed")->claimed_window() == (restored.find(1) ? 1 : XCB_NONE));
    restored.scratchpad_pending("pending", false);
    CHECK_FALSE(restored.named_scratchpad("pending")->pending_launch());
}

TEST_CASE("Restart lets pending launches claim only windows mapped during the handoff", "[restart][state][scratchpad]")
{
    ScratchpadConfig pad{ .name = "pad" };
    pad.match.class_regex = std::regex("term");
    auto source = test::state();
    test::configure(source, [&](Config& config) { config.scratchpads = { pad }; });
    add(source, 1);
    test::window_class(source, 1, "term", "term");
    source.scratchpad_pending("pad", true);
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    auto restored = test::state();
    test::configure(restored, [&](Config& config) { config.scratchpads = { pad }; });
    // The ordinary window survives; the launched one mapped while no WM ran.
    WindowObservation launched{ .id = 2, .properties = { .wm_class = "term", .wm_class_name = "term" } };
    restored.restore(*snapshot);
    restored.adopt({ test::observe(source.require(1)), launched });
    CHECK(restored.named_scratchpad("pad")->claimed_window() == 2);
    CHECK(restored.require(1).tiled());
}

TEST_CASE("Restart rejects ambiguous output identities and scratchpad ownership", "[restart][codec]")
{
    auto snapshot = sample();
    SECTION("Empty output name") { snapshot.monitors[0].name.clear(); }
    SECTION("Duplicate output name") { snapshot.monitors[1].name = snapshot.monitors[0].name; }
    SECTION("Invalid client output") { snapshot.clients[0].monitor = snapshot.monitors.size(); }
    SECTION("Invalid client workspace") { snapshot.clients[0].workspace = snapshot.monitors[0].workspaces.size(); }
    SECTION("Invalid focused output") { snapshot.focused_monitor = snapshot.monitors.size(); }
    SECTION("Duplicate scratchpad name") { snapshot.named_scratchpads[1].name = snapshot.named_scratchpads[0].name; }
    SECTION("Duplicate claim") { snapshot.named_scratchpads[1].window = snapshot.named_scratchpads[0].window; }
    SECTION("Claim without a client") { snapshot.named_scratchpads[1].window = 999; }
    SECTION("Claim with no window") { snapshot.named_scratchpads[1].window = XCB_NONE; }
    CHECK_FALSE(restart::decode(restart::encode(snapshot)));
}

TEST_CASE("Restart rejects ambiguous or missing registration identities", "[restart][codec][registration]")
{
    auto snapshot = sample();
    SECTION("Duplicate rank") { snapshot.clients[0].order = snapshot.clients[1].order; }
    SECTION("Zero identity") { snapshot.fixtures.front().id = XCB_NONE; }
    SECTION("Client and fixture identity overlap") { snapshot.fixtures.front().id = 0x100; }
    SECTION("Duplicate client") { snapshot.clients.push_back(snapshot.clients.front()); }
    SECTION("Duplicate fixture") { snapshot.fixtures.push_back(snapshot.fixtures.front()); }
    SECTION("Fixture and client rank overlap") { snapshot.fixtures.front().order = snapshot.clients.front().order; }
    SECTION("Unbounded rank") { snapshot.clients.front().order = UINT64_MAX; }
    SECTION("Unbounded fixture rank") { snapshot.fixtures.front().order = UINT64_MAX; }
    SECTION("Rank leaves no room for newcomers") { snapshot.fixtures.front().order = UINT64_MAX - 1; }
    CHECK_FALSE(restart::decode(restart::encode(snapshot)));
}

TEST_CASE("Admission preserves shared registration ranks independently of scan order", "[restart][state][registration]")
{
    auto source = test::state();
    add(source, 1);
    source.insert_fixture(2, WindowRole::Dock);
    add(source, 3);
    source.insert_fixture(4, WindowRole::Desktop);
    test::focus(source, 1);
    source.relocate(3, 0, 0, State::RelocationGeometry::Preserve, 0).value();
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    REQUIRE(saved_client(*snapshot, 3).order == 2);
    REQUIRE(std::ranges::find(snapshot->fixtures, 2U, &FixtureIntent::id)->role == WindowRole::Dock);

    auto target = test::state();
    // Fixture observations precede client restoration; newcomer 5 arrives first.
    target.restore(*snapshot);
    target.adopt({ { .id = 5, .properties = { .type = WindowType::Dock } }, { .id = 4, .properties = { .type = WindowType::Desktop } },
                   { .id = 2, .properties = { .type = WindowType::Dock } }, { .id = 6 }, { .id = 3 } });
    CHECK(target.require(3).order == 2);
    CHECK(target.find_fixture(2)->order == 1);
    CHECK(target.find_fixture(4)->order == 3);
    CHECK(target.find_fixture(5)->order == 4);
    CHECK(target.require(6).order > target.find_fixture(5)->order);
    add(target, 7);
    CHECK(target.require(7).order > target.require(6).order);
    CHECK_FALSE(invariants::validate(target));
}

TEST_CASE("Scene registration follows observation order across roles and handoff gaps", "[state][restart][registration]")
{
    auto source = test::state();
    source.adopt({ { .id = 1 }, { .id = 2, .properties = { .type = WindowType::Dock } },
                   { .id = 9, .properties = { .type = WindowType::Tooltip } }, { .id = 3 },
                   { .id = 4, .properties = { .type = WindowType::Desktop } } });
    CHECK(source.require(1).order == 0);
    CHECK(source.find_fixture(2)->order == 1);
    CHECK(source.require(3).order == 2);
    CHECK(source.find_fixture(4)->order == 3);
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    auto target = test::state();
    target.restore(*snapshot);
    target.adopt({ { .id = 6 }, { .id = 2, .properties = { .type = WindowType::Dock } },
                   { .id = 5, .properties = { .type = WindowType::Dock } }, { .id = 3 },
                   { .id = 7 }, { .id = 8, .properties = { .type = WindowType::Desktop } } });
    CHECK(target.find_fixture(2)->order == 1);
    CHECK(target.require(3).order == 2);
    CHECK(target.require(6).order == 4); // Vanished identities still reserve their saved ranks.
    CHECK(target.require(6).order < target.find_fixture(5)->order);
    CHECK(target.find_fixture(5)->order < target.require(7).order);
    CHECK(target.require(7).order < target.find_fixture(8)->order);
    CHECK_FALSE(invariants::validate(target));
    CHECK(restart::decode(restart::encode(target.snapshot())));
}

TEST_CASE("Restart rejects empty frames before they reach geometry projection", "[restart][codec][geometry]")
{
    auto state = test::state();
    add_floating(state, 1);
    auto snapshot = state.snapshot();
    REQUIRE(restart::decode(restart::encode(snapshot)));
    SECTION("Output") { snapshot.monitors[0].geometry.width = 0; }
    SECTION("Floating frame") { std::get<FloatingMode>(snapshot.clients[0].mode).geometry.height = 0; }
    SECTION("Remembered floating frame") { snapshot.clients[0].mode = TiledMode{ Geometry{ 0, 0, 0, 10 } }; snapshot.monitors[0].workspaces[0].windows = { 1 }; }
    CHECK_FALSE(restart::decode(restart::encode(snapshot)));
}

TEST_CASE("Restart decoder rejects malformed records instead of defaulting", "[restart][codec]")
{
    auto original = nlohmann::json::parse(restart::encode(sample()));
    REQUIRE(restart::decode(original.dump()) == sample());
    auto invalid_role = original;
    invalid_role["fixtures"][0]["role"] = "Popup";
    CHECK_FALSE(restart::decode(invalid_role.dump()));
    for (auto const& [path, value] : std::vector<std::pair<std::string, nlohmann::json>>{
             {                 "/clients/0/id",                                uint64_t{ 1 } << 32 },
             {                "/clients/0/monitor",                                                 -1 },
             {              "/clients/0/mru_order",                                                 -1 },
             {                "/clients/0/urgency/app",                                                  1 },
             {             "/clients/0/borderless",                                                  1 },
             {        "/monitors/0/geometry/width",                                              65536 },
             {       "/monitors/0/geometry/height",                                                 -1 },
             {        "/monitors/0/geometry/width",                                                1.0 },
             { "/monitors/0/workspaces/0/layout_strategy",                                          "Unknown" },
             {      "/clients/0/preferences/layer",                                          "Unknown" },
             {                   "/clients/0/mode",                           nlohmann::json::object() },
             {                   "/clients/0/mode", { { "UnknownMode", { { "floating", nullptr } } } } },
             {                         "/monitors",                                        4294967295u },
    })
    {
        CAPTURE(path, value);
        auto damaged = original;
        damaged[nlohmann::json::json_pointer(path)] = value;
        CHECK_FALSE(restart::decode(damaged.dump()));
    }
    SECTION("Every incomplete JSON payload is rejected")
    {
        auto payload = original.dump();
        for (size_t size = 0; size < payload.size(); ++size)
        {
            CAPTURE(size);
            CHECK_FALSE(restart::decode(payload.substr(0, size)));
        }
    }
    SECTION("Missing optional fields are damage, not defaults")
    {
        original["clients"][0]["preferences"].erase("floating");
        CHECK_FALSE(restart::decode(original.dump()));
    }
    SECTION("Unknown nested fields are rejected")
    {
        original["clients"][0]["preferences"]["unknown"] = true;
        CHECK_FALSE(restart::decode(original.dump()));
    }
    SECTION("Variant tag must match its payload")
    {
        original["clients"][0]["mode"] = {
            { "FloatingMode", { { "floating", nullptr } } }
        };
        CHECK_FALSE(restart::decode(original.dump()));
    }
    SECTION("A valid mode cannot hide an extra tag")
    {
        original["clients"][0]["mode"]["UnknownMode"] = nullptr;
        CHECK_FALSE(restart::decode(original.dump()));
    }
    SECTION("Two valid mode tags cannot choose one by their order")
    {
        original["clients"][0]["mode"]["FloatingMode"] = original["clients"][1]["mode"]["FloatingMode"];
        CHECK_FALSE(restart::decode(original.dump()));
    }
    SECTION("Duplicate fields cannot overwrite decoded values")
    {
        auto text = original.dump();
        text.insert(1, "\"focused_monitor\":0,");
        CHECK_FALSE(restart::decode(text));
    }
    SECTION("Trailing data is rejected")
    {
        auto text = original.dump();
        CHECK_FALSE(restart::decode(text + "{}"));
        CHECK_FALSE(restart::decode(text + "x"));
    }
}

TEST_CASE("Restart preserves full-width recency and opaque output names", "[restart][codec]")
{
    auto source = sample();
    source.clients[0].mru_order = (uint64_t{ 1 } << 63) + 7;
    source.monitors[0].name = std::string("output\0", 7) + char(0xff);
    CHECK(restart::decode(restart::encode(source)) == source);
}

TEST_CASE("Restart rejects inconsistent workspace graphs before restoration", "[restart][codec]")
{
    auto snapshot = sample();
    auto& workspace = snapshot.monitors[0].workspaces[0];
    SECTION("Duplicate tile") { workspace.windows.push_back(0x100); }
    SECTION("Unregistered tile") { workspace.windows.push_back(0x999); }
    SECTION("Fixture in tiled membership") { workspace.windows.push_back(0x400); }
    SECTION("Floating client in tiled membership") { snapshot.monitors[1].workspaces[0].windows.push_back(0x200); }
    SECTION("Missing tile") { workspace.windows.clear(); }
    SECTION("Hidden preference") { workspace.preferred_tile = 0x100; }
    SECTION("Wrong placement") { snapshot.clients[0].workspace = 1; }
    SECTION("Preference outside membership") { workspace.preferred_tile = 0x200; }
    CHECK_FALSE(restart::decode(restart::encode(snapshot)));
}

TEST_CASE("Graph restoration separates saved intent from live observations and new claims", "[restart][state]")
{
    auto source = test::state(2);
    add(source, 1, { .monitor = 1, .workspace = 2 });
    add(source, 2, { .monitor = 1, .workspace = 2 });
    add(source, 3, { .monitor = 1, .workspace = 2 });
    source.switch_workspace(1, 2).value();
    source.focus_monitor(1);
    source.fullscreen(1, true);
    test::configure(source, [](Config& config) {
        WindowRuleConfig rule{ .actions = { .borderless = true } };
        rule.match.title_regex.emplace("apply private preference");
        config.rules.push_back(std::move(rule));
    });
    test::title(source, 2, "apply private preference");
    source.skip_pager(2, false);
    auto snapshot = source.snapshot();

    // Fresh property reads carry no saved placement or private preferences.
    WindowObservation first, saved, newcomer, pinned;
    first.id = 1;
    first.states.set(WindowState::Fullscreen);
    saved.id = 2;
    saved.properties.name = "new title";
    saved.properties.transient_for = 1;
    saved.properties.accepts_input = false;
    saved.properties.supports_take_focus = true;
    saved.states.set(WindowState::Fullscreen);
    saved.states.set(WindowState::MaximizedHorz);
    newcomer.id = 4;
    newcomer.states.set(WindowState::Fullscreen);
    pinned.id = 5;
    pinned.desktop = 0;
    auto target = test::state(2);
    // Reverse the outputs. A concrete desktop hint uses discovered indices;
    // saved placement instead follows output identity, and defaults follow focus.
    test::outputs(target, { test::output("M1"), test::output("M0", 1000) });
    SECTION("Newcomer requested fullscreen before the saved client")
    {
        target.restore(snapshot);
        target.adopt({ first, newcomer, saved, pinned });
        CHECK(target.fullscreen_owner(0) == 2);
    }
    SECTION("Saved client requested fullscreen before the newcomer")
    {
        target.restore(snapshot);
        target.adopt({ first, saved, newcomer, pinned });
        CHECK(target.fullscreen_owner(0) == 4);
    }
    auto const& restored = target.require(2);
    CHECK(restored.monitor == 0);
    CHECK(restored.workspace == 2);
    CHECK(restored.borderless);
    CHECK(restored.preferences.skip_pager == false);
    CHECK(restored.name == "new title");
    CHECK(restored.transient_for == 1);
    CHECK_FALSE(restored.accepts_input);
    CHECK(restored.supports_take_focus);
    CHECK_FALSE(published_states(restored, false).has(WindowState::MaximizedHorz));
    CHECK(target.require(4).monitor == 0);
    CHECK(target.require(4).workspace == 2);
    CHECK(target.require(5).workspace == 0);
    CHECK(target.monitors()[0].workspaces[2].windows == std::vector<xcb_window_t>{ 1, 2, 4 });
    CHECK_FALSE(target.find(3));
    auto claimed = std::ranges::count_if(target.clients(), [](auto const& entry) { return entry.second.fullscreen(); });
    CHECK(claimed == 3);
    for (xcb_window_t id : { 2, 4 }) CHECK(target.require(1).fullscreen_claim < target.require(id).fullscreen_claim);
    CHECK_FALSE(invariants::validate(target));
}

TEST_CASE("Persistent graph validation rejects scratchpad ownership before reconciliation", "[restart][codec][invariants][scratchpad]")
{
    auto graph = sample();
    REQUIRE_FALSE(invariants::validate(graph));
    REQUIRE(restart::decode(restart::encode(graph)) == graph);
    SECTION("Unmanaged pool member") { graph.pool.push_back(999); }
    SECTION("Fixture registration is not a pool client")
    {
        graph.pool.push_back(0x400);
    }
    SECTION("Duplicate pool member") { graph.pool.push_back(graph.pool.front()); }
    SECTION("Named and pooled claims overlap") { graph.pool.push_back(0x200); }
    SECTION("Zero is not a pooled client") { graph.pool.push_back(XCB_NONE); }
    SECTION("Empty named identity") { graph.named_scratchpads.front().name.clear(); }
    SECTION("Active registration is not a client")
    {
        graph.active = 0x400;
    }
    SECTION("Unmanaged active window") { graph.active = 999; }
    REQUIRE(invariants::validate(graph));
    CHECK_FALSE(restart::decode(restart::encode(graph)));
}

TEST_CASE("Valid ownership survives changed observations and filters vanished clients", "[restart][state][scratchpad]")
{
    // Metadata updates below must not satisfy the pending launch.
    auto scratchpads = [](Config& config)
    {
        config.scratchpads = { { .name = "named" }, { .name = "pending" } };
        for (auto& scratchpad : config.scratchpads) scratchpad.match.class_regex.emplace("unmatched");
    };
    auto source = test::state();
    test::configure(source, scratchpads);
    for (xcb_window_t id : { 1, 2, 3, 4 }) add(source, id);
    source.claim_scratchpad(1, ScratchpadConfig{ .name = "named" });
    source.scratchpad_pending("pending", true);
    source.pool_scratchpad(2);
    source.pool_scratchpad(3);
    test::iconic(source, 2, true);
    test::window_type(source, 4, WindowType::Dialog);
    auto graph = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(graph);
    auto target = test::state();
    test::configure(target, scratchpads);
    std::vector<WindowObservation> observed;
    for (auto id : { 1, 3, 4 })
    {
        observed.push_back({
            .id = static_cast<xcb_window_t>(id),
            .properties = { .type = id == 4 ? WindowType::Normal : WindowType::Utility },
            .geometry = Geometry{ 1, 2, 30, 40 },
        });
    }
    target.restore(*graph);
    target.adopt(observed);
    CHECK(target.require(1).tiled());
    CHECK(target.require(3).tiled());
    CHECK(!target.require(4).tiled());
    CHECK_FALSE(target.require(4).preferences.floating);
    CHECK(target.scratchpad_claim(1)->name == "named");
    CHECK(target.named_scratchpad("pending")->pending_launch());
    CHECK(target.scratchpad_pool() == std::vector<xcb_window_t>{ 3 });
    CHECK_FALSE(target.find(2));
    CHECK_FALSE(invariants::validate(target));
    // Restoration preserves saved representation. A subsequent metadata update
    // still follows defaults for an ordinary client, while claims retain mode.
    test::window_type(target, 4, WindowType::Utility);
    test::window_type(target, 4, WindowType::Normal);
    CHECK(target.require(4).tiled());
    test::window_type(target, 1, WindowType::Dialog);
    test::window_type(target, 3, WindowType::Dialog);
    CHECK(target.require(1).tiled());
    CHECK(target.require(3).tiled());
    CHECK_FALSE(invariants::validate(target));
}

TEST_CASE("Restoration invalidates orphaned tile return slots even with identical outputs", "[restart][state][tile-slot]")
{
    auto source = test::state();
    add_floating(source, 1);
    auto snapshot = source.snapshot();
    std::get<FloatingMode>(snapshot.clients.front().mode).tile_slot = TileSlot{ 0, "vanished", 0 };
    auto target = test::state();
    target.restore(snapshot);
    target.adopt({ test::observe(source.require(1)) });
    CHECK_FALSE(floating_mode(target.require(1))->tile_slot);
    CHECK_FALSE(invariants::validate(target));
}

TEST_CASE("Restart ranks leave room for adoption and subsequent interactions", "[restart][codec][state]")
{
    auto source = test::state();
    add(source, 1);
    source.fullscreen(1, true);
    source.settle();
    auto snapshot = source.snapshot();
    // Independent boundary: observation, released scratchpads and final claim
    // ordering each visit at most one X11 window-ID space.
    constexpr uint64_t limit = UINT64_MAX - 3 * uint64_t{ UINT32_MAX };
    for (auto field : { &ClientIntent::order, &ClientIntent::mru_order, &ClientIntent::fullscreen_claim })
    {
        for (auto value : { limit, UINT64_MAX - 1, UINT64_MAX })
        {
            auto invalid = snapshot;
            invalid.clients[0].*field = value;
            CHECK_FALSE(restart::decode(restart::encode(invalid)));
        }
        snapshot.clients[0].*field = limit - 1;
    }
    auto accepted = restart::decode(restart::encode(snapshot));
    REQUIRE(accepted);
    auto target = test::state();
    auto old = test::observe(source.require(1));
    auto newcomer = old;
    newcomer.id = 2;
    target.restore(*accepted);
    target.adopt({ old, newcomer });
    target.settle();
    CHECK(target.fullscreen_owner(0) == 2);
    CHECK(target.require(2).order > target.require(1).order);
    CHECK(target.require(2).mru_order > target.require(1).mru_order);
    target.request_fullscreen(1);
    target.focus(1);
    target.settle();
    CHECK(target.fullscreen_owner(0) == 1);
    CHECK_FALSE(invariants::validate(target));
}

TEST_CASE("Restart preserves released focus and pending close requests", "[restart][state][focus]")
{
    auto source = test::state();
    add(source, 1);
    source.insert_fixture(2, WindowRole::Dock);
    source.settle();
    CHECK_FALSE(source.close(1, true));
    CHECK_FALSE(source.close(2, true));
    source.focus(XCB_NONE);
    source.settle();
    REQUIRE(source.active_window() == XCB_NONE);
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    auto target = test::state();
    target.restore(*snapshot);
    target.adopt({ test::observe(source.require(1)), { .id = 2, .properties = { .type = WindowType::Dock } } });
    target.settle();
    CHECK(target.active_window() == XCB_NONE);
    CHECK(target.close(1, true));
    CHECK(target.close(2, true));
    CHECK_FALSE(invariants::validate(target));

    // Without a saved release, an empty selection is repaired.
    snapshot->focus_released = false;
    auto repaired = test::state();
    repaired.restore(*snapshot);
    repaired.adopt({ test::observe(source.require(1)) });
    repaired.settle();
    CHECK(repaired.active_window() == 1);
}

TEST_CASE("Only saved LWM intent restores hiding during adoption", "[restart][state][scratchpad]")
{
    auto source = test::state();
    add(source, 1);
    add(source, 2);
    source.stash(2);
    source.settle();
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    REQUIRE(saved_client(*snapshot, 2).iconic);
    auto visible = test::observe(source.require(1));
    auto hidden = test::observe(source.require(2));
    // Applications cannot create or withdraw LWM's hidden intent through atoms.
    visible.states.set(WindowState::Hidden);
    hidden.states.set(WindowState::Hidden, false);
    auto newcomer = visible;
    newcomer.id = 3;
    auto target = test::state();
    target.restore(*snapshot);
    target.adopt({ visible, hidden, newcomer });
    target.settle();
    CHECK_FALSE(target.require(1).iconic);
    CHECK(target.require(2).iconic);
    CHECK(target.pooled(2));
    CHECK_FALSE(target.require(3).iconic);
    CHECK(target.visible(target.require(3)));
    CHECK_FALSE(invariants::validate(target));

    auto cold = test::state();
    cold.adopt({ visible, hidden, newcomer });
    cold.settle();
    for (auto const& [id, client] : cold.clients()) CHECK_FALSE(client.iconic);
    CHECK_FALSE(invariants::validate(cold));
}

TEST_CASE("Restart releases hiding when a named scratchpad is removed", "[restart][state][scratchpad]")
{
    auto source = test::state();
    test::configure(source, [](Config& config) { config.scratchpads = { { .name = "removed" } }; });
    add(source, 1);
    source.claim_scratchpad(1, ScratchpadConfig{ .name = "removed" });
    test::iconic(source, 1, true);
    auto snapshot = restart::decode(restart::encode(source.snapshot()));
    REQUIRE(snapshot);
    auto target = test::state();
    target.restore(*snapshot);
    target.adopt({ test::observe(source.require(1)) });
    target.settle();
    CHECK_FALSE(target.scratchpad_claim(1));
    CHECK_FALSE(target.require(1).iconic);
    CHECK(target.visible(target.require(1)));
    CHECK_FALSE(invariants::validate(target));
}

TEST_CASE("Restart rejects hidden clients without addressable ownership", "[restart][codec][scratchpad]")
{
    auto saved = sample();
    REQUIRE(restart::decode(restart::encode(saved)));
    SECTION("Removed named claim") { saved.named_scratchpads[1].window.reset(); }
    SECTION("Removed pool membership")
    {
        saved.clients[2].iconic = true;
        saved.pool.clear();
    }
    SECTION("Unaddressable named claim") { saved.named_scratchpads[1].name = "tile\n"; }
    CHECK_FALSE(restart::decode(restart::encode(saved)));
}

TEST_CASE("Restart reconciles stored ratios with the successor configuration", "[restart][state][layout]")
{
    auto source = test::state();
    source.ratio(0, 0, 0.2);
    source.switch_workspace(0, 1).value();
    source.ratio(0, 0, 0.8);
    auto saved = source.snapshot();
    auto target = test::state();
    test::configure(target, [](Config& config) { config.layout.min_ratio = 0.4; });
    target.restore(saved);
    target.adopt({});
    CHECK(target.monitors()[0].workspaces[0].split_ratios.at(0) == 0.4);
    CHECK(target.monitors()[0].workspaces[1].split_ratios.at(0) == 0.6);
    CHECK_FALSE(invariants::validate(target));
}
