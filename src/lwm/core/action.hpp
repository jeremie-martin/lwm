#pragma once

#include "lwm/core/types.hpp"
#include <string>
#include <variant>
#include <vector>

namespace lwm {

// Operations shared by bindings and IPC, with one executor. Each input surface
// exposes its own subset.
namespace action {

// Each tag gives its action a distinct type, with one optional argument.
template <typename Tag, typename T = std::monostate, auto... Defaults> struct Of
{
    T value{ Defaults... };
    bool operator==(Of const&) const = default;
};

using Kill = Of<struct KillTag>;
using ReloadConfig = Of<struct ReloadConfigTag>;
using Restart = Of<struct RestartTag, std::string>;          ///< Binary to exec; empty means the running one
using Spawn = Of<struct SpawnTag, std::vector<std::string>>; ///< argv
using ToggleFullscreen = Of<struct ToggleFullscreenTag>;
using ToggleFloat = Of<struct ToggleFloatTag>;
using FocusCycle = Of<struct FocusCycleTag, bool, true>; ///< Through recent windows; true steps to the next older one
using FocusWindow = Of<struct FocusWindowTag, uint32_t>;
using FocusMonitor = Of<struct FocusMonitorTag, int, 1>;   ///< Direction
using MoveToMonitor = Of<struct MoveToMonitorTag, int, 1>; ///< Direction
using SwitchWorkspace = Of<struct SwitchWorkspaceTag, size_t>;
using ToggleWorkspace = Of<struct ToggleWorkspaceTag>;
using CycleWorkspace = Of<struct CycleWorkspaceTag, int, 1>; ///< Step, with wraparound
using MoveToWorkspace = Of<struct MoveToWorkspaceTag, size_t>;
using SwapTile = Of<struct SwapTileTag, int, 1>; ///< Offset to the other tile, with wraparound
using SetLayout = Of<struct SetLayoutTag, LayoutStrategy, LayoutStrategy::MasterStack>;
using SetRatio = Of<struct SetRatioTag, double, 0.5>;
using AdjustRatio = Of<struct AdjustRatioTag, double>;
using ResetRatios = Of<struct ResetRatiosTag>;
using ScratchpadStash = Of<struct ScratchpadStashTag>;
using ScratchpadCycle = Of<struct ScratchpadCycleTag>;
using ScratchpadToggle = Of<struct ScratchpadToggleTag, std::string>;             ///< Name
using ScratchpadCancelLaunch = Of<struct ScratchpadCancelLaunchTag, std::string>; ///< Name
using NotifyAttention = Of<struct NotifyAttentionTag, uint32_t>;                  ///< Window

} // namespace action

using Action = std::variant<
    action::Kill,
    action::ReloadConfig,
    action::Restart,
    action::Spawn,
    action::ToggleFullscreen,
    action::ToggleFloat,
    action::FocusCycle,
    action::FocusWindow,
    action::FocusMonitor,
    action::MoveToMonitor,
    action::SwitchWorkspace,
    action::ToggleWorkspace,
    action::CycleWorkspace,
    action::MoveToWorkspace,
    action::SwapTile,
    action::SetLayout,
    action::SetRatio,
    action::AdjustRatio,
    action::ResetRatios,
    action::ScratchpadStash,
    action::ScratchpadCycle,
    action::ScratchpadToggle,
    action::ScratchpadCancelLaunch,
    action::NotifyAttention>;

} // namespace lwm
