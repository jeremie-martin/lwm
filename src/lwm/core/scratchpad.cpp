// Named slots and the generic pool are the only scratchpad membership records.
// Explicit hiding uses iconic state; ordinary visibility remains derived.

#include "state.hpp"
#include "floating.hpp"
#include "log.hpp"
#include <algorithm>

namespace lwm {

NamedScratchpad const* State::named_scratchpad(std::string_view name) const { return slot(name); }

NamedScratchpad const* State::scratchpad_claim(xcb_window_t id) const
{
    if (id == XCB_NONE)
        return nullptr;
    auto it = std::ranges::find(named_scratchpads_, id, &NamedScratchpad::claimed_window);
    return it == named_scratchpads_.end() ? nullptr : &*it;
}

bool State::pooled(xcb_window_t id) const { return std::ranges::contains(scratchpad_pool_, id); }

void State::release_scratchpad(xcb_window_t id)
{
    for (auto& slot : named_scratchpads_)
        if (slot.claimed_window() == id)
            slot.window = XCB_NONE;
    std::erase(scratchpad_pool_, id);
}

// Surviving names keep claims and pending launches; removed names release
// their windows and deiconify them; workspace/fullscreen visibility still applies.
void State::reconcile_scratchpads()
{
    auto const& configs = config_.scratchpads;
    std::vector<NamedScratchpad> slots;
    for (auto const& config : configs)
    {
        auto const* existing = named_scratchpad(config.name);
        slots.push_back(existing ? *existing : NamedScratchpad{ config.name });
    }
    for (auto const& slot : std::exchange(named_scratchpads_, std::move(slots)))
        if (slot.claimed_window() != XCB_NONE && !named_scratchpad(slot.name))
            iconic(slot.claimed_window(), false);
}

bool State::pool_scratchpad(xcb_window_t id)
{
    if (is_scratchpad(id))
        return false;
    mutated();
    scratchpad_pool_.push_back(id);
    return true;
}

void State::stash(xcb_window_t id)
{
    auto const& client = require(id);
    if (client.fullscreen() || client.iconic || drag_ || !pool_scratchpad(id))
        return;
    LWM_LOG_DEBUG("Stashing window {:#x} to scratchpad pool", id);
    iconic(id, true);
}

// A named slot supplies its own size. Pooled clients keep their mode and
// floating offset within the workarea.
void State::show_scratchpad(xcb_window_t id, ScratchpadConfig const* config)
{
    auto const& monitor = monitors_[focused_monitor_];
    if (config)
    {
        LWM_LOG_DEBUG("Showing named scratchpad '{}' window {:#x}", config->name, id);
        floating(id, true);
        auto area = working_area(monitor);
        auto width = geometry_extent(static_cast<int64_t>(area.width * config->width));
        auto height = geometry_extent(static_cast<int64_t>(area.height * config->height));
        geometry(id, floating::place_floating(area, width, height, std::nullopt));
    }
    else
        LWM_LOG_DEBUG("Showing pool scratchpad window {:#x}", id);
    auto policy = config ? RelocationGeometry::Preserve : RelocationGeometry::Translate;
    relocate(id, focused_monitor_, monitor.current_workspace, policy).value();
    activate(id);
}

// Only hiding advances the pool. A shown client that refuses focus hides
// on the next toggle just like the active client.
bool State::toggle_claim(xcb_window_t id, ScratchpadConfig const* config)
{
    auto const& client = require(id);
    if (client.monitor != focused_monitor_ || !visible(client))
        show_scratchpad(id, config);
    else if (id != active_window_ && accepts_focus(client))
        focus(id);
    else
    {
        iconic(id, true);
        return true;
    }
    return false;
}

// Pool order owns selection, independently of workspace visibility or hiding.
// The back is the recall target: cycling an active target hides it and rotates
// the next member, keeping every member in rotation, to the back.
void State::cycle_scratchpad_pool()
{
    if (scratchpad_pool_.empty())
        return;
    if (toggle_claim(scratchpad_pool_.back()) && scratchpad_pool_.size() > 1)
    {
        std::ranges::rotate(scratchpad_pool_, scratchpad_pool_.end() - 1);
        show_scratchpad(scratchpad_pool_.back());
    }
}

void State::scratchpad_pending(std::string_view name, bool pending)
{
    auto* slot = this->slot(name);
    if (!slot || slot->claimed_window() != XCB_NONE)
        return;
    assign(slot->window, pending ? std::nullopt : std::optional<xcb_window_t>{ XCB_NONE });
}

// The first unclaimed scratchpad whose matcher accepts the client claims it; a
// pending launch claims its window before an empty slot listed earlier.
ScratchpadConfig const* State::match_scratchpad(Client const& client, bool pending_only) const
{
    ScratchpadConfig const* empty = nullptr;
    for (auto const& [config, slot] : std::views::zip(config_.scratchpads, named_scratchpads_))
    {
        if (slot.claimed_window() || (pending_only && !slot.pending_launch()) || !config.match.matches(client))
            continue;
        if (slot.pending_launch())
            return &config;
        if (!empty)
            empty = &config;
    }
    return empty;
}

// A returned configuration asks the adapter to launch; pending begins only after spawn succeeds.
std::expected<ScratchpadConfig const*, std::string> State::toggle_scratchpad(std::string_view name)
{
    auto const* slot = named_scratchpad(name);
    if (!slot)
        return std::unexpected("unknown scratchpad: " + std::string(name));
    auto const& config = *std::ranges::find(config_.scratchpads, name, &ScratchpadConfig::name);
    auto window = slot->claimed_window();
    if (window == XCB_NONE)
        return slot->pending_launch() ? nullptr : &config;
    toggle_claim(window, &config);
    return nullptr;
}

// Pending launches show their window; an unrequested live match starts hidden.
void State::claim_scratchpad(xcb_window_t id, ScratchpadConfig const& config)
{
    auto* slot = this->slot(config.name);
    if (!slot || slot->claimed_window() != XCB_NONE || !find(id))
        return;
    bool requested = slot->pending_launch();
    mutated();
    release_scratchpad(id);
    slot->window = id;
    if (requested)
        show_scratchpad(id, &config);
    else
        iconic(id, true);
}

bool State::claim_pending_scratchpad(xcb_window_t id)
{
    if (is_scratchpad(id))
        return false;
    auto const* config = match_scratchpad(require(id), true);
    if (!config)
        return false;
    claim_scratchpad(id, *config);
    return true;
}

} // namespace lwm
