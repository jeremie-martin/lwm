// Scratchpads are windows summoned to where the user is and dismissed again: by name,
// launching or adopting them on demand, or from the pool of stashed windows. Dismissing
// uses iconic state; ordinary visibility remains derived.

#include "state.hpp"
#include "floating.hpp"
#include "log.hpp"
#include <algorithm>

namespace lwm {

namespace {
// How long a launch may take before toggling launches again. Held keys repeat, so
// every press cannot launch.
constexpr int64_t kLaunchPatience = 5000;
}

bool State::is_scratchpad(xcb_window_t id) const
{
    return std::ranges::contains(scratchpads_ | std::views::values, id, &Scratchpad::window)
        || std::ranges::contains(scratchpad_pool_, id);
}

void State::release_scratchpad(xcb_window_t id)
{
    std::erase_if(scratchpads_, [&](auto const& entry) { return entry.second.window == id; });
    std::erase(scratchpad_pool_, id);
}

// Removed names release their windows and show them again; workspace and fullscreen
// visibility still apply.
void State::reconcile_scratchpads()
{
    std::erase_if(
        scratchpads_,
        [&](auto const& entry)
        {
            auto const& [name, scratchpad] = entry;
            if (std::ranges::contains(config_.scratchpads, name, &ScratchpadConfig::name))
                return false;
            if (scratchpad.window != XCB_NONE)
                iconic(scratchpad.window, false);
            return true;
        }
    );
}

void State::stash(xcb_window_t id)
{
    LWM_LOG_DEBUG("Stashing window {:#x}", id);
    mutated();
    if (!std::ranges::contains(scratchpads_ | std::views::values, id, &Scratchpad::window))
    {
        std::erase(scratchpad_pool_, id);
        scratchpad_pool_.push_back(id);
    }
    iconic(id, true);
}

// A named scratchpad supplies its own size. Pooled clients keep their mode and floating
// offset within the workarea.
void State::summon(xcb_window_t id, ScratchpadConfig const* config)
{
    LWM_LOG_DEBUG("Summoning scratchpad '{}' window {:#x}", config ? config->name : "", id);
    auto const& monitor = monitors_[focused_monitor_];
    if (config)
    {
        floating(id, true);
        auto area = working_area(monitor);
        auto width = geometry_extent(static_cast<int64_t>(area.width * config->width));
        auto height = geometry_extent(static_cast<int64_t>(area.height * config->height));
        geometry(id, floating::place_floating(area, width, height, std::nullopt));
    }
    auto policy = config ? RelocationGeometry::Preserve : RelocationGeometry::Translate;
    relocate(id, focused_monitor_, monitor.current_workspace, policy).value();
    edit(id).summoned = next_claim_++;
    activate(id);
}

// Returns whether it dismissed the window. A shown client that refuses focus is
// dismissed like the active one.
bool State::toggle_summoned(xcb_window_t id, ScratchpadConfig const* config)
{
    auto const& client = require(id);
    if (client.monitor != focused_monitor_ || !visible(client))
        summon(id, config);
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
    if (toggle_summoned(scratchpad_pool_.back()) && scratchpad_pool_.size() > 1)
    {
        std::ranges::rotate(scratchpad_pool_, scratchpad_pool_.end() - 1);
        summon(scratchpad_pool_.back());
    }
}

// The first scratchpad without a window whose matcher accepts the client; one waiting
// for its launch goes before an unused one listed earlier.
ScratchpadConfig const* State::match_scratchpad(Client const& client, bool waiting_only) const
{
    ScratchpadConfig const* unused = nullptr;
    for (auto const& config : config_.scratchpads)
    {
        auto it = scratchpads_.find(config.name);
        bool waiting = it != scratchpads_.end();
        if ((waiting && it->second.window != XCB_NONE) || (waiting_only && !waiting) || !config.match.matches(client))
            continue;
        if (waiting)
            return &config;
        if (!unused)
            unused = &config;
    }
    return unused;
}

std::expected<ScratchpadConfig const*, std::string> State::toggle_scratchpad(std::string_view name, int64_t now)
{
    auto config = std::ranges::find(config_.scratchpads, name, &ScratchpadConfig::name);
    if (config == config_.scratchpads.end())
        return std::unexpected("unknown scratchpad: " + std::string(name));
    auto it = scratchpads_.find(name);
    if (it != scratchpads_.end() && it->second.window != XCB_NONE)
    {
        toggle_summoned(it->second.window, &*config);
        return nullptr;
    }
    // A matching window that is already open, the most recently used one, saves a launch.
    Client const* open = nullptr;
    for (auto const* client : clients_by_order())
        if ((!open || client->mru_order > open->mru_order) && !is_scratchpad(client->id) && config->match.matches(*client))
            open = client;
    if (open)
    {
        scratchpads_[config->name].window = open->id;
        summon(open->id, &*config);
        return nullptr;
    }
    bool patient = it != scratchpads_.end() && now - it->second.launched < kLaunchPatience;
    return patient ? nullptr : &*config;
}

void State::scratchpad_launched(std::string const& name, int64_t now) { assign(scratchpads_[name].launched, now); }

// A window that was waited for is summoned; an unrequested one starts dismissed.
void State::claim_scratchpad(xcb_window_t id, std::string const& name)
{
    auto config = std::ranges::find(config_.scratchpads, name, &ScratchpadConfig::name);
    mutated();
    release_scratchpad(id);
    auto [it, unrequested] = scratchpads_.try_emplace(name);
    it->second.window = id;
    if (unrequested)
        iconic(id, true);
    else
        summon(id, &*config);
}

bool State::claim_waiting_scratchpad(xcb_window_t id)
{
    if (is_scratchpad(id))
        return false;
    auto const* config = match_scratchpad(require(id), true);
    if (config)
        claim_scratchpad(id, config->name);
    return config;
}

} // namespace lwm
