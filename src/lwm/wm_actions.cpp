#include "lwm/core/overloaded.hpp"
#include "lwm/core/log.hpp"
#include "wm.hpp"

namespace lwm {

using Result = std::expected<void, std::string>;

// The one executor for key bindings and IPC. Success is silent; IPC callers
// read outcomes from the published state.
Result WindowManager::execute(Action const& action, std::string_view source, xcb_window_t active)
{
    using namespace lwm::action;
    size_t monitor = state_.focused_monitor();
    Result result;
    auto fail = [&](std::string message) { result = std::unexpected(std::move(message)); };
    auto on_active = [&](auto operation)
    {
        if (auto* client = state_.find(active))
            operation(*client);
        else
            fail("no active window");
    };
    auto navigate = [&](int direction, xcb_window_t move = XCB_NONE)
    {
        if (auto target = state_.navigate_monitor(direction, move))
        {
            auto [x, y] = *target;
            xcb_warp_pointer(
                conn_.get(),
                XCB_NONE,
                conn_.screen()->root,
                0,
                0,
                0,
                0,
                geometry_coordinate(x),
                geometry_coordinate(y)
            );
        }
    };
    Overloaded handlers{
        [&](Kill const&) { on_active([&](auto& c) { close_window(c.id); }); },
        [&](ReloadConfig const&) { result = reload_config(source); },
        [&](Restart const& restart)
        {
            // A restart never overrides another stop; losing the screen overrides it.
            if (stop_)
                return fail("lwm is stopping");
            LWM_LOG_INFO(
                "Restart requested: source={} binary={}",
                source,
                restart.value.empty() ? "current" : restart.value
            );
            restart_binary_ = restart.value;
            stop_ = RunResult::Restart;
        },
        [&](Spawn const& spawn)
        {
            if (!launch_program(spawn.value, source))
                return fail("launch failed");
        },
        [&](ToggleFullscreen const&) { on_active([&](auto& c) { state_.fullscreen(c.id, !c.fullscreen()); }); },
        [&](ToggleFloat const&) { on_active([&](auto& c) { state_.toggle_floating(c.id); }); },
        [&](FocusCycle const& cycle)
        {
            if (!state_.cycle_focus(cycle.value))
                return fail("no focus candidates");
        },
        [&](FocusWindow const& focus)
        {
            if (!state_.find(focus.value))
                return fail("unknown window");
            state_.focus(focus.value);
            if (state_.active_window() != focus.value)
                return fail("focus request refused");
        },
        [&](FocusMonitor const& focus) { navigate(focus.value); },
        [&](MoveToMonitor const& move) { on_active([&](auto& c) { navigate(move.value, c.id); }); },
        [&](SwitchWorkspace const& target)
        { result = state_.switch_workspace(monitor, target.value).transform([](bool) { }); },
        [&](ToggleWorkspace const&) { state_.toggle_workspace(); },
        [&](CycleWorkspace const& cycle) { state_.cycle_workspace(cycle.value); },
        [&](MoveToWorkspace const& target)
        { on_active([&](auto& c) { result = state_.relocate(c.id, c.monitor, target.value); }); },
        [&](SwapTile const& swap) { state_.swap_tile(swap.value); },
        [&](SetLayout const& layout) { state_.layout(monitor, layout.value); },
        [&](SetRatio const& ratio)
        {
            if (!state_.set_ratio(ratio.value))
            {
                auto const& layout = config().layout;
                return fail(
                    "ratio out of range [" + std::to_string(layout.min_ratio) + ", "
                    + std::to_string(layout.max_ratio()) + "]"
                );
            }
        },
        [&](AdjustRatio const& adjust) { state_.adjust_ratio(adjust.value); },
        [&](ResetRatios const&) { state_.reset_ratios(monitor); },
        [&](ScratchpadStash const&) { on_active([&](auto& c) { state_.stash(c.id); }); },
        [&](ScratchpadCycle const&) { state_.cycle_scratchpad_pool(); },
        // A pending launch begins only after process creation succeeds.
        [&](ScratchpadToggle const& toggle)
        {
            auto launch = state_.toggle_scratchpad(toggle.value);
            if (!launch)
                return fail(launch.error());
            if (*launch && !launch_program((*launch)->spawn, "scratchpad"))
                return fail("launch failed");
            if (*launch)
                state_.scratchpad_pending(toggle.value, true);
        },
        [&](ScratchpadCancelLaunch const& cancel)
        {
            if (!state_.named_scratchpad(cancel.value))
                return fail("unknown scratchpad: " + cancel.value);
            state_.scratchpad_pending(cancel.value, false);
        },
        [&](NotifyAttention const& attention)
        {
            if (!state_.find(attention.value))
                return fail("unknown window");
            state_.urgency(attention.value, &Urgency::wm, true);
        },
    };
    std::visit(handlers, action);
    return result;
}

} // namespace lwm
