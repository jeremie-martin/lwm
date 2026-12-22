#pragma once

#include "lwm/core/action.hpp"
#include "lwm/core/types.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <regex>
#include <string>
#include <vector>

namespace lwm {

// Configuration owns the compiled patterns used by rules and scratchpads.
struct WindowMatcher
{
    std::optional<std::regex> class_regex;
    std::optional<std::regex> instance_regex;
    std::optional<std::regex> title_regex;

    bool empty() const { return !class_regex && !instance_regex && !title_regex; }
    bool matches(WindowProperties const& window) const
    {
        return (!class_regex || std::regex_match(window.wm_class, *class_regex))
            && (!instance_regex || std::regex_match(window.wm_class_name, *instance_regex))
            && (!title_regex || std::regex_match(window.name, *title_regex));
    }
};

struct WindowRuleConfig
{
    // All specified criteria must match.
    WindowMatcher match;
    std::optional<WindowType> type;
    std::optional<bool> transient;
    RuleActions actions;

    bool matches(Client const& client) const
    {
        return match.matches(client) && type.value_or(client.type) == client.type
            && transient.value_or(client.transient_for != XCB_NONE) == (client.transient_for != XCB_NONE);
    }
};

// Num Lock and Caps Lock never affect bindings: matching strips them, and
// grabs cover each combination of them.
constexpr uint16_t kIgnoredModifiers = XCB_MOD_MASK_2 | XCB_MOD_MASK_LOCK;
constexpr uint16_t kIgnoredModifierCombinations[] = { 0, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK, kIgnoredModifiers };
constexpr uint16_t binding_modifiers(uint16_t state)
{
    return state & (XCB_MOD_MASK_SHIFT | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1
                    | XCB_MOD_MASK_3 | XCB_MOD_MASK_4 | XCB_MOD_MASK_5);
}

using KeyBinding = std::pair<uint16_t, xcb_keysym_t>; ///< Modifiers and keysym
using ButtonBinding = std::pair<uint16_t, uint8_t>;   ///< Modifiers and button number

// Mouse bindings grip the window under the pointer, or run an action after
// focusing that window.
enum class MouseGrip
{
    Move,
    Resize
};
using MouseAction = std::variant<MouseGrip, Action>;

struct AppearanceConfig
{
    uint32_t padding = 10;
    uint32_t border_width = 2;
    uint32_t border_color = 0xFF0000;
    uint32_t urgent_border_color = 0xFFA500;
};

struct FocusConfig
{
    bool warp_cursor_on_monitor_change = false;
};

struct LayoutConfig
{
    LayoutStrategy strategy = LayoutStrategy::MasterStack;
    double default_ratio = 0.5;
    double min_ratio = 0.1;
    // Split ratios stay within [min_ratio, 1 - min_ratio]. Ratios are decimal settings:
    // the bound rounds away the binary subtraction error, so 0.67 fits beside 0.33.
    double max_ratio() const { return std::round((1.0 - min_ratio) * 1e12) / 1e12; }
    bool accepts_ratio(double ratio) const { return ratio >= min_ratio && ratio <= max_ratio(); }
    double clamp_ratio(double ratio) const { return std::clamp(ratio, min_ratio, max_ratio()); }
    uint32_t resize_grab_threshold = 8; // pixels from split border to trigger resize
};

struct ScratchpadConfig
{
    std::string name;
    std::vector<std::string> spawn;
    WindowMatcher match;
    double width = 0.8; ///< Fraction of monitor working area
    double height = 0.7;

    // The main window it names, not the splash screen or dialogs that share its class.
    bool accepts(WindowProperties const& window) const
    {
        return match.matches(window) && window.transient_for == XCB_NONE && window.type != WindowType::Splash;
    }
};

struct Config
{
    AppearanceConfig appearance;
    LayoutConfig layout;
    FocusConfig focus;
    std::vector<std::string> workspaces = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "10" }; ///< Names; the count
    std::map<KeyBinding, Action> keybinds;
    std::map<ButtonBinding, MouseAction> mousebinds;
    std::vector<WindowRuleConfig> rules;
    std::vector<ScratchpadConfig> scratchpads;
};

using ConfigLoadResult = std::expected<Config, std::string>;

// Startup accepts an absent implicit file as defaults; a required path must name a file.
ConfigLoadResult load_config(std::string const& path, bool required);
Config default_config();

} // namespace lwm
