#include "wm.hpp"
#include "lwm/core/invariants.hpp"
#include "lwm/core/log.hpp"
#include "lwm/core/xproperty.hpp"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <spawn.h>
#include <unistd.h>
#include <xcb/xcb_icccm.h>

namespace lwm {

WindowManager::WindowManager(Config config, std::string config_path)
    : ewmh_(conn_)
    , config_path_(std::move(config_path))
{
    state_.configure(std::move(config));
    claim_screen();
    auto [restarted, snapshot] = release_predecessor();
    create_cursors();
    grab_buttons();
    refresh_topology();
    ewmh_.advertise(wm_window_);
    if (snapshot)
        state_.restore(*snapshot);
    // Every managed client is mapped, so an unmapped one has withdrawn. The pointer
    // selects the initial monitor only when no predecessor handed over.
    auto windows = observe(root_children(), true);
    std::optional<std::pair<int16_t, int16_t>> pointer;
    auto* c = conn_.get();
    if (!restarted)
        if (auto query = reply(xcb_query_pointer_reply(c, xcb_query_pointer(c, conn_.screen()->root), nullptr)))
            pointer = { query->root_x, query->root_y };
    state_.adopt(windows, pointer);
    for (auto const& window : windows) manage(window);
    grab_keys();
    complete_transition();
    LWM_LOG_INFO(
        "WM ready: monitors={} clients={} restart={} active_window={:#x}",
        state_.monitors().size(),
        state_.clients().size(),
        restarted,
        state_.active_window()
    );
}

// X setup

void WindowManager::create_cursors()
{
    xcb_font_t font = xcb_generate_id(conn_.get());
    xcb_open_font(conn_.get(), font, 6, "cursor");
    auto glyph = [&](uint16_t shape)
    {
        xcb_cursor_t cursor = xcb_generate_id(conn_.get());
        xcb_create_glyph_cursor(conn_.get(), cursor, font, font, shape, shape + 1, 0, 0, 0, 0xFFFF, 0xFFFF, 0xFFFF);
        return cursor;
    };
    cursor_default_ = glyph(68);   // left_ptr
    cursor_resize_h_ = glyph(108); // sb_h_double_arrow
    cursor_resize_v_ = glyph(116); // sb_v_double_arrow
    xcb_close_font(conn_.get(), font);
    set_root_cursor(cursor_default_);
}

void WindowManager::set_root_cursor(xcb_cursor_t cursor)
{
    if (cursor == current_root_cursor_)
        return;
    xcb_change_window_attributes(conn_.get(), conn_.screen()->root, XCB_CW_CURSOR, &cursor);
    current_root_cursor_ = cursor;
}

// Substructure redirection fails while another manager holds it; then the WM_S0
// selection is acquired for the supporting window, which also takes IPC requests.
void WindowManager::claim_screen()
{
    wm_window_ = input_window(conn_.get(), conn_.screen()->root);
    // The name identifies LWM to lwmctl from the moment it owns the screen.
    xcb_ewmh_set_wm_name(ewmh_.get(), wm_window_, command::identity.size(), command::identity.data());
    uint32_t values[] = { XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY
                          | XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_POINTER_MOTION
                          | XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_BUTTON_PRESS
                          | XCB_EVENT_MASK_BUTTON_RELEASE };
    auto cookie = xcb_change_window_attributes_checked(conn_.get(), conn_.screen()->root, XCB_CW_EVENT_MASK, values);
    if (auto* err = xcb_request_check(conn_.get(), cookie))
    {
        free(err);
        throw std::runtime_error("Another window manager is already running");
    }
    xcb_randr_select_input(
        conn_.get(),
        conn_.screen()->root,
        XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE
    );
    auto owner = [&]
    {
        auto cookie = xcb_get_selection_owner(conn_.get(), ewmh_.atoms.wm_s0);
        return reply(xcb_get_selection_owner_reply(conn_.get(), cookie, nullptr));
    };
    auto current = owner();
    if (!current)
        throw std::runtime_error("Failed to query WM selection owner");
    if (current->owner != XCB_NONE)
        throw std::runtime_error("Another window manager already owns WM_S0");
    // ICCCM requires a real timestamp to acquire a manager selection and announce it.
    auto time = server_time();
    xcb_set_selection_owner(conn_.get(), wm_window_, ewmh_.atoms.wm_s0, time);
    current = owner();
    if (!current || current->owner != wm_window_)
        throw std::runtime_error("Failed to acquire WM_S0 selection");
    send_message(conn_.get(), conn_.screen()->root, ewmh_.get()->MANAGER, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                 { .data32 = { time, ewmh_.atoms.wm_s0, wm_window_ } });
}

// The release is reported too: a drag the press begins must end even when the
// button comes up before LWM's own pointer grab replaces the passive one.
void WindowManager::grab_buttons()
{
    xcb_window_t root = conn_.screen()->root;
    xcb_ungrab_button(conn_.get(), XCB_BUTTON_INDEX_ANY, root, XCB_MOD_MASK_ANY);
    for (auto [modifier, button] : config().mousebinds | std::views::keys)
        for (uint16_t lock : kIgnoredModifierCombinations)
            xcb_grab_button(
                conn_.get(),
                0,
                root,
                XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE,
                XCB_GRAB_MODE_ASYNC,
                XCB_GRAB_MODE_ASYNC,
                XCB_NONE,
                XCB_NONE,
                button,
                modifier | lock
            );
}

// Root grabs take precedence over any client grab, so bindings need no per-window grabs.
void WindowManager::grab_keys()
{
    xcb_window_t root = conn_.screen()->root;
    xcb_ungrab_key(conn_.get(), XCB_GRAB_ANY, root, XCB_MOD_MASK_ANY);
    for (auto [modifier, keysym] : config().keybinds | std::views::keys)
    {
        auto keycodes = reply(xcb_key_symbols_get_keycode(conn_.keysyms(), keysym));
        for (auto* keycode = keycodes.get(); keycode && *keycode != XCB_NO_SYMBOL; ++keycode)
            for (uint16_t lock : kIgnoredModifierCombinations)
                xcb_grab_key(conn_.get(), 1, root, modifier | lock, *keycode, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
    }
}

// Topology

// RandR monitors are what the user sees: one per enabled output, cloned outputs as
// one, and any defined with `xrandr --setmonitor`. The server lists the primary
// first, the order of the Xinerama heads it derives from them.
void WindowManager::refresh_topology()
{
    auto* c = conn_.get();
    auto const* screen = conn_.screen();
    auto root_cookie = xcb_get_geometry(c, screen->root);
    auto monitor_cookie = xcb_randr_get_monitors(c, screen->root, true);
    auto root = reply(xcb_get_geometry_reply(c, root_cookie, nullptr));
    Topology topology;
    topology.screen = { 0, 0, root ? root->width : screen->width_in_pixels, root ? root->height : screen->height_in_pixels };
    auto monitors = reply(xcb_randr_get_monitors_reply(c, monitor_cookie, nullptr));
    if (monitors)
    {
        // Pipeline the name requests in server order, including cloned outputs.
        std::vector<std::pair<Geometry, xcb_get_atom_name_cookie_t>> pending;
        for (auto it = xcb_randr_get_monitors_monitors_iterator(monitors.get()); it.rem; xcb_randr_monitor_info_next(&it))
        {
            auto const& m = *it.data;
            if (m.width && m.height)
                pending.emplace_back(Geometry{ m.x, m.y, m.width, m.height }, xcb_get_atom_name(c, m.name));
        }
        for (auto [geometry, cookie] : pending)
            if (auto name = reply(xcb_get_atom_name_reply(c, cookie, nullptr)))
                topology.outputs.push_back({
                    { xcb_get_atom_name_name(name.get()), static_cast<size_t>(xcb_get_atom_name_name_length(name.get())) },
                    geometry,
                });
    }
    else
        LWM_LOG_WARN_LIMIT(std::chrono::seconds(5), "randr: monitors unavailable; using one monitor");
    if (topology.outputs.empty())
        topology.outputs.push_back({ "default", topology.screen });
    state_.replace_topology(std::move(topology));
}

// Event loop

RunResult WindowManager::run()
{
    LWM_ASSERT_INVARIANTS(state_);
    while (!stop_)
    {
        // XCB drains its own queue before blocking on the connection.
        if (deferred_events_.empty())
            if (auto event = reply(xcb_wait_for_event(conn_.get())))
                deferred_events_.push_back(*event);

        // Each event completes its own operation; bounded batches keep topology
        // refreshes and connection checks running under X load.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
        for (size_t remaining = 64; !stop_ && remaining && std::chrono::steady_clock::now() < deadline; --remaining)
        {
            if (deferred_events_.empty())
                if (auto event = reply(xcb_poll_for_event(conn_.get())))
                    deferred_events_.push_back(*event);
            if (deferred_events_.empty())
                break;
            dispatch_event();
        }

        if (std::exchange(monitors_dirty_, false))
            refresh_topology();
        complete_transition();
        // Flush direct protocol replies even when no managed transition was needed.
        conn_.flush();

        if (int error = xcb_connection_has_error(conn_.get()))
        {
            LWM_LOG_CRITICAL("X connection failed: code={}; shutting down", error);
            return RunResult::Failed;
        }
    }
    // Requests already queued are still handled, with the server grabbed so that no
    // new one arrives before X is released: the next manager sees every pending map
    // and withdrawal, and losing the selection still turns a restart into an exit.
    // A drag ends first and none begins meanwhile, so no split resize takes and
    // releases a grab of its own.
    state_.end_drag(false);
    release_pointer();
    xcb_grab_server(conn_.get());
    sync_events();
    while (!deferred_events_.empty()) dispatch_event();
    // Hidden clients move back to the rectangle they would have if shown.
    auto clients = state_.project();
    for (auto& [client, presentation] : clients)
        if (!presentation)
            presentation = state_.presentation(*client);
    publish_clients(clients);
    if (*stop_ == RunResult::Restart)
        prepare_restart();
    // Releasing SubstructureRedirect before X lets a map that waited on the grab reach
    // the screen, where the next manager adopts it, instead of this one.
    release_window(conn_.screen()->root);
    // The round trip also guarantees the server processed a restart's release before exec.
    xcb_ungrab_server(conn_.get());
    conn_.sync();
    return *stop_;
}

// Replies can pull events into XCB's queue without leaving the fd readable.
void WindowManager::defer_queued_events()
{
    while (auto event = reply(xcb_poll_for_queued_event(conn_.get())))
        deferred_events_.push_back(*event);
}

// A round trip makes the server generate the events for every request before it.
void WindowManager::sync_events()
{
    conn_.sync();
    defer_queued_events();
}

std::vector<xcb_window_t> WindowManager::root_children()
{
    auto tree = reply(xcb_query_tree_reply(conn_.get(), xcb_query_tree(conn_.get(), conn_.screen()->root), nullptr));
    if (!tree)
        return { };
    auto* first = xcb_query_tree_children(tree.get());
    return { first, first + xcb_query_tree_children_length(tree.get()) };
}

void WindowManager::dispatch_event()
{
    // Compress already-read motion up to the first non-motion event; only the
    // latest position matters, and crossings arrive as their own events.
    auto current = deferred_events_.front();
    deferred_events_.pop_front();
    while ((current.response_type & ~0x80) == XCB_MOTION_NOTIFY)
    {
        if (deferred_events_.empty())
            defer_queued_events();
        if (deferred_events_.empty() || (deferred_events_.front().response_type & ~0x80) != XCB_MOTION_NOTIFY)
            break;
        current = deferred_events_.front();
        deferred_events_.pop_front();
    }
    handle_event(current);
    complete_transition();
}

// Configuration

// A candidate is validated before anything changes; an invalid file leaves
// the active configuration and runtime claims untouched. Every outcome is logged.
std::expected<void, std::string> WindowManager::reload_config(std::string_view source)
{
    auto config = load_config(config_path_, true);
    if (!config)
    {
        LWM_LOG_WARN_LIMIT(std::chrono::seconds(5), "Config reload failed ({}): {}", source, config.error());
        return std::unexpected(config.error());
    }
    state_.configure(std::move(*config));
    grab_buttons();
    grab_keys();
    LWM_LOG_INFO("Config reloaded successfully ({})", source);
    return { };
}

// Processes and window lifetime

bool WindowManager::launch_program(std::vector<std::string> const& command, std::string_view source)
{
    if (command.empty())
        return false;
    std::vector<char*> argv;
    for (auto const& arg : command) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);

    // posix_spawn reports exec failure to the parent. Owned WM descriptors are
    // CLOEXEC; stderr is inherited so the application can report its own errors.
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
    pid_t child;
    int error = posix_spawnp(&child, argv.front(), nullptr, &attributes, argv.data(), environ);
    posix_spawnattr_destroy(&attributes);
    if (error)
        LWM_LOG_ERROR(
            "Launch failed: source={} executable={} code={} error={}", source, argv.front(), error, std::strerror(error)
        );
    else
        LWM_LOG_DEBUG("Launched: source={} executable={}", source, argv.front());
    return error == 0;
}

// Closing asks the client, which may first show a save dialog; closing it again kills
// its connection. See X11.md for close behavior.
void WindowManager::close_window(xcb_window_t window)
{
    if (state_.close(window, supports_protocol(window, ewmh_.atoms.wm_delete_window)))
    {
        LWM_LOG_DEBUG("Close: window={:#x}; killing client connection", window);
        xcb_kill_client(conn_.get(), window);
        return;
    }
    // Like WM_TAKE_FOCUS, a client may focus a confirmation child with this time.
    send_message(conn_.get(), window, ewmh_.get()->WM_PROTOCOLS, XCB_EVENT_MASK_NO_EVENT,
                 { .data32 = { ewmh_.atoms.wm_delete_window, server_time() } });
    LWM_LOG_DEBUG("Close requested: window={:#x} protocol=WM_DELETE_WINDOW", window);
}

// Protocol messages

// A property change yields server time. Rewriting the supporting window's name
// keeps its value and repairs any foreign type; only this request selects
// events on that window.
uint32_t WindowManager::server_time()
{
    auto* c = conn_.get();
    uint32_t const selected = XCB_EVENT_MASK_PROPERTY_CHANGE, unselected = XCB_EVENT_MASK_NO_EVENT;
    xcb_change_window_attributes(c, wm_window_, XCB_CW_EVENT_MASK, &selected);
    auto marker = xcb_ewmh_set_wm_name(ewmh_.get(), wm_window_, command::identity.size(), command::identity.data());
    xcb_change_window_attributes(c, wm_window_, XCB_CW_EVENT_MASK, &unselected);
    sync_events();
    // The notification carries the sequence of the write that caused it.
    auto notify = std::ranges::find_if(
        deferred_events_,
        [&](auto const& event)
        {
            return event.response_type == XCB_PROPERTY_NOTIFY && event.full_sequence == marker.sequence
                && event_as<xcb_property_notify_event_t>(event).window == wm_window_;
        }
    );
    if (notify == deferred_events_.end())
        return XCB_CURRENT_TIME;
    auto time = event_as<xcb_property_notify_event_t>(*notify).time;
    deferred_events_.erase(notify);
    return time;
}

} // namespace lwm
