#include "lwm/core/stacking.hpp"
#include "state_fixture.hpp"
#include <catch2/catch_test_macros.hpp>

using namespace lwm;
using namespace lwm::stacking;
namespace {
struct Scene
{
    State state = test::state(2, 2);
    // Explicit modes keep transient and type updates from changing defaults.
    void add(xcb_window_t id, bool floating = false, size_t monitor = 0)
    {
        test::add(state, id, { .monitor = monitor, .floating = floating });
        state.floating(id, floating);
    }
    std::vector<xcb_window_t> order(xcb_window_t active = XCB_NONE)
    {
        if (active != XCB_NONE)
            test::focus(state, active);
        return stacking::compute_order(state, state.project());
    }
};
}

TEST_CASE("Global stacking ranks kinds, focus, layers, fixtures and fullscreen visibility", "[stacking][policy]")
{
    Scene scene;
    scene.add(1);
    scene.add(2, false, 1);
    scene.add(3, true);
    scene.add(4, true, 1);
    REQUIRE(scene.order(1) == std::vector<xcb_window_t>{ 2, 1, 3, 4 });
    REQUIRE(scene.order(3) == std::vector<xcb_window_t>{ 1, 2, 4, 3 });
    test::focus(scene.state, XCB_NONE);
    scene.state.layer(3, LayerHint::Below);
    scene.state.layer(2, LayerHint::Above);
    REQUIRE(scene.order() == std::vector<xcb_window_t>{ 3, 1, 4, 2 });
    scene.state.insert_fixture(5, WindowRole::Dock);
    scene.state.insert_fixture(6, WindowRole::Desktop);
    REQUIRE(scene.order() == std::vector<xcb_window_t>{ 6, 3, 1, 4, 2, 5 });
    scene.state.fullscreen(2, true);
    REQUIRE(scene.order() == std::vector<xcb_window_t>{ 4, 6, 3, 1, 5, 2 });
    test::transient(scene.state, 4, 2);
    REQUIRE(scene.order() == std::vector<xcb_window_t>{ 6, 3, 1, 5, 2, 4 });
}

TEST_CASE("Desktop windows stack below keep-below clients registered before them", "[stacking][policy]")
{
    Scene scene;
    scene.add(1);
    scene.add(2);
    scene.state.layer(1, LayerHint::Below);
    scene.state.insert_fixture(3, WindowRole::Desktop);
    CHECK(scene.order(2) == std::vector<xcb_window_t>{ 3, 1, 2 });
}

TEST_CASE("Hidden clients precede visible clients and do not constrain visible transients", "[stacking][policy]")
{
    Scene scene;
    scene.add(1, true);
    scene.add(2);
    scene.add(3, true);
    test::transient(scene.state, 1, 2);
    scene.state.fullscreen(2, true);
    scene.state.modal(3, true);
    SECTION("Off workspace") { scene.state.relocate(2, 0, 1).value(); }
    SECTION("Iconic") { test::iconic(scene.state, 2, true); }
    REQUIRE(scene.order() == std::vector<xcb_window_t>{ 2, 1, 3 });
}

TEST_CASE("Dialogs keep their rank or sit directly above the parent that outranks them", "[stacking][policy]")
{
    // Every parent graph of four windows, including missing parents, self-links and
    // cycles. Base ranks follow the IDs.
    for (unsigned graph = 0; graph < 625; ++graph)
    {
        INFO("parent graph " << graph);
        Scene scene;
        unsigned encoded = graph;
        for (xcb_window_t id = 1; id <= 4; ++id, encoded /= 5)
        {
            scene.add(id, true);
            test::transient(scene.state, id, encoded % 5 ? encoded % 5 : 999);
        }
        auto order = scene.order();
        REQUIRE(order.size() == 4);
        auto position = [&](xcb_window_t id) { return std::ranges::find(order, id) - order.begin(); };
        // The highest-ranked window on each path to a root carries everything below it.
        auto carrier = [&](xcb_window_t id)
        {
            auto highest = id;
            for (int steps = 0; auto const* client = scene.state.find(id); id = client->transient_for)
            {
                REQUIRE(++steps <= 4); // No cycle was accepted.
                highest = std::max(highest, id);
            }
            return highest;
        };
        for (xcb_window_t id = 1; id <= 4; ++id)
        {
            if (auto const* parent = scene.state.find(scene.state.require(id).transient_for))
                CHECK(position(parent->id) < position(id));
            for (xcb_window_t other = 1; other <= 4; ++other)
                if (carrier(id) < carrier(other))
                    CHECK(position(id) < position(other));
        }
    }
}

TEST_CASE("Long transient chains use bounded iterative ordering", "[stacking][policy]")
{
    Scene scene;
    for (xcb_window_t i = 1; i <= 10000; ++i)
    {
        scene.add(i, true);
        test::transient(scene.state, i, i + 1);
    }
    auto order = scene.order();
    REQUIRE(order.size() == 10000);
    for (size_t i = 0; i < order.size(); ++i) REQUIRE(order[i] == 10000 - i);
}

TEST_CASE("Stack moves produce the requested order with the minimum number of moves", "[stacking][policy]")
{
    for (size_t n = 0; n <= 6; ++n)
    {
        std::vector<xcb_window_t> desired;
        for (size_t i = 0; i < n; ++i) desired.push_back(static_cast<xcb_window_t>(i + 1));
        auto actual = desired;
        do {
            // Independent exhaustive reference: largest already-ordered subset.
            size_t longest = 0;
            for (size_t mask = 0; mask < (size_t{ 1 } << n); ++mask)
            {
                std::vector<xcb_window_t> subset;
                for (size_t i = 0; i < n; ++i)
                    if (mask & (size_t{ 1 } << i))
                        subset.push_back(actual[i]);
                if (std::is_sorted(subset.begin(), subset.end()))
                    longest = std::max(longest, subset.size());
            }
            auto moves = plan_moves(actual, desired);
            REQUIRE(moves.size() == n - longest);
            auto result = actual;
            for (auto move : moves)
            {
                std::erase(result, move.window);
                auto sibling = std::ranges::find(result, move.sibling);
                REQUIRE(sibling != result.end());
                result.insert(sibling + (move.mode == XCB_STACK_MODE_ABOVE ? 1 : 0), move.window);
            }
            REQUIRE(result == desired);
        } while (std::next_permutation(actual.begin(), actual.end()));
    }
}

TEST_CASE("Stack planning ignores unrelated and already-destroyed root children", "[stacking][policy]")
{
    std::vector<xcb_window_t> actual{ 90, 3, 91, 1, 92, 2 };
    std::vector<xcb_window_t> desired{ 1, 2, 3, 4 };
    auto moves = plan_moves(actual, desired);
    REQUIRE(moves.size() == 1);
    CHECK(moves[0].window == 3);
    CHECK(moves[0].sibling == 2);
    CHECK(moves[0].mode == XCB_STACK_MODE_ABOVE);
}
