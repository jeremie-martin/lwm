#include "lwm/layout/layout.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

using namespace lwm;

namespace {
struct LayoutFixture
{
    uint32_t padding = 10;
    int32_t reach = 8;
    Arrangement arrange(size_t count, Geometry area, Workspace const& workspace) const
    {
        return lwm::arrange(count, area, workspace, padding);
    }
};
using SplitRatioMap = std::map<uint32_t, double>;
Workspace tiling(LayoutStrategy strategy, SplitRatioMap ratios = { })
{
    return { .layout_strategy = strategy, .split_ratios = std::move(ratios) };
}
}

TEST_CASE("Layout handles empty, single and monocle workspaces", "[layout]")
{
    LayoutFixture f;
    Geometry area{ -100, 20, 1000, 500 };
    Geometry content{ -90, 30, 980, 480 };
    CHECK(f.arrange(0, area, tiling(LayoutStrategy::MasterStack)).slots.empty());
    CHECK(f.arrange(1, area, tiling(LayoutStrategy::MasterStack)).slots == std::vector<Geometry>{ content });
    CHECK(f.arrange(4, area, tiling(LayoutStrategy::Monocle)).slots == std::vector<Geometry>(4, content));
    CHECK_FALSE(f.arrange(1, area, tiling(LayoutStrategy::MasterStack)).split_at(400, 250, f.reach));
    CHECK_FALSE(f.arrange(4, area, tiling(LayoutStrategy::Monocle)).split_at(400, 250, f.reach));
    CHECK(f.arrange(4, area, tiling(LayoutStrategy::Monocle)).slot_at(400, 250) == 0);
}

TEST_CASE("Master-stack preserves pixel rounding and resize boundaries", "[layout]")
{
    LayoutFixture f;
    Geometry area{ 0, 0, 1000, 1000 };
    auto slots = f.arrange(4, area, tiling(LayoutStrategy::MasterStack)).slots;
    REQUIRE(slots == std::vector<Geometry>{
        {10, 10, 485, 980}, {505, 10, 485, 323},
        {505, 343, 485, 318}, {505, 671, 485, 319}});
    for (size_t i = 0; i < slots.size(); ++i)
    {
        auto g = slots[i];
        CHECK(
            f.arrange(4, area, tiling(LayoutStrategy::MasterStack)).slot_at(g.x + g.width / 2, g.y + g.height / 2)
            == i
        );
    }
    auto master = f.arrange(4, area, tiling(LayoutStrategy::MasterStack)).split_at(500, 250, f.reach);
    REQUIRE(master);
    CHECK(master->index == 0);
    CHECK(master->horizontal());
    CHECK(master->extent == 970);
    auto stack = f.arrange(4, area, tiling(LayoutStrategy::MasterStack)).split_at(750, 339, f.reach);
    REQUIRE(stack);
    CHECK(stack->index == 1);
    CHECK_FALSE(stack->horizontal());
    CHECK_THAT(stack->ratio, Catch::Matchers::WithinAbs(1.0 / 3, 1e-12));
    CHECK_FALSE(f.arrange(4, area, tiling(LayoutStrategy::MasterStack)).split_at(100, 250, f.reach));
    CHECK_FALSE(f.arrange(4, area, tiling(LayoutStrategy::MasterStack)).split_at(500, -20, f.reach));
}

TEST_CASE("Saved ratios affect arrangement and hit testing consistently", "[layout]")
{
    LayoutFixture f;
    Geometry area{ 0, 0, 1000, 1000 };
    SplitRatioMap ratios{
        { 0, 0.7 },
        { 1, 0.3 }
    };
    auto slots = f.arrange(4, area, tiling(LayoutStrategy::MasterStack, ratios)).slots;
    CHECK(slots[0].width == 679);
    CHECK(slots[1].height == 291);
    auto hit = f.arrange(4, area, tiling(LayoutStrategy::MasterStack, ratios)).split_at(800, 307, f.reach);
    REQUIRE(hit);
    CHECK(hit->index == 1);
    CHECK(hit->ratio == 0.3);
    // The first stack split keeps its identity when a window is added.
    auto more = f.arrange(5, area, tiling(LayoutStrategy::MasterStack, ratios)).slots;
    CHECK(more[1] == slots[1]);
}

TEST_CASE("Large layouts have distinct resizable splits beyond the old path limit", "[layout]")
{
    LayoutFixture f;
    f.padding = 0;
    f.reach = 0;
    for (size_t count : { 34, 65, 258, 1000 })
    {
        CAPTURE(count);
        Geometry area{ 0, 0, 1000, 30000 };
        auto slots = f.arrange(count, area, tiling(LayoutStrategy::MasterStack)).slots;
        REQUIRE(slots.size() == count);
        for (size_t i = 1; i + 1 < count; ++i)
        {
            auto hit =
                f.arrange(count, area, tiling(LayoutStrategy::MasterStack)).split_at(750, slots[i].y + slots[i].height, f.reach);
            REQUIRE(hit);
            REQUIRE(hit->index == i);
            REQUIRE(slots[i].height > 0);
        }
        CHECK(slots.back().y + slots.back().height == 30000);
    }
}

TEST_CASE("Tiny workareas preserve nonzero window sizes", "[layout]")
{
    LayoutFixture f;
    auto slots = f.arrange(40, { 0, 0, 1, 1 }, tiling(LayoutStrategy::MasterStack)).slots;
    REQUIRE(slots.size() == 40);
    for (auto g : slots)
    {
        CHECK(g.width >= 1);
        CHECK(g.height >= 1);
    }
}

TEST_CASE("Extreme padding saturates instead of wrapping", "[layout][bounds]")
{
    LayoutFixture f;
    f.padding = 65535;
    auto slots = f.arrange(3, { 100, 100, 1000, 1000 }, tiling(LayoutStrategy::MasterStack)).slots;
    REQUIRE(slots.size() == 3);
    for (auto g : slots)
    {
        CHECK(g.x == 32767);
        CHECK(g.y == 32767);
        CHECK(g.width == 1);
        CHECK(g.height == 1);
    }
}
