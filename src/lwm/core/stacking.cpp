#include "lwm/core/stacking.hpp"
#include "lwm/core/classification.hpp"
#include <algorithm>
#include <compare>
#include <queue>
#include <unordered_map>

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

// Registration ranks are unique across clients and fixtures, so this is a
// total order. A transient constraint can delay a window but never promote it.
struct Rank
{
    bool visible;
    Tier tier;
    bool floating;
    bool active;
    uint64_t order;
    xcb_window_t id;
    xcb_window_t parent = XCB_NONE;
    auto operator<=>(Rank const&) const = default;
};

Tier tier(Client const& client)
{
    if (client.fullscreen())
        return Tier::Fullscreen;
    auto layer = effective_layer(client);
    return layer == LayerHint::Above ? Tier::Above : layer == LayerHint::Below ? Tier::Below : Tier::Normal;
}
}

std::vector<xcb_window_t> compute_order(State const& state, std::span<State::Projected const> clients)
{
    std::vector<Rank> ranks;
    ranks.reserve(clients.size() + state.fixtures().size());
    for (auto const& [id, fixture] : state.fixtures())
    {
        auto layer = fixture.role == WindowRole::Desktop ? Tier::Desktop : Tier::Above;
        ranks.push_back({ true, layer, false, false, fixture.order, id });
    }
    bool constrained = false;
    for (auto const& [client, presentation] : clients)
    {
        bool visible = presentation.has_value();
        auto layer = !visible && state.in_view(*client) ? Tier::Below : tier(*client);
        bool floating = !client->tiled();
        xcb_window_t parent = visible && floating ? client->transient_for : XCB_NONE;
        constrained |= parent != XCB_NONE;
        ranks.push_back(
            { visible, layer, floating, client->id == state.active_window(), client->order, client->id, parent }
        );
    }
    if (!constrained)
    {
        std::ranges::sort(ranks);
        return std::ranges::to<std::vector>(ranks | std::views::transform(&Rank::id));
    }

    // Only visible windows participate in parent constraints. A walk that
    // encounters its own mark frees the lowest-ranked member of that cycle.
    struct Node
    {
        Rank const* rank;
        Node* parent = nullptr;
        Node* visited = nullptr;
        Node* child = nullptr;
        Node* sibling = nullptr;
    };
    std::vector<Node> nodes;
    nodes.reserve(ranks.size());
    std::unordered_map<xcb_window_t, Node*> visible;
    visible.reserve(ranks.size());
    for (auto const& rank : ranks)
    {
        auto& node = nodes.emplace_back(&rank);
        if (rank.visible)
            visible.emplace(rank.id, &node);
    }
    for (auto& node : nodes)
        if (auto it = visible.find(node.rank->parent); it != visible.end())
            node.parent = it->second;
    for (auto& start : nodes)
    {
        auto* node = &start;
        while (node && !node->visited)
        {
            node->visited = &start;
            node = node->parent;
        }
        if (!node || node->visited != &start)
            continue;
        auto* cut = node;
        for (auto* p = node->parent; p != node; p = p->parent)
            if (*p->rank < *cut->rank)
                cut = p;
        cut->parent = nullptr;
    }
    auto later = [](Node const* a, Node const* b) { return *a->rank > *b->rank; };
    std::priority_queue<Node*, std::vector<Node*>, decltype(later)> lowest;
    for (auto& node : nodes)
        if (node.parent)
            node.sibling = std::exchange(node.parent->child, &node);
        else
            lowest.push(&node);

    std::vector<xcb_window_t> result;
    result.reserve(nodes.size());
    while (!lowest.empty())
    {
        auto* node = lowest.top();
        lowest.pop();
        result.push_back(node->rank->id);
        for (auto* child = node->child; child; child = child->sibling) lowest.push(child);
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
