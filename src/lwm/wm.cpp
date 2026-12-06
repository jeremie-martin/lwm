#include "wm.hpp"
#include "lwm/core/invariants.hpp"
#include "lwm/core/log.hpp"
#include "lwm/core/xproperty.hpp"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <poll.h>
#include <spawn.h>
#include <unistd.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xinerama.h>

namespace lwm {

WindowManager::WindowManager(Config config, std::string config_path)
    : ewmh_(conn_)
    , config_path_(std::move(config_path))
{
    state_.configure(std::move(config));
    intern_atoms();
    create_wm_window();
    setup_root();
    claim_wm_ownership();
    bool restarted = release_predecessor();
    create_cursors();
    grab_buttons();
    refresh_topology();
    ewmh_.advertise(wm_window_, atoms_.lwm_window_class);
    scan_existing_windows(restarted);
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

void WindowManager::intern_atoms()
{
    std::pair<char const*, xcb_atom_t*> const names[] = {
        { "WM_STATE", &atoms_.wm_state },
        { "WM_DELETE_WINDOW", &atoms_.wm_delete_window },
        { "WM_TAKE_FOCUS", &atoms_.wm_take_focus },
        { "WM_CHANGE_STATE", &atoms_.wm_change_state },
        { "WM_S0", &atoms_.wm_s0 },
        { command::command_atom, &atoms_.lwm_command },
        { command::reply_atom, &atoms_.lwm_reply },
        { "_LWM_WINDOW_CLASS", &atoms_.lwm_window_class },
        { command::state_atom, &atoms_.lwm_state },
        { "_LWM_RESTART", &atoms_.lwm_restart },
    };
    if (!lwm::intern_atoms(conn_.get(), names))
        throw std::runtime_error("Failed to intern atoms");
}

void WindowManager::create_wm_window()
{
    wm_window_ = xcb_generate_id(conn_.get());
    xcb_create_window(
        conn_.get(),
        XCB_COPY_FROM_PARENT,
        wm_window_,
        conn_.screen()->root,
        -1,
        -1,
        1,
        1,
        0,
        XCB_WINDOW_CLASS_INPUT_ONLY,
        XCB_COPY_FROM_PARENT,
        0,
        nullptr
    );
    // The name identifies LWM to lwmctl from the moment it owns the screen.
    xcb_ewmh_set_wm_name(ewmh_.get(), wm_window_, command::identity.size(), command::identity.data());
}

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

void WindowManager::setup_root()
{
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
}

void WindowManager::claim_wm_ownership()
{
    auto owner = [&] { return reply(xcb_get_selection_owner_reply(conn_.get(), xcb_get_selection_owner(conn_.get(), atoms_.wm_s0), nullptr)); };
    auto current = owner();
    if (!current)
        throw std::runtime_error("Failed to query WM selection owner");
    if (current->owner != XCB_NONE)
        throw std::runtime_error("Another window manager already owns WM_S0");
    // ICCCM requires a real timestamp to acquire a manager selection and announce it.
    auto time = server_time();
    xcb_set_selection_owner(conn_.get(), wm_window_, atoms_.wm_s0, time);
    current = owner();
    if (!current || current->owner != wm_window_)
        throw std::runtime_error("Failed to acquire WM_S0 selection");
    send_message(conn_.get(), conn_.screen()->root, ewmh_.get()->MANAGER, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                 { .data32 = { time, atoms_.wm_s0, wm_window_ } });
}

// The release is reported too: a drag the press begins must end even when the
// button comes up before LWM's own pointer grab replaces the passive one.
void WindowManager::grab_buttons()
{
    xcb_window_t root = conn_.screen()->root;
    xcb_ungrab_button(conn_.get(), XCB_BUTTON_INDEX_ANY, root, XCB_MOD_MASK_ANY);
    for (auto const& binding : config().mousebinds)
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
                binding.button,
                binding.modifier | lock
            );
}

// Root grabs take precedence over any client grab, so bindings need no per-window grabs.
void WindowManager::grab_keys()
{
    xcb_window_t root = conn_.screen()->root;
    xcb_ungrab_key(conn_.get(), XCB_GRAB_ANY, root, XCB_MOD_MASK_ANY);
    for (auto const& [binding, action] : config().keybinds)
    {
        auto keycodes = reply(xcb_key_symbols_get_keycode(conn_.keysyms(), binding.keysym));
        for (auto* keycode = keycodes.get(); keycode && *keycode != XCB_NO_SYMBOL; ++keycode)
            for (uint16_t lock : kIgnoredModifierCombinations)
                xcb_grab_key(conn_.get(), 1, root, binding.modifier | lock, *keycode, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
    }
}

// Topology

Topology WindowManager::discover_topology()
{
    Topology topology;
    auto root = read_window_geometry(conn_.screen()->root);
    topology.screen = { 0, 0, root ? root->width : conn_.screen()->width_in_pixels, root ? root->height : conn_.screen()->height_in_pixels };
    auto& outputs = topology.outputs;
    auto resources = reply(xcb_randr_get_screen_resources_current_reply(
        conn_.get(),
        xcb_randr_get_screen_resources_current(conn_.get(), conn_.screen()->root),
        nullptr
    ));
    if (!resources)
        LWM_LOG_WARN_LIMIT(std::chrono::seconds(5), "randr: screen resources unavailable; using one monitor");
    int count = resources ? xcb_randr_get_screen_resources_current_outputs_length(resources.get()) : 0;
    auto* ids = resources ? xcb_randr_get_screen_resources_current_outputs(resources.get()) : nullptr;
    for (int i = 0; i < count; ++i)
    {
        auto output = reply(xcb_randr_get_output_info_reply(
            conn_.get(),
            xcb_randr_get_output_info(conn_.get(), ids[i], resources->config_timestamp),
            nullptr
        ));
        if (!output)
        {
            LWM_LOG_WARN_LIMIT(std::chrono::seconds(5), "randr: output {:#x} unavailable, skipping", ids[i]);
            continue;
        }
        if (output->connection != XCB_RANDR_CONNECTION_CONNECTED || output->crtc == XCB_NONE)
            continue;
        std::string name(
            reinterpret_cast<char*>(xcb_randr_get_output_info_name(output.get())),
            xcb_randr_get_output_info_name_length(output.get())
        );
        auto crtc = reply(xcb_randr_get_crtc_info_reply(
            conn_.get(),
            xcb_randr_get_crtc_info(conn_.get(), output->crtc, resources->config_timestamp),
            nullptr
        ));
        if (!crtc || crtc->width == 0 || crtc->height == 0)
        {
            LWM_LOG_WARN_LIMIT(std::chrono::seconds(5), "randr: output {} has no usable CRTC, skipping", name);
            continue;
        }
        outputs.push_back({ std::move(name), { crtc->x, crtc->y, crtc->width, crtc->height } });
    }
    if (outputs.empty())
        outputs.push_back({ "default", topology.screen });
    std::ranges::stable_sort(outputs, { }, [](auto const& output) { return output.geometry.x; });
    // Servers list Xinerama heads primary first, unlike LWM's monitor order.
    if (auto const* xinerama = xcb_get_extension_data(conn_.get(), &xcb_xinerama_id); xinerama && xinerama->present)
        if (auto screens =
                reply(xcb_xinerama_query_screens_reply(conn_.get(), xcb_xinerama_query_screens(conn_.get()), nullptr)))
        {
            auto const* heads = xcb_xinerama_query_screens_screen_info(screens.get());
            for (int i = 0; i < xcb_xinerama_query_screens_screen_info_length(screens.get()); ++i)
                topology.heads.push_back({ heads[i].x_org, heads[i].y_org, heads[i].width, heads[i].height });
        }
    if (topology.heads.empty())
        for (auto const& output : outputs) topology.heads.push_back(output.geometry);
    return topology;
}

void WindowManager::refresh_topology() { state_.replace_topology(discover_topology()); }

// Event loop

RunResult WindowManager::run()
{
    LWM_ASSERT_INVARIANTS(state_);
    int xfd = xcb_get_file_descriptor(conn_.get());
    while (!stop_)
    {
        defer_queued_events();
        pollfd fd{ .fd = xfd, .events = POLLIN, .revents = 0 };
        poll(&fd, 1, deferred_events_.empty() ? -1 : 0);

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
            auto event = deferred_events_.front();
            deferred_events_.pop_front();
            dispatch_event(event);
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
    while (!deferred_events_.empty())
    {
        auto event = deferred_events_.front();
        deferred_events_.pop_front();
        dispatch_event(event);
    }
    restore_clients();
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
    return root_children(xcb_query_tree(conn_.get(), conn_.screen()->root));
}

std::vector<xcb_window_t> WindowManager::root_children(xcb_query_tree_cookie_t cookie)
{
    auto tree = reply(xcb_query_tree_reply(conn_.get(), cookie, nullptr));
    if (!tree)
        return { };
    auto* first = xcb_query_tree_children(tree.get());
    return { first, first + xcb_query_tree_children_length(tree.get()) };
}

void WindowManager::dispatch_event(xcb_generic_event_t const& event)
{
    // Compress already-read motion up to the first non-motion event; only the
    // latest position matters, and crossings arrive as their own events.
    auto current = event;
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
    char const* stage = "attributes";
    int error = posix_spawnattr_init(&attributes);
    if (!error)
    {
        stage = "session";
        error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
        pid_t child;
        if (!error)
        {
            stage = "spawn";
            error = posix_spawnp(&child, argv.front(), nullptr, &attributes, argv.data(), environ);
        }
        posix_spawnattr_destroy(&attributes);
    }
    if (error)
        LWM_LOG_ERROR(
            "Launch failed: source={} executable={} stage={} code={} error={}",
            source,
            argv.front(),
            stage,
            error,
            std::strerror(error)
        );
    else
        LWM_LOG_DEBUG("Launched: source={} executable={}", source, argv.front());
    return error == 0;
}

// Closing asks the client, which may first show a save dialog; closing it again kills
// its connection. See X11.md for close behavior.
void WindowManager::close_window(xcb_window_t window)
{
    if (state_.close(window, std::ranges::contains(read_protocols(window), atoms_.wm_delete_window)))
    {
        LWM_LOG_DEBUG("Close: window={:#x}; killing client connection", window);
        xcb_kill_client(conn_.get(), window);
        return;
    }
    // Like WM_TAKE_FOCUS, a client may focus a confirmation child with this time.
    send_message(conn_.get(), window, ewmh_.get()->WM_PROTOCOLS, XCB_EVENT_MASK_NO_EVENT,
                 { .data32 = { atoms_.wm_delete_window, server_time() } });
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
    auto notify = std::ranges::find_if(deferred_events_, [&](auto const& event)
    {
        return event.response_type == XCB_PROPERTY_NOTIFY && event.full_sequence == marker.sequence
            && reinterpret_cast<xcb_property_notify_event_t const&>(event).window == wm_window_;
    });
    if (notify == deferred_events_.end())
        return XCB_CURRENT_TIME;
    auto time = reinterpret_cast<xcb_property_notify_event_t const&>(*notify).time;
    deferred_events_.erase(notify);
    return time;
}

} // namespace lwm
