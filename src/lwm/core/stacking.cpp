#include "lwm/core/stacking.hpp"
#include "lwm/core/classification.hpp"
#include <algorithm>
#include <compare>
#include <unordered_map>
#include <unordered_set>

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
// total order.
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
    for (auto const& [client, presentation] : clients)
    {
        bool visible = presentation.has_value();
        auto layer = !visible && state.in_view(*client) ? Tier::Below : tier(*client);
        // A visible scratchpad shares the tier of the fullscreen window it was summoned over.
        if (visible && client->summoned && state.fullscreen_owner(client->monitor) != XCB_NONE)
            layer = Tier::Fullscreen;
        bool floating = !client->tiled();
        xcb_window_t parent = visible && floating ? client->transient_for : XCB_NONE;
        ranks.push_back(
            { visible, layer, floating, client->id == state.active_window(), client->order, client->id, parent }
        );
    }
    std::ranges::sort(ranks);

    // A floating window that ranks below its visible parent waits, then goes directly
    // above it. State keeps parents acyclic, so every wait ends.
    std::unordered_set<xcb_window_t> unplaced;
    for (auto const& rank : ranks)
        if (rank.visible)
            unplaced.insert(rank.id);
    std::unordered_map<xcb_window_t, std::vector<xcb_window_t>> waiting;
    std::vector<xcb_window_t> result;
    result.reserve(ranks.size());
    auto place = [&](this auto const& self, xcb_window_t window) -> void
    {
        result.push_back(window);
        unplaced.erase(window);
        if (auto children = waiting.extract(window))
            for (auto child : children.mapped()) self(child);
    };
    for (auto const& rank : ranks)
        if (unplaced.contains(rank.parent))
            waiting[rank.parent].push_back(rank.id);
        else
            place(rank.id);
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
