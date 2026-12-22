// Scratchpads are named windows summoned to where the user is and dismissed again,
// launching or adopting them on demand. Dismissing uses iconic state; ordinary
// visibility remains derived.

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
    return std::ranges::contains(scratchpads_ | std::views::values, id, &Scratchpad::window);
}

void State::release_scratchpad(xcb_window_t id)
{
    std::erase_if(scratchpads_, [&](auto const& entry) { return entry.second.window == id; });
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

// A scratchpad floats at its configured size, whatever the user did to it before.
void State::summon(xcb_window_t id, ScratchpadConfig const& config)
{
    LWM_LOG_DEBUG("Summoning scratchpad '{}' window {:#x}", config.name, id);
    auto const& monitor = monitors_[focused_monitor_];
    auto area = working_area(monitor);
    auto width = geometry_extent(static_cast<int64_t>(area.width * config.width));
    auto height = geometry_extent(static_cast<int64_t>(area.height * config.height));
    floating(id, true);
    geometry(id, floating::place_floating(area, width, height, std::nullopt));
    relocate(id, focused_monitor_, monitor.current_workspace).value();
    edit(id).summoned = next_claim_++;
    activate(id);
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
        auto const& client = require(it->second.window);
        if (client.monitor != focused_monitor_ || !visible(client))
            summon(client.id, *config);
        else if (client.id != active_window_ && accepts_focus(client))
            focus(client.id);
        else // Active, or shown and refusing focus.
            iconic(client.id, true);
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
        summon(open->id, *config);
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
        summon(id, *config);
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
