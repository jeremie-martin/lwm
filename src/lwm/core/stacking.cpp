#include "lwm/core/stacking.hpp"
#include "lwm/core/classification.hpp"
#include <unordered_map>
#include <algorithm>
#include <queue>
#include <functional>
#include <tuple>

namespace lwm::stacking {
namespace {
enum class Tier
{
    Desktop,
    Below,
    Normal,
    Above,
    Fullscreen
};

struct Entry
{
    xcb_window_t id;
    bool visible;
    Tier tier;
    bool floating;
    uint64_t order;
    xcb_window_t transient_for;
};
}

std::vector<xcb_window_t> compute_order(State const& state, State::FullscreenVisibility const& fullscreen)
{
    xcb_window_t active = state.active_window();
    std::vector<Entry> ranked;
    ranked.reserve(state.clients().size() + state.fixtures().size());
    std::vector<xcb_window_t> result;
    result.reserve(ranked.capacity());
    for (auto const& [id, fixture] : state.fixtures())
        ranked.push_back({ id,
                           true,
                           fixture.role == WindowRole::Desktop ? Tier::Desktop : Tier::Above,
                           false,
                           fixture.order,
                           XCB_NONE });
    bool has_transients = false;
    for (auto const& [id, client] : state.clients())
    {
        bool in_view = state.in_view(client);
        bool suppressed = in_view && fullscreen.suppressed(client);
        auto layer = effective_layer(client);
        Tier tier = suppressed        ? Tier::Below
            : client.fullscreen()       ? Tier::Fullscreen
            : layer == LayerHint::Above ? Tier::Above
            : layer == LayerHint::Below ? Tier::Below
                                        : Tier::Normal;
        bool floating = !client.tiled();
        bool visible = in_view && !suppressed;
        has_transients |= visible && floating && client.transient_for != XCB_NONE;
        ranked.push_back({ id, visible, tier, floating, client.order, client.transient_for });
    }
    auto key = [active](Entry const& value)
    { return std::tuple{ value.visible, value.tier, value.floating, value.id == active, value.order, value.id }; };
    std::ranges::sort(ranked, {}, key);
    if (!has_transients)
    {
        for (auto const& value : ranked) result.push_back(value.id);
        return result;
    }

    // Each client has at most one parent. Indices retain base stacking priority.
    size_t const none = ranked.size();
    struct Links
    {
        size_t parent, child, sibling, visited;
    };
    std::vector<Links> links(ranked.size(), { none, none, none, none });
    std::unordered_map<xcb_window_t, size_t> positions;
    positions.reserve(ranked.size());
    for (size_t i = 0; i < ranked.size(); ++i) positions.emplace(ranked[i].id, i);
    for (size_t i = 0; i < ranked.size(); ++i)
    {
        auto const& value = ranked[i];
        auto parent = positions.find(value.transient_for);
        if (value.visible && value.floating && parent != positions.end() && ranked[parent->second].visible)
            links[i].parent = parent->second;
    }
    // Functional graph: each node has at most one parent. A walk marked with
    // its starting index detects only its own cycle; previous walks are done.
    // Cut one edge per cycle before ordering so unrelated tiers retain priority.
    for (size_t start = 0; start < links.size(); ++start)
    {
        size_t node = start;
        while (node != none && links[node].visited == none)
        {
            links[node].visited = start;
            node = links[node].parent;
        }
        if (node == none || links[node].visited != start)
            continue;
        size_t cut = node;
        for (size_t i = links[node].parent; i != node; i = links[i].parent) cut = std::min(cut, i);
        links[cut].parent = none;
    }
    std::vector<size_t> ready;
    ready.reserve(ranked.size());
    for (size_t i = 0; i < links.size(); ++i)
    {
        size_t parent = links[i].parent;
        if (parent == none)
            ready.push_back(i);
        else
        {
            links[i].sibling = links[parent].child;
            links[parent].child = i;
        }
    }
    std::priority_queue lowest(std::greater<>{ }, std::move(ready));
    while (!lowest.empty())
    {
        size_t current = lowest.top();
        lowest.pop();
        result.push_back(ranked[current].id);
        for (size_t child = links[current].child; child != none; child = links[child].sibling) lowest.push(child);
    }
    return result;
}

// Keep a longest subsequence already in server order. Each other
// managed window needs one move; unrelated root children are not reordered.
std::vector<StackMove>
plan_moves(std::span<xcb_window_t const> server_order, std::span<xcb_window_t const> desired_order)
{
    // The common unchanged order is a subsequence of the root children. Check
    // it before allocating lookup tables; unrelated children need no handling.
    size_t matched = 0;
    for (auto window : server_order)
        if (matched < desired_order.size() && window == desired_order[matched])
            ++matched;
    if (matched == desired_order.size())
        return { };

    std::unordered_map<xcb_window_t, size_t> positions;
    positions.reserve(server_order.size());
    for (size_t i = 0; i < server_order.size(); ++i) positions.emplace(server_order[i], i);
    // A client may have disappeared since policy was computed. Server
    // positions identify the survivors and also serve as their sorting keys.
    std::vector<size_t> ranks;
    ranks.reserve(desired_order.size());
    for (auto window : desired_order)
        if (auto found = positions.find(window); found != positions.end())
            ranks.push_back(found->second);
    if (std::ranges::is_sorted(ranks))
        return { };

    // tails[n] indexes the smallest final rank for a subsequence of length n+1.
    std::vector<size_t> tails, previous(ranks.size());
    for (size_t i = 0; i < ranks.size(); ++i)
    {
        auto tail = std::ranges::lower_bound(tails, ranks[i], {}, [&](size_t index) { return ranks[index]; });
        if (tail != tails.begin())
            previous[i] = *(tail - 1);
        if (tail == tails.end())
            tails.push_back(i);
        else
            *tail = i;
    }
    // Reconstruct the retained indices in place, then move only the gaps.
    for (size_t i = tails.size() - 1; i > 0; --i) tails[i - 1] = previous[tails[i]];
    auto window = [&](size_t i) { return server_order[ranks[i]]; };
    std::vector<StackMove> moves;
    moves.reserve(ranks.size() - tails.size());
    auto keep = tails.begin();
    for (size_t i = 0; i < ranks.size(); ++i)
        if (keep != tails.end() && *keep == i)
            ++keep;
        else
        {
            auto sibling = window(i ? i - 1 : tails.front());
            moves.push_back({ window(i), sibling, i ? XCB_STACK_MODE_ABOVE : XCB_STACK_MODE_BELOW });
        }
    return moves;
}

} // namespace lwm::stacking
