#include "config.hpp"
#include "lwm/core/command.hpp"
#include "lwm/core/overloaded.hpp"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
// Xlib defines stacking-mode macros that collide with LayerHint enumerators.
#undef Above
#undef Below
#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <rfl/DefaultIfMissing.hpp>
#include <rfl/Flatten.hpp>
#include <rfl/Literal.hpp>
#include <rfl/NoExtraFields.hpp>
#include <rfl/Rename.hpp>
#include <rfl/Validator.hpp>
#include <rfl/comparisons.hpp>
#include <rfl/toml/read.hpp>
#include <stdexcept>
#include <string_view>

namespace lwm {
namespace {

// Only the input schema knows about reflect-cpp. Runtime Config contains resolved
// actions and matchers, never TOML nodes or library-specific wrapper types.
namespace schema {

// Validate in TOML's signed representation, before narrowing to runtime types.
template <int64_t Min, int64_t Max> using Integer = rfl::Validator<int64_t, rfl::Minimum<Min>, rfl::Maximum<Max>>;
template <int64_t Min, int64_t Max> using OptionalInteger = std::optional<Integer<Min, Max>>;
using Text = std::optional<std::string>;
using Flag = std::optional<bool>;

struct Appearance
{
    OptionalInteger<0, 65535> padding, border_width;
    OptionalInteger<0, 4294967295> border_color, urgent_border_color;
};
struct Layout
{
    Text strategy;
    std::optional<double> default_ratio, min_ratio;
    OptionalInteger<1, 100> resize_grab_threshold;
};
struct Workspaces
{
    std::vector<std::string> names; ///< The list is the workspace count
};
using Argv = std::vector<std::string>;
struct Match
{
    rfl::Rename<"class", Text> class_name;
    Text instance, title;
};
struct RuleMatch
{
    rfl::Flatten<Match> patterns;
    // Only these types become clients; docks, desktops and popups are never ruled.
    std::optional<rfl::Literal<"normal", "dialog", "utility", "toolbar", "menu", "splash">> type;
    Flag transient;
};
struct Size
{
    std::optional<double> width, height;
};
struct Scratchpad
{
    std::string name;
    Argv spawn;
    Match match;
    std::optional<Size> size;
};
struct Geometry
{
    OptionalInteger<-32768, 32767> x, y;
    OptionalInteger<1, 65535> width, height;
};
struct RuleActions
{
    Flag floating, fullscreen, sticky, skip_taskbar, skip_pager, borderless;
    std::optional<std::variant<Integer<0, 65534>, std::string>> workspace;
    std::optional<std::variant<Integer<0, 2147483647>, std::string>> monitor;
    std::optional<rfl::Literal<"normal", "above", "below">> layer;
    std::optional<Geometry> geometry;
};
struct Rule
{
    std::optional<RuleMatch> match;
    RuleActions apply;
};
// Command text as lwmctl takes it, or the argv of a process to launch.
using BindAction = std::variant<std::string, Argv>;
// One keyboard layout's workspace keys: modifier+key N switches to or moves to workspace N.
struct WorkspaceKeys
{
    rfl::Rename<"switch", Text> switch_mod;
    Text move;
    std::vector<std::string> keys;
};
struct Config
{
    Appearance appearance;
    Layout layout;
    FocusConfig focus;
    std::optional<Workspaces> workspaces;
    std::vector<Scratchpad> scratchpads;
    std::map<std::string, BindAction> binds;
    std::vector<WorkspaceKeys> workspace_keys;
    std::map<std::string, BindAction> mousebinds;
    std::vector<Rule> rules;
};

} // namespace schema

template <typename T, typename Value> void assign(std::optional<Value> const& input, T& output)
{
    if (input)
        output = static_cast<T>(input->value());
}

void require(bool valid, std::string const& message)
{
    if (!valid)
        throw std::runtime_error(message);
}

// Names the entry an error belongs to; parsers report only what is wrong with it.
template <typename Parse> auto within(std::string const& context, Parse parse)
{
    try
    {
        return parse();
    }
    catch (std::exception const& error)
    {
        throw std::runtime_error(context + ": " + error.what());
    }
}

uint16_t parse_modifiers(std::string_view text)
{
    static std::map<std::string_view, uint16_t> const masks{
        {   "super",       XCB_MOD_MASK_4 },
        {   "shift",   XCB_MOD_MASK_SHIFT },
        {    "ctrl", XCB_MOD_MASK_CONTROL },
        { "control", XCB_MOD_MASK_CONTROL },
        {     "alt",       XCB_MOD_MASK_1 },
    };
    uint16_t result = 0;
    for (auto part : text | std::views::split('+'))
    {
        std::string token(std::string_view{ part });
        auto mask = masks.find(token);
        require(mask != masks.end(), "unknown or empty modifier '" + token + "'");
        require(!(result & mask->second), "repeated modifier '" + token + "'");
        result |= mask->second;
    }
    return result;
}

xcb_keysym_t parse_keysym(std::string const& key)
{
    require(!key.contains('\0'), "key names must not contain NUL");
    auto symbol = XStringToKeysym(key.c_str());
    require(symbol != NoSymbol, "unknown key '" + key + "'");
    KeySym lower, upper;
    XConvertCase(symbol, &lower, &upper);
    return static_cast<xcb_keysym_t>(lower);
}

uint8_t parse_button(std::string const& text)
{
    uint8_t button = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), button);
    require(
        error == std::errc{ } && end == text.data() + text.size() && button,
        "must end with a button number 1..255"
    );
    return button;
}

// "mod+mod+KEY": the modifiers and the final component.
std::pair<uint16_t, std::string> parse_combo(std::string const& combo)
{
    auto separator = combo.rfind('+');
    if (separator == combo.npos)
        return { 0, combo };
    require(separator != 0, "empty modifier");
    return { parse_modifiers(std::string_view(combo).substr(0, separator)), combo.substr(separator + 1) };
}

WindowMatcher parse_matchers(schema::Match const& input)
{
    auto pattern = [](char const* key, schema::Text const& text) -> std::optional<std::regex>
    {
        if (!text)
            return std::nullopt;
        require(!text->empty(), std::string(key) + " must not be empty");
        return within(
            std::string(key) + " has invalid regex",
            [&] { return std::regex("^(?:" + *text + ")$", std::regex::ECMAScript | std::regex::optimize); }
        );
    };
    return { pattern("class", input.class_name.value()),
             pattern("instance", input.instance),
             pattern("title", input.title) };
}

schema::Argv const& launch_argv(schema::Argv const& argv)
{
    require(!argv.empty() && !argv.front().empty(), "launch command must start with a nonempty executable");
    for (auto const& argument : argv) require(!argument.contains('\0'), "launch command must not contain NUL");
    return argv;
}

// References are resolved while loading; execution still checks live state.
size_t parse_workspace_index(size_t index, Config const& config)
{
    auto count = config.workspaces.size();
    require(index < count, "workspace index must be in range 0.." + std::to_string(count - 1));
    return index;
}

void require_scratchpad(std::string const& name, Config const& config)
{
    require(
        std::ranges::contains(config.scratchpads, name, &ScratchpadConfig::name),
        "unknown scratchpad '" + name + "'"
    );
}

void require_ratio(double value, LayoutConfig const& layout)
{
    require(layout.accepts_ratio(value), "ratio must respect min_ratio bounds");
}

Action parse_binding(schema::BindAction const& input, Config const& config)
{
    if (auto const* argv = std::get_if<schema::Argv>(&input))
        return action::Spawn{ launch_argv(*argv) };
    auto request = command::parse_command(std::get<std::string>(input));
    require(request.has_value(), request ? "" : request.error());
    auto* operation = std::get_if<Action>(&*request);
    require(operation, "must be an operation, not a query");
    std::visit(
        Overloaded{ [&](action::SwitchWorkspace const& a) { parse_workspace_index(a.value, config); },
                    [&](action::MoveToWorkspace const& a) { parse_workspace_index(a.value, config); },
                    [&](action::SetRatio const& a) { require_ratio(a.value, config.layout); },
                    [&](action::ScratchpadToggle const& a) { require_scratchpad(a.value, config); },
                    [&](action::ScratchpadCancelLaunch const& a) { require_scratchpad(a.value, config); },
                    [](auto const&) { } },
        *operation
    );
    return std::move(*operation);
}

MouseAction parse_mouse_binding(schema::BindAction const& input, Config const& config)
{
    if (input == schema::BindAction{ "move" })
        return MouseGrip::Move;
    if (input == schema::BindAction{ "resize" })
        return MouseGrip::Resize;
    return parse_binding(input, config);
}

template <typename Key, typename Value>
void add_binding(std::map<Key, Value>& bindings, std::type_identity_t<Key> binding, std::type_identity_t<Value> action)
{
    require(bindings.emplace(binding, std::move(action)).second, "duplicates an existing binding");
}

ScratchpadConfig parse_scratchpad(schema::Scratchpad const& input, Config const& config)
{
    require(command::valid_scratchpad_name(input.name), "name must be addressable by scratchpad commands");
    require(!std::ranges::contains(config.scratchpads, input.name, &ScratchpadConfig::name), "name duplicates another");
    ScratchpadConfig result{ .name = input.name,
                             .spawn = launch_argv(input.spawn),
                             .match = parse_matchers(input.match) };
    require(!result.match.empty(), "match must define at least one matcher");
    auto size = input.size.value_or(schema::Size{ });
    result.width = size.width.value_or(result.width);
    result.height = size.height.value_or(result.height);
    for (double fraction : { result.width, result.height })
        require(fraction >= 0.1 && fraction <= 1.0, "size fractions must be in range 0.1..1.0");
    return result;
}

void add_workspace_keys(schema::WorkspaceKeys const& input, Config& config)
{
    auto select = input.switch_mod.value().transform(parse_modifiers);
    auto move = input.move.transform(parse_modifiers);
    require(select || move, "must define switch, move, or both");
    auto count = config.workspaces.size();
    require(input.keys.size() == count, "keys must contain exactly " + std::to_string(count) + " entries");
    for (size_t i = 0; i < count; ++i)
        within(
            "keys[" + std::to_string(i) + "]",
            [&]
            {
                auto key = parse_keysym(input.keys[i]);
                if (select)
                    add_binding(config.keybinds, { *select, key }, action::SwitchWorkspace{ i });
                if (move)
                    add_binding(config.keybinds, { *move, key }, action::MoveToWorkspace{ i });
            }
        );
}

WindowRuleConfig parse_rule(schema::Rule const& input, Config const& config)
{
    WindowRuleConfig rule;
    if (input.match)
    {
        rule.match = parse_matchers(input.match->patterns.get());
        if (auto const& type = input.match->type)
            rule.type = std::array{ WindowType::Normal,  WindowType::Dialog, WindowType::Utility,
                                    WindowType::Toolbar, WindowType::Menu,   WindowType::Splash }[type->value()];
        rule.transient = input.match->transient;
    }
    auto const& in = input.apply;
    auto& out = rule.actions;
    Overloaded const workspace{ [&](std::string const& name)
                                {
                                    auto it = std::ranges::find(config.workspaces, name);
                                    require(it != config.workspaces.end(), "unknown workspace '" + name + "'");
                                    return static_cast<size_t>(it - config.workspaces.begin());
                                },
                                [&](auto const& index)
                                { return parse_workspace_index(static_cast<size_t>(index.value()), config); } };
    using Selector = std::variant<size_t, std::string>;
    Overloaded const monitor{ [](std::string const& name) { return Selector{ name }; },
                              [](auto const& index) { return Selector{ static_cast<size_t>(index.value()) }; } };
    if (in.workspace)
        out.workspace = std::visit(workspace, *in.workspace);
    if (in.monitor)
        out.monitor = std::visit(monitor, *in.monitor);
    if (in.layer)
        out.layer = std::array{ LayerHint::Normal, LayerHint::Above, LayerHint::Below }[in.layer->value()];
    out.floating = in.floating;
    out.fullscreen = in.fullscreen;
    out.sticky = in.sticky;
    out.skip_taskbar = in.skip_taskbar;
    out.skip_pager = in.skip_pager;
    out.borderless = in.borderless;
    if (auto const& geometry = in.geometry)
    {
        require(geometry->x.has_value() == geometry->y.has_value(), "geometry must set both x and y, or neither");
        auto& request = out.geometry.emplace();
        assign(geometry->x, request.x);
        assign(geometry->y, request.y);
        assign(geometry->width, request.width);
        assign(geometry->height, request.height);
    }
    require(out != RuleActions{ }, "apply must define at least one action");
    return rule;
}

LayoutConfig parse_layout(schema::Layout const& input)
{
    LayoutConfig layout;
    if (input.strategy)
    {
        auto strategy = parse_layout_strategy(*input.strategy);
        require(strategy.has_value(), "unknown strategy '" + *input.strategy + "'");
        layout.strategy = *strategy;
    }
    layout.min_ratio = input.min_ratio.value_or(layout.min_ratio);
    require(layout.min_ratio >= 0.05 && layout.min_ratio <= 0.45, "min_ratio must be in range 0.05..0.45");
    layout.default_ratio = input.default_ratio.value_or(layout.default_ratio);
    within("default_ratio", [&] { require_ratio(layout.default_ratio, layout); });
    assign(input.resize_grab_threshold, layout.resize_grab_threshold);
    return layout;
}

// The file is the whole configuration: only settings it omits take defaults.
ConfigLoadResult parse_config(std::string_view text, std::string const& source)
{
    try
    {
        auto document = toml::parse(text, source);
        auto decoded = rfl::toml::read<schema::Config, rfl::NoExtraFields, rfl::DefaultIfMissing>(&document);
        require(decoded.has_value(), decoded ? "" : decoded.error().what());
        auto& input = *decoded;
        Config config;
        config.focus = input.focus;
        assign(input.appearance.padding, config.appearance.padding);
        assign(input.appearance.border_width, config.appearance.border_width);
        assign(input.appearance.border_color, config.appearance.border_color);
        assign(input.appearance.urgent_border_color, config.appearance.urgent_border_color);
        config.layout = within("[layout]", [&] { return parse_layout(input.layout); });
        if (input.workspaces)
        {
            config.workspaces = std::move(input.workspaces->names);
            auto count = config.workspaces.size();
            require(count >= 1 && count <= 65535, "[workspaces].names must contain 1..65535 entries");
            for (auto const& name : config.workspaces)
                require(!name.contains('\0'), "[workspaces].names must not contain NUL");
        }
        // Resolve declarations before their use sites. No unresolved input escapes this load.
        auto each = [](std::string const& section, auto const& entries, auto parse)
        {
            for (auto const& [i, entry] : entries | std::views::enumerate)
                within("[[" + section + "]]#" + std::to_string(i), [&] { parse(entry); });
        };
        auto each_binding = [](std::string const& section, auto const& entries, auto parse)
        {
            for (auto const& [combo, action] : entries)
            {
                // Checked apart, because an error naming the entry would end at the NUL.
                require(!combo.contains('\0'), "[" + section + "] names must not contain NUL");
                within(
                    "[" + section + "]." + combo,
                    [&] { std::apply(parse, std::tuple_cat(parse_combo(combo), std::tie(action))); }
                );
            }
        };
        each(
            "scratchpads",
            input.scratchpads,
            [&](auto const& entry) { config.scratchpads.push_back(parse_scratchpad(entry, config)); }
        );
        each_binding(
            "binds",
            input.binds,
            [&](uint16_t modifiers, std::string const& key, auto const& action)
            { add_binding(config.keybinds, { modifiers, parse_keysym(key) }, parse_binding(action, config)); }
        );
        each("workspace_keys", input.workspace_keys, [&](auto const& entry) { add_workspace_keys(entry, config); });
        each_binding(
            "mousebinds",
            input.mousebinds,
            [&](uint16_t modifiers, std::string const& button, auto const& action)
            {
                add_binding(
                    config.mousebinds,
                    { modifiers, parse_button(button) },
                    parse_mouse_binding(action, config)
                );
            }
        );
        each("rules", input.rules, [&](auto const& entry) { config.rules.push_back(parse_rule(entry, config)); });
        return config;
    }
    catch (std::exception const& error)
    {
        return std::unexpected("Config error in '" + source + "': " + error.what());
    }
}

} // namespace

// The shipped example is the default configuration, so defaults have one home.
Config default_config()
{
    // Embedded bytes are integers; unsigned char takes any UTF-8 the example holds.
    static constexpr unsigned char text[] = {
#embed "../../../config.toml.example"
    };
    auto config = parse_config({ reinterpret_cast<char const*>(text), sizeof text }, "built-in defaults");
    if (!config)
        throw std::logic_error(config.error());
    return std::move(*config);
}

ConfigLoadResult load_config(std::string const& path, bool required)
{
    std::error_code error;
    bool exists = !path.empty() && std::filesystem::exists(path, error);
    if (error)
        return std::unexpected("Cannot inspect config file '" + path + "': " + error.message());
    if (exists)
    {
        // A path that opens but cannot be read, such as a directory, fails like an unreadable file.
        std::ifstream file(path, std::ios::binary);
        std::string text;
        try
        {
            text.assign(std::istreambuf_iterator<char>(file), { });
        }
        catch (std::ios_base::failure const&)
        {
            file.setstate(std::ios::badbit);
        }
        if (!file)
            return std::unexpected("Cannot read config file '" + path + "'");
        return parse_config(text, path);
    }
    if (!required)
        return default_config();
    return std::unexpected(path.empty() ? "no config path is configured" : "config file does not exist: " + path);
}

} // namespace lwm
