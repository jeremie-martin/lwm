#pragma once

#include "lwm/core/types.hpp"
#include "lwm/core/xproperty.hpp"
#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xcb_keysyms.h>
#include <xcb/xtest.h>

namespace lwm::test {

// The default bound for every wait on the WM.
inline constexpr std::chrono::milliseconds kTimeout = std::chrono::seconds(2);

inline std::optional<std::string> find_in_path(char const* name)
{
    char const* path = std::getenv("PATH");
    if (!path)
        return std::nullopt;

    std::string paths(path);
    size_t start = 0;
    while (start < paths.size())
    {
        size_t end = paths.find(':', start);
        if (end == std::string::npos)
            end = paths.size();
        std::string candidate = paths.substr(start, end - start) + "/" + name;
        if (access(candidate.c_str(), X_OK) == 0)
            return candidate;
        start = end + 1;
    }
    return std::nullopt;
}

inline bool wait_for_condition(std::function<bool()> const& predicate, std::chrono::milliseconds timeout = kTimeout)
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (predicate())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
}

class X11TestEnvironment
{
public:
    static X11TestEnvironment& instance()
    {
        static X11TestEnvironment env;
        return env;
    }

    bool available() const
    {
        if (std::getenv("LWM_TEST_REQUIRE_X11"))
            REQUIRE(available_);
        return available_;
    }
    bool owns_display() const { return owns_display_; }
    std::string const& display() const { return display_; }

private:
    X11TestEnvironment()
    {
        char const* allow_existing = std::getenv("LWM_TEST_ALLOW_EXISTING_DISPLAY");
        bool use_existing = allow_existing && std::strcmp(allow_existing, "1") == 0;

        if (start_server())
        {
            available_ = true;
            return;
        }

        if (use_existing)
        {
            char const* existing = std::getenv("DISPLAY");
            if (existing && *existing)
            {
                display_ = existing;
                available_ = true;
            }
        }
    }

    ~X11TestEnvironment()
    {
        stop_server();
        restore_display();
    }

    X11TestEnvironment(X11TestEnvironment const&) = delete;
    X11TestEnvironment& operator=(X11TestEnvironment const&) = delete;

    bool start_server()
    {
        char const* requested_server = std::getenv("LWM_TEST_XSERVER");
        bool nested = requested_server && std::strcmp(requested_server, "Xephyr") == 0;
        bool dummy = requested_server && std::strcmp(requested_server, "Xorg") == 0;
        auto server = find_in_path(dummy ? "Xorg" : nested ? "Xephyr" : "Xvfb");
        // The console-only wrapper Debian and Arch install is unnecessary for, and on
        // Arch refuses, a rootless dummy server.
        for (char const* unwrapped : { "/usr/lib/xorg/Xorg", "/usr/lib/Xorg" })
            if (dummy && access(unwrapped, X_OK) == 0)
                server = unwrapped;
        if (!server)
            return false;

        char const* previous = std::getenv("DISPLAY");
        if (previous && *previous)
            previous_display_ = std::string(previous);

        // Let the server reserve a free display atomically and report it when ready.
        int ready[2];
        if (pipe(ready) != 0)
            return false;
        std::string ready_fd = std::to_string(ready[1]);
        pid_t pid = fork();
        if (pid == 0)
        {
            close(ready[0]);
            if (dummy)
            {
                execl(
                    server->c_str(),
                    "Xorg",
                    "-displayfd",
                    ready_fd.c_str(),
                    "-config",
                    LWM_XORG_CONFIG_PATH,
                    "-noreset",
                    "-nolisten",
                    "tcp",
                    nullptr
                );
                _exit(127);
            }
            if (nested)
            {
                execl(
                    server->c_str(),
                    "Xephyr",
                    "-displayfd",
                    ready_fd.c_str(),
                    "-screen",
                    "1280x720",
                    "-nolisten",
                    "tcp",
                    nullptr
                );
                _exit(127);
            }
            execl(
                server->c_str(),
                "Xvfb",
                "-displayfd",
                ready_fd.c_str(),
                "-screen",
                "0",
                "1280x720x24",
                "-screen",
                "1",
                "1024x768x24",
                "-nolisten",
                "tcp",
                nullptr
            );
            _exit(127);
        }
        close(ready[1]);
        if (pid < 0)
        {
            close(ready[0]);
            return false;
        }

        server_pid_ = pid;
        owns_display_ = true;
        std::string number;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline && number.size() < 16)
        {
            pollfd fd{ ready[0], POLLIN, 0 };
            int result = poll(&fd, 1, 100);
            if (result < 0 && errno == EINTR)
                continue;
            if (result < 0)
                break;
            if (result == 0)
                continue;
            char ch;
            if (read(ready[0], &ch, 1) != 1)
                break;
            if (ch == '\n' && !number.empty())
            {
                close(ready[0]);
                display_ = ":" + number;
                setenv("DISPLAY", display_.c_str(), 1);
                display_modified_ = true;
                return true;
            }
            if (ch < '0' || ch > '9')
                break;
            number += ch;
        }
        close(ready[0]);
        stop_server();
        return false;
    }

    void stop_server()
    {
        if (!owns_display_ || server_pid_ <= 0)
            return;

        kill(server_pid_, SIGTERM);
        bool exited = wait_for_condition(
            [this]() { return waitpid(server_pid_, nullptr, WNOHANG) > 0; },
            std::chrono::milliseconds(1000)
        );
        if (!exited)
        {
            kill(server_pid_, SIGKILL);
            waitpid(server_pid_, nullptr, 0);
        }
        server_pid_ = -1;
        owns_display_ = false;
    }

    void restore_display()
    {
        if (!display_modified_)
            return;
        if (previous_display_)
            setenv("DISPLAY", previous_display_->c_str(), 1);
        else
            unsetenv("DISPLAY");
        display_modified_ = false;
    }

    bool available_ = false;
    bool owns_display_ = false;
    pid_t server_pid_ = -1;
    std::string display_;
    std::optional<std::string> previous_display_;
    bool display_modified_ = false;
};

class X11Connection
{
public:
    X11Connection()
    {
        // Xvfb briefly refuses connections while resetting between test cases.
        wait_for_condition(
            [&]()
            {
                conn_.reset();
                // XCB's handshake uses writev: a resetting server can raise SIGPIPE
                // before xcb_connect returns its connection error. Suppress only
                // during this synchronous attempt; WM children keep normal signals.
                auto previous = ::signal(SIGPIPE, SIG_IGN);
                conn_.reset(xcb_connect(nullptr, nullptr));
                ::signal(SIGPIPE, previous);
                return conn_ && !xcb_connection_has_error(conn_.get());
            },
            std::chrono::seconds(1)
        );
    }

    bool ok() const { return conn_ && !xcb_connection_has_error(conn_.get()) && screen(); }
    xcb_connection_t* get() const { return conn_.get(); }
    xcb_screen_t* screen() const { return xcb_setup_roots_iterator(xcb_get_setup(conn_.get())).data; }
    xcb_window_t root() const { return screen()->root; }

private:
    std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> conn_{ nullptr, xcb_disconnect };
};

inline bool extension_available(X11Connection& conn, xcb_extension_t* extension_id)
{
    auto* extension = xcb_get_extension_data(conn.get(), extension_id);
    return extension && extension->present;
}

// XTEST input goes through the server's real grabs; a server without it skips.
inline void require_xtest(X11Connection& conn)
{
    if (!extension_available(conn, &xcb_test_id))
        SKIP("XTEST extension not available");
}

inline xcb_atom_t intern_atom(xcb_connection_t* conn, char const* name)
{
    auto cookie = xcb_intern_atom(conn, 0, static_cast<uint16_t>(std::strlen(name)), name);
    auto reply = lwm::reply(xcb_intern_atom_reply(conn, cookie, nullptr));
    INFO(name);
    REQUIRE(reply);
    REQUIRE(reply->atom != XCB_NONE);
    return reply->atom;
}

// Missing properties and failed X requests are different outcomes. Negative
// assertions must never turn a failed request or a malformed value into absence.
inline std::optional<std::vector<uint32_t>>
read_property32(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t atom, xcb_atom_t type)
{
    auto reply = xproperty::receive(
        conn, xproperty::request(conn, window, atom, XCB_GET_PROPERTY_TYPE_ANY, UINT32_MAX)
    );
    REQUIRE(reply);
    if (reply->type == XCB_NONE)
        return std::nullopt;
    REQUIRE(reply->type == type);
    REQUIRE(reply->format == 32);
    REQUIRE(reply->bytes_after == 0);
    auto values = xproperty::words(reply, type);
    return std::vector<uint32_t>(values.begin(), values.end());
}

inline std::vector<xcb_window_t>
get_window_property_windows(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t atom)
{
    auto values = read_property32(conn, window, atom, XCB_ATOM_WINDOW);
    REQUIRE(values);
    return *values;
}

inline bool property_has_atom(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t property, xcb_atom_t atom)
{
    auto atoms = read_property32(conn, window, property, XCB_ATOM_ATOM);
    return atoms && std::ranges::find(*atoms, atom) != atoms->end();
}

inline bool has_state(X11Connection& conn, xcb_window_t window, xcb_atom_t state)
{
    return property_has_atom(conn.get(), window, intern_atom(conn.get(), "_NET_WM_STATE"), state);
}

inline bool has_state(X11Connection& conn, xcb_window_t window, char const* state)
{
    return has_state(conn, window, intern_atom(conn.get(), state));
}

inline bool wait_for_state(
    X11Connection& conn,
    xcb_window_t window,
    char const* state,
    bool present = true,
    std::chrono::milliseconds timeout = kTimeout
)
{
    return wait_for_condition([&] { return has_state(conn, window, state) == present; }, timeout);
}

// Readiness probes may follow a supporting-window ID destroyed during restart.
inline std::optional<xcb_window_t>
get_window_property_window(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t atom)
{
    return xproperty::scalar(conn, xproperty::request(conn, window, atom, XCB_ATOM_WINDOW, 1), XCB_ATOM_WINDOW);
}

inline std::optional<xcb_window_t> supporting_wm_window(X11Connection& conn)
{
    auto atom = intern_atom(conn.get(), "_NET_SUPPORTING_WM_CHECK");
    return get_window_property_window(conn.get(), conn.root(), atom);
}

// The running WM's WM_S0 owner window, which carries its published state.
inline xcb_window_t wm_owner(X11Connection& conn)
{
    auto selection = intern_atom(conn.get(), "WM_S0");
    auto reply = lwm::reply(
        xcb_get_selection_owner_reply(conn.get(), xcb_get_selection_owner(conn.get(), selection), nullptr)
    );
    xcb_window_t owner = reply ? reply->owner : XCB_NONE;
    return owner;
}

inline xcb_window_t create_window(X11Connection& conn, int16_t x, int16_t y, uint16_t width, uint16_t height)
{
    xcb_window_t window = xcb_generate_id(conn.get());
    uint32_t mask = XCB_CW_EVENT_MASK;
    uint32_t values[] = { XCB_EVENT_MASK_PROPERTY_CHANGE };
    xcb_create_window(
        conn.get(),
        XCB_COPY_FROM_PARENT,
        window,
        conn.root(),
        x,
        y,
        width,
        height,
        0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT,
        conn.screen()->root_visual,
        mask,
        values
    );
    return window;
}

// Replaces a 32-bit property of `window`; no values deletes it.
inline void set_property(
    X11Connection& conn,
    xcb_window_t window,
    char const* name,
    xcb_atom_t type,
    std::span<uint32_t const> values
)
{
    auto property = intern_atom(conn.get(), name);
    if (values.empty())
        xcb_delete_property(conn.get(), window, property);
    else
        xcb_change_property(
            conn.get(),
            XCB_PROP_MODE_REPLACE,
            window,
            property,
            type,
            32,
            values.size(),
            values.data()
        );
    xcb_flush(conn.get());
}

// Replaces an atom-list property, such as _NET_WM_STATE or WM_PROTOCOLS; no atoms deletes it.
inline void set_atoms(X11Connection& conn, xcb_window_t window, char const* name, std::span<xcb_atom_t const> atoms)
{
    set_property(conn, window, name, XCB_ATOM_ATOM, atoms);
}

// This libstdc++ lacks std::span's initializer_list constructor (P2447).
inline void
set_atoms(X11Connection& conn, xcb_window_t window, char const* name, std::initializer_list<xcb_atom_t> atoms)
{
    set_atoms(conn, window, name, std::span<xcb_atom_t const>(atoms.begin(), atoms.size()));
}

inline void set_window_type(X11Connection& conn, xcb_window_t window, xcb_atom_t type)
{
    set_atoms(conn, window, "_NET_WM_WINDOW_TYPE", { &type, 1 });
}

inline void map_window(X11Connection& conn, xcb_window_t window)
{
    xcb_map_window(conn.get(), window);
    xcb_flush(conn.get());
}

inline void set_window_wm_class(
    X11Connection& conn,
    xcb_window_t window,
    std::string const& instance_name,
    std::string const& class_name
)
{
    std::string value;
    value.reserve(instance_name.size() + class_name.size() + 2);
    value.append(instance_name);
    value.push_back('\0');
    value.append(class_name);
    value.push_back('\0');

    xcb_icccm_set_wm_class(conn.get(), window, static_cast<uint32_t>(value.size()), value.c_str());
    xcb_flush(conn.get());
}

inline void destroy_window(X11Connection& conn, xcb_window_t window)
{
    xcb_destroy_window(conn.get(), window);
    xcb_flush(conn.get());
}

inline std::optional<uint32_t>
get_window_property_cardinal(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t atom)
{
    auto values = read_property32(conn, window, atom, XCB_ATOM_CARDINAL);
    if (!values)
        return std::nullopt;
    REQUIRE(values->size() == 1);
    return values->front();
}

inline uint32_t require_property_cardinal(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t atom)
{
    auto value = get_window_property_cardinal(conn, window, atom);
    REQUIRE(value);
    return *value;
}

inline bool wait_for_property_cardinal(
    xcb_connection_t* conn,
    xcb_window_t window,
    xcb_atom_t atom,
    uint32_t expected,
    std::chrono::milliseconds timeout = kTimeout
)
{
    return wait_for_condition(
        [conn, window, atom, expected]()
        {
            auto value = get_window_property_cardinal(conn, window, atom);
            return value && *value == expected;
        },
        timeout
    );
}

inline std::optional<std::string>
get_window_property_string(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t atom)
{
    auto cookie = xcb_get_property(conn, 0, window, atom, XCB_GET_PROPERTY_TYPE_ANY, 0, 4096);
    auto reply = xproperty::receive(conn, cookie);
    REQUIRE(reply);
    if (reply->type == XCB_NONE)
        return std::nullopt;
    REQUIRE(reply->format == 8);
    REQUIRE((reply->type == XCB_ATOM_STRING || reply->type == intern_atom(conn, "UTF8_STRING")));
    REQUIRE(reply->bytes_after == 0);
    auto const* data = static_cast<char const*>(xcb_get_property_value(reply.get()));
    return std::string(data, xcb_get_property_value_length(reply.get()));
}

inline std::vector<std::string>
get_window_property_strings(xcb_connection_t* conn, xcb_window_t window, xcb_atom_t atom)
{
    auto raw = get_window_property_string(conn, window, atom);
    if (!raw)
        return { };

    std::vector<std::string> result;
    std::string current;
    for (char ch : *raw)
    {
        if (ch == '\0')
        {
            result.push_back(current);
            current.clear();
            continue;
        }
        current.push_back(ch);
    }

    if (!current.empty())
        result.push_back(std::move(current));

    return result;
}

inline bool wait_for_property_strings(
    xcb_connection_t* conn,
    xcb_window_t window,
    xcb_atom_t atom,
    std::vector<std::string> expected,
    std::chrono::milliseconds timeout = kTimeout
)
{
    return wait_for_condition(
        [conn, window, atom, expected = std::move(expected)]()
        { return get_window_property_strings(conn, window, atom) == expected; },
        timeout
    );
}

inline void send_client_message(
    X11Connection& conn_wrapper,
    xcb_window_t target,
    xcb_atom_t type,
    uint32_t d0,
    uint32_t d1 = 0,
    uint32_t d2 = 0,
    uint32_t d3 = 0,
    uint32_t d4 = 0
)
{
    xcb_connection_t* conn = conn_wrapper.get();
    xcb_client_message_event_t event{};
    event.response_type = XCB_CLIENT_MESSAGE;
    event.window = target;
    event.type = type;
    event.format = 32;
    event.data.data32[0] = d0;
    event.data.data32[1] = d1;
    event.data.data32[2] = d2;
    event.data.data32[3] = d3;
    event.data.data32[4] = d4;
    xcb_send_event(
        conn,
        0,
        conn_wrapper.root(),
        XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
        reinterpret_cast<char*>(&event)
    );
    xcb_flush(conn);
}

// The ICCCM withdrawal of a window its client unmapped, or never mapped.
inline void send_withdrawal(X11Connection& conn, xcb_window_t window)
{
    xcb_unmap_notify_event_t withdrawal{ };
    withdrawal.response_type = XCB_UNMAP_NOTIFY;
    withdrawal.event = conn.root();
    withdrawal.window = window;
    uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_send_event(conn.get(), 0, conn.root(), mask, reinterpret_cast<char const*>(&withdrawal));
}

inline std::optional<std::string> window_class(X11Connection& conn, xcb_window_t window)
{
    return get_window_property_string(conn.get(), window, intern_atom(conn.get(), "_LWM_WINDOW_CLASS"));
}

// Waits for the kind LWM publishes for a managed window: tiled, floating, dock or desktop.
inline bool wait_for_window_class(
    X11Connection& conn,
    xcb_window_t window,
    std::string_view expected,
    std::chrono::milliseconds timeout = kTimeout
)
{
    return wait_for_condition([&] { return window_class(conn, window) == expected; }, timeout);
}

enum class StateAction : uint32_t
{
    remove,
    add,
    toggle,
};

// Sends a _NET_WM_STATE request for one or two named states.
inline void request_state(
    X11Connection& conn,
    xcb_window_t window,
    StateAction action,
    char const* state,
    char const* second = nullptr
)
{
    send_client_message(
        conn,
        window,
        intern_atom(conn.get(), "_NET_WM_STATE"),
        static_cast<uint32_t>(action),
        intern_atom(conn.get(), state),
        second ? intern_atom(conn.get(), second) : XCB_NONE
    );
}

inline bool
wait_for_active_window(X11Connection& conn, xcb_window_t expected, std::chrono::milliseconds timeout = kTimeout)
{
    xcb_atom_t active = intern_atom(conn.get(), "_NET_ACTIVE_WINDOW");
    return wait_for_condition(
        [&] { return get_window_property_window(conn.get(), conn.root(), active) == expected; },
        timeout
    );
}

// Writes WM_HINTS with the ICCCM input field and, optionally, the urgency flag.
inline void set_wm_hints(X11Connection& conn, xcb_window_t window, bool input, bool urgent = false)
{
    xcb_icccm_wm_hints_t hints{ };
    hints.flags = XCB_ICCCM_WM_HINT_INPUT | (urgent ? XCB_ICCCM_WM_HINT_X_URGENCY : 0);
    hints.input = input;
    xcb_icccm_set_wm_hints(conn.get(), window, &hints);
    xcb_flush(conn.get());
}

// Maps a window and waits for the WM to manage and focus it.
inline bool map_until_active(X11Connection& conn, xcb_window_t window, std::chrono::milliseconds timeout = kTimeout)
{
    map_window(conn, window);
    return wait_for_active_window(conn, window, timeout);
}

inline std::optional<xcb_window_t> get_input_focus(X11Connection& conn)
{
    auto reply = lwm::reply(xcb_get_input_focus_reply(conn.get(), xcb_get_input_focus(conn.get()), nullptr));
    return reply ? std::optional{ reply->focus } : std::nullopt;
}

// Waits for the server's input focus, which decides keyboard delivery, not _NET_ACTIVE_WINDOW.
inline bool
wait_for_x_input_focus(X11Connection& conn, xcb_window_t expected, std::chrono::milliseconds timeout = kTimeout)
{
    return wait_for_condition([&] { return get_input_focus(conn) == expected; }, timeout);
}

// Outer geometry without the border; read the border with get_window_border_width().
inline std::optional<lwm::Geometry> get_window_geometry(X11Connection& conn, xcb_window_t window)
{
    auto cookie = xcb_get_geometry(conn.get(), window);
    auto reply = lwm::reply(xcb_get_geometry_reply(conn.get(), cookie, nullptr));
    if (!reply)
        return std::nullopt;

    lwm::Geometry result{
        .x = reply->x,
        .y = reply->y,
        .width = reply->width,
        .height = reply->height,
    };
    return result;
}

inline lwm::Geometry require_window_geometry(X11Connection& conn, xcb_window_t window)
{
    auto geometry = get_window_geometry(conn, window);
    REQUIRE(geometry);
    return *geometry;
}

inline std::optional<uint16_t> get_window_border_width(X11Connection& conn, xcb_window_t window)
{
    auto cookie = xcb_get_geometry(conn.get(), window);
    auto reply = lwm::reply(xcb_get_geometry_reply(conn.get(), cookie, nullptr));
    if (!reply)
        return std::nullopt;
    uint16_t result = reply->border_width;
    return result;
}

inline bool is_mapped(X11Connection& conn, xcb_window_t window)
{
    auto attributes = lwm::reply(xcb_get_window_attributes_reply(
        conn.get(), xcb_get_window_attributes(conn.get(), window), nullptr));
    bool mapped = attributes && attributes->map_state != XCB_MAP_STATE_UNMAPPED;
    return mapped;
}

// LWM hides a client by keeping it mapped right of the root.
inline bool is_hidden(X11Connection& conn, xcb_window_t window)
{
    auto geometry = lwm::reply(xcb_get_geometry_reply(conn.get(), xcb_get_geometry(conn.get(), window), nullptr));
    bool off_root = geometry && geometry->x >= conn.screen()->width_in_pixels;
    return off_root && is_mapped(conn, window);
}

inline bool wait_for_window_geometry(
    X11Connection& conn,
    xcb_window_t window,
    int16_t x,
    int16_t y,
    uint16_t width,
    uint16_t height,
    std::chrono::milliseconds timeout = kTimeout
)
{
    lwm::Geometry expected{ .x = x, .y = y, .width = width, .height = height };
    return wait_for_condition(
        [&conn, window, expected]() { return get_window_geometry(conn, window) == expected; },
        timeout
    );
}

// The middle of the gap between two side-by-side tiles, where a press drags the split.
inline std::pair<int16_t, int16_t> split_point(X11Connection& conn, xcb_window_t first, xcb_window_t second)
{
    auto left = require_window_geometry(conn, first), right = require_window_geometry(conn, second);
    if (left.x > right.x)
        std::swap(left, right);
    return {
        static_cast<int16_t>((left.x + left.width + right.x) / 2),
        static_cast<int16_t>(left.y + left.height / 2),
    };
}

// Whether another client, such as the WM during a drag, holds the pointer, by
// attempting an asynchronous grab of the root; a successful grab is kept.
inline uint8_t grab_pointer(X11Connection& conn)
{
    auto reply = lwm::reply(xcb_grab_pointer_reply(
        conn.get(),
        xcb_grab_pointer(
            conn.get(),
            0,
            conn.root(),
            XCB_EVENT_MASK_POINTER_MOTION,
            XCB_GRAB_MODE_ASYNC,
            XCB_GRAB_MODE_ASYNC,
            XCB_NONE,
            XCB_NONE,
            XCB_CURRENT_TIME
        ),
        nullptr
    ));
    REQUIRE(reply);
    return reply->status;
}

inline bool is_stacked_above(X11Connection& conn, xcb_window_t upper, xcb_window_t lower)
{
    auto cookie = xcb_query_tree(conn.get(), conn.root());
    auto reply = lwm::reply(xcb_query_tree_reply(conn.get(), cookie, nullptr));
    if (!reply)
        return false;

    int len = xcb_query_tree_children_length(reply.get());
    auto* children = xcb_query_tree_children(reply.get());
    auto* upper_it = std::find(children, children + len, upper);
    auto* lower_it = std::find(children, children + len, lower);
    bool result = upper_it != children + len && lower_it != children + len && upper_it > lower_it;
    return result;
}

inline std::optional<uint32_t> get_wm_state(X11Connection& conn, xcb_window_t window, xcb_atom_t wm_state)
{
    auto reply = xproperty::receive(
        conn.get(), xproperty::request(conn.get(), window, wm_state, wm_state, UINT32_MAX)
    );
    auto values = xproperty::words(reply, wm_state);
    return values.size() >= 2 ? std::optional{ values.front() } : std::nullopt;
}

// Sets both _NET_WM_NAME and WM_NAME, producing two PropertyNotify events.
inline void set_window_title(X11Connection& conn, xcb_window_t window, std::string const& title)
{
    xcb_atom_t net_wm_name = intern_atom(conn.get(), "_NET_WM_NAME");
    xcb_atom_t utf8_string = intern_atom(conn.get(), "UTF8_STRING");

    if (net_wm_name != XCB_NONE && utf8_string != XCB_NONE)
    {
        xcb_change_property(
            conn.get(),
            XCB_PROP_MODE_REPLACE,
            window,
            net_wm_name,
            utf8_string,
            8,
            static_cast<uint32_t>(title.size()),
            title.data()
        );
    }

    xcb_change_property(
        conn.get(),
        XCB_PROP_MODE_REPLACE,
        window,
        XCB_ATOM_WM_NAME,
        XCB_ATOM_STRING,
        8,
        static_cast<uint32_t>(title.size()),
        title.data()
    );
    xcb_flush(conn.get());
}

inline void set_transient_for(X11Connection& conn, xcb_window_t window, xcb_window_t parent)
{
    set_property(conn, window, "WM_TRANSIENT_FOR", XCB_ATOM_WINDOW, { &parent, 1 });
}

inline void set_window_desktop(X11Connection& conn, xcb_window_t window, uint32_t desktop)
{
    set_property(conn, window, "_NET_WM_DESKTOP", XCB_ATOM_CARDINAL, { &desktop, 1 });
}

inline std::optional<xcb_keycode_t> first_keycode_for_keysym(X11Connection& conn, xcb_keysym_t keysym)
{
    xcb_key_symbols_t* key_symbols = xcb_key_symbols_alloc(conn.get());
    if (!key_symbols)
        return std::nullopt;

    xcb_keycode_t* keycodes = xcb_key_symbols_get_keycode(key_symbols, keysym);
    std::optional<xcb_keycode_t> result;
    if (keycodes && keycodes[0] != XCB_NO_SYMBOL)
        result = keycodes[0];

    free(keycodes);
    xcb_key_symbols_free(key_symbols);
    return result;
}

// XTEST input goes through the server's real grabs, unlike synthetic SendEvent input.
inline bool send_key(X11Connection& conn, xcb_keysym_t key)
{
    auto key_code = first_keycode_for_keysym(conn, key);
    if (!key_code)
        return false;

    xcb_test_fake_input(conn.get(), XCB_KEY_PRESS, *key_code, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_test_fake_input(conn.get(), XCB_KEY_RELEASE, *key_code, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_flush(conn.get());
    return true;
}

inline bool send_key_chord(X11Connection& conn, xcb_keysym_t modifier, xcb_keysym_t key)
{
    auto modifier_code = first_keycode_for_keysym(conn, modifier);
    auto key_code = first_keycode_for_keysym(conn, key);
    if (!modifier_code || !key_code)
        return false;

    xcb_test_fake_input(conn.get(), XCB_KEY_PRESS, *modifier_code, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_test_fake_input(conn.get(), XCB_KEY_PRESS, *key_code, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_test_fake_input(conn.get(), XCB_KEY_RELEASE, *key_code, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_test_fake_input(conn.get(), XCB_KEY_RELEASE, *modifier_code, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_flush(conn.get());
    return true;
}

// Moves the pointer to (root_x, root_y), then clicks `button` while holding `modifier`.
inline bool send_mouse_chord(X11Connection& conn, xcb_keysym_t modifier, uint8_t button, int16_t root_x, int16_t root_y)
{
    auto modifier_code = first_keycode_for_keysym(conn, modifier);
    if (!modifier_code)
        return false;

    xcb_test_fake_input(conn.get(), XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, conn.root(), root_x, root_y, 0);
    xcb_test_fake_input(conn.get(), XCB_KEY_PRESS, *modifier_code, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_test_fake_input(conn.get(), XCB_BUTTON_PRESS, button, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_test_fake_input(conn.get(), XCB_BUTTON_RELEASE, button, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_test_fake_input(conn.get(), XCB_KEY_RELEASE, *modifier_code, XCB_CURRENT_TIME, conn.root(), 0, 0, 0);
    xcb_flush(conn.get());
    return true;
}

// Sends a synthetic root pointer event (SendEvent) without touching the real pointer or grabs.
// `type` is XCB_BUTTON_PRESS, XCB_BUTTON_RELEASE, or XCB_MOTION_NOTIFY; `button` is ignored for motion.
inline void send_pointer_event(
    X11Connection& conn,
    uint8_t type,
    int16_t x,
    int16_t y,
    uint8_t button = 1,
    xcb_window_t child = XCB_NONE,
    uint16_t state = 0
)
{
    xcb_button_press_event_t event{ };
    event.response_type = type;
    event.detail = type == XCB_MOTION_NOTIFY ? 0 : button;
    event.root = event.event = conn.root();
    event.child = child;
    event.root_x = event.event_x = x;
    event.root_y = event.event_y = y;
    event.state = state;
    event.same_screen = 1;
    uint32_t mask = type == XCB_MOTION_NOTIFY ? XCB_EVENT_MASK_POINTER_MOTION
        : type == XCB_BUTTON_PRESS            ? XCB_EVENT_MASK_BUTTON_PRESS
                                              : XCB_EVENT_MASK_BUTTON_RELEASE;
    xcb_send_event(conn.get(), 0, conn.root(), mask, reinterpret_cast<char*>(&event));
    xcb_flush(conn.get());
}

// Removes every queued event and returns copies of those of one type, or of all with
// type 0. A copy keeps its SendEvent bit in response_type.
template <class Event = xcb_generic_event_t> std::vector<Event> drain_events(X11Connection& conn, uint8_t type = 0)
{
    std::vector<Event> events;
    while (auto event = lwm::reply(xcb_poll_for_event(conn.get())))
        if (type == 0 || (event->response_type & 0x7f) == type)
            events.push_back(reinterpret_cast<Event const&>(*event));
    return events;
}

inline std::string make_temp_dir()
{
    std::filesystem::path base = std::filesystem::temp_directory_path() / "lwm-test-XXXXXX";
    std::string tmpl = base.string();
    std::vector<char> buffer(tmpl.begin(), tmpl.end());
    buffer.push_back('\0');
    char* result = mkdtemp(buffer.data());
    if (!result)
        return "";
    return std::string(result);
}

// Sends one command as lwmctl does, from a new requester window on `conn`, without
// waiting for its reply. Returns the requester, which receives _LWM_REPLY. Tests of
// malformed requests choose another property type or format.
inline xcb_window_t
queue_ipc_request(X11Connection& conn, std::string_view command, char const* type = "UTF8_STRING", uint8_t format = 8)
{
    auto request = intern_atom(conn.get(), "_LWM_COMMAND");
    xcb_window_t requester = xcb_generate_id(conn.get());
    uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(conn.get(), 0, requester, conn.root(), -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &events);
    xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, requester, request, intern_atom(conn.get(), type), format,
                        command.size() / (format / 8), command.data());
    lwm::send_message(conn.get(), wm_owner(conn), request, XCB_EVENT_MASK_NO_EVENT, { .data32 = { requester } });
    xcb_flush(conn.get());
    return requester;
}

// Sends one command from a private connection and returns the raw reply; nullopt
// without a reply in time.
inline std::optional<std::string> send_ipc_command(
    std::string const& command,
    std::chrono::milliseconds timeout = kTimeout,
    char const* type = "UTF8_STRING",
    uint8_t format = 8
)
{
    X11Connection conn;
    if (!conn.ok() || wm_owner(conn) == XCB_NONE)
        return std::nullopt;
    auto reply = intern_atom(conn.get(), "_LWM_REPLY");
    auto utf8 = intern_atom(conn.get(), "UTF8_STRING");
    auto requester = queue_ipc_request(conn, command, type, format);
    std::optional<std::string> response;
    wait_for_condition(
        [&]
        {
            while (auto* event = xcb_poll_for_event(conn.get()))
            {
                auto const* property = reinterpret_cast<xcb_property_notify_event_t const*>(event);
                if ((event->response_type & ~0x80) == XCB_PROPERTY_NOTIFY && property->atom == reply
                    && property->state == XCB_PROPERTY_NEW_VALUE)
                {
                    response = xproperty::text(conn.get(), requester, reply, utf8);
                }
                free(event);
            }
            return response.has_value();
        },
        timeout
    );
    return response;
}

// Ownership is advertised before adoption; serving IPC proves startup completion.
inline bool wait_for_wm_ready(X11Connection& conn, std::chrono::milliseconds timeout = kTimeout)
{
    return wait_for_condition(
        [&]
        {
            auto current = supporting_wm_window(conn);
            if (!current || *current == XCB_NONE || *current != wm_owner(conn))
                return false;
            auto atom = intern_atom(conn.get(), "_NET_SUPPORTING_WM_CHECK");
            return get_window_property_window(conn.get(), *current, atom) == current
                && send_ipc_command("version", timeout).value_or("").starts_with("ok ");
        },
        timeout
    );
}

inline std::filesystem::path find_test_executable_path(std::string_view name)
{
    if (name == "lwm")
        return LWM_BINARY_PATH;
    if (name == "lwmctl")
        return LWMCTL_BINARY_PATH;
    return {};
}

inline bool write_text_file(std::filesystem::path const& path, std::string_view content)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec)
        return false;

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;

    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return out.good();
}

inline std::string read_text_file(std::filesystem::path const& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return "";

    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct CommandResult
{
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
};

inline std::optional<CommandResult> run_command(
    std::filesystem::path const& executable,
    std::vector<std::string> const& args,
    std::vector<std::pair<std::string, std::string>> const& env_overrides = { },
    std::vector<std::string> const& unset_env = { }
)
{
    if (!std::filesystem::exists(executable))
        return std::nullopt;

    int stdout_pipe[2] = { -1, -1 };
    int stderr_pipe[2] = { -1, -1 };
    if (pipe2(stdout_pipe, O_CLOEXEC) != 0 || pipe2(stderr_pipe, O_CLOEXEC) != 0)
    {
        if (stdout_pipe[0] != -1)
        {
            close(stdout_pipe[0]);
            close(stdout_pipe[1]);
        }
        if (stderr_pipe[0] != -1)
        {
            close(stderr_pipe[0]);
            close(stderr_pipe[1]);
        }
        return std::nullopt;
    }

    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(stdout_pipe[1], STDOUT_FILENO);
        dup2(stderr_pipe[1], STDERR_FILENO);
        close(stdout_pipe[0]);
        close(stdout_pipe[1]);
        close(stderr_pipe[0]);
        close(stderr_pipe[1]);

        for (auto const& key : unset_env) unsetenv(key.c_str());
        for (auto const& [key, value] : env_overrides)
        {
            setenv(key.c_str(), value.c_str(), 1);
        }

        std::vector<std::string> owned_args;
        owned_args.reserve(args.size() + 1);
        owned_args.push_back(executable.string());
        owned_args.insert(owned_args.end(), args.begin(), args.end());

        std::vector<char*> argv;
        argv.reserve(owned_args.size() + 1);
        for (auto& arg : owned_args) argv.push_back(arg.data());
        argv.push_back(nullptr);

        execv(executable.c_str(), argv.data());
        _exit(127);
    }

    close(stdout_pipe[1]);
    close(stderr_pipe[1]);

    if (pid < 0)
    {
        close(stdout_pipe[0]);
        close(stderr_pipe[0]);
        return std::nullopt;
    }
    CommandResult result;
    std::array<pollfd, 2> fds{
        { { stdout_pipe[0], POLLIN, 0 }, { stderr_pipe[0], POLLIN, 0 } }
    };
    for (auto& fd : fds) fcntl(fd.fd, F_SETFL, fcntl(fd.fd, F_GETFL) | O_NONBLOCK);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    int status = 0;
    bool exited = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
        poll(fds.data(), fds.size(), 10);
        for (size_t i = 0; i < fds.size(); ++i)
        {
            auto& fd = fds[i];
            if (fd.fd < 0)
                continue;
            std::array<char, 4096> buffer;
            ssize_t count = read(fd.fd, buffer.data(), buffer.size());
            if (count > 0)
                (i == 0 ? result.stdout_text : result.stderr_text).append(buffer.data(), count);
            else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
            {
                close(fd.fd);
                fd.fd = -1;
            }
        }
        if (!exited)
            exited = waitpid(pid, &status, WNOHANG) == pid;
        if (exited && fds[0].fd < 0 && fds[1].fd < 0)
            break;
    }
    bool complete = exited && fds[0].fd < 0 && fds[1].fd < 0;
    for (auto& fd : fds)
        if (fd.fd >= 0)
            close(fd.fd);
    if (!exited)
    {
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        { }
    }
    if (!complete)
    {
        result.stderr_text += "\nTest command timed out";
        return result;
    }
    if (WIFEXITED(status))
        result.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        result.exit_code = 128 + WTERMSIG(status);

    return result;
}

class LwmProcess
{
public:
    explicit LwmProcess(
        std::string display,
        std::string config_contents = {},
        std::vector<std::string> startup_args = {},
        int stderr_fd = -1,
        std::filesystem::path executable = find_test_executable_path("lwm"),
        std::vector<std::pair<std::string, std::string>> env = {}
    )
        : display_(std::move(display))
        , config_home_(make_temp_dir())
        , runtime_dir_(make_temp_dir())
    {
        if (executable.empty())
            return;

        if (!config_contents.empty() && !write_config(config_contents))
            return;

        pid_ = fork();
        if (pid_ == 0)
        {
            int diagnostics = stderr_fd >= 0 ? dup(stderr_fd)
                : open((std::filesystem::path(runtime_dir_) / "stderr").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (diagnostics >= 0)
            {
                dup2(diagnostics, STDERR_FILENO);
                close(diagnostics);
            }
            if (!display_.empty())
                setenv("DISPLAY", display_.c_str(), 1);
            if (!config_home_.empty())
                setenv("XDG_CONFIG_HOME", config_home_.c_str(), 1);
            if (!runtime_dir_.empty())
                setenv("XDG_RUNTIME_DIR", runtime_dir_.c_str(), 1);
            for (auto const& [key, value] : env) setenv(key.c_str(), value.c_str(), 1);

            std::vector<std::string> owned_args;
            owned_args.reserve(startup_args.size() + 1);
            owned_args.push_back(executable.string());
            owned_args.insert(owned_args.end(), { "--log-target", "stderr" });
            owned_args.insert(owned_args.end(), startup_args.begin(), startup_args.end());
            std::vector<char*> argv;
            argv.reserve(owned_args.size() + 1);
            for (std::string& arg : owned_args) argv.push_back(arg.data());
            argv.push_back(nullptr);
            execv(executable.c_str(), argv.data());
            _exit(127);
        }
        if (pid_ < 0)
            pid_ = -1;
    }

    ~LwmProcess()
    {
        stop();
        if (!config_home_.empty())
        {
            std::error_code ec;
            std::filesystem::remove_all(config_home_, ec);
        }
        if (!runtime_dir_.empty())
        {
            std::error_code ec;
            std::filesystem::remove_all(runtime_dir_, ec);
        }
    }

    LwmProcess(LwmProcess const&) = delete;
    LwmProcess& operator=(LwmProcess const&) = delete;

    LwmProcess(LwmProcess&& other) noexcept
        : pid_(other.pid_)
        , display_(std::move(other.display_))
        , config_home_(std::move(other.config_home_))
        , runtime_dir_(std::move(other.runtime_dir_))
    {
        other.pid_ = -1;
        other.config_home_.clear();
        other.runtime_dir_.clear();
    }

    bool running() const
    {
        if (pid_ <= 0)
            return false;
        siginfo_t info{};
        return waitid(P_PID, pid_, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == 0;
    }
    std::string diagnostics() const
    {
        return read_text_file(std::filesystem::path(runtime_dir_) / "stderr");
    }
    pid_t pid() const { return pid_; }
    std::filesystem::path config_path() const { return std::filesystem::path(config_home_) / "lwm" / "config.toml"; }
    std::string const& runtime_dir() const { return runtime_dir_; }
    std::string const& display() const { return display_; }

    bool write_config(std::string_view content) const { return write_text_file(config_path(), content); }

    std::optional<int> wait_for_exit(std::chrono::milliseconds timeout)
    {
        if (pid_ <= 0)
            return std::nullopt;
        int status = 0;
        bool exited = wait_for_condition([&] { return waitpid(pid_, &status, WNOHANG) == pid_; }, timeout);
        if (!exited)
            return std::nullopt;
        pid_ = -1;
        return status;
    }

    void stop()
    {
        if (pid_ <= 0)
            return;

        kill(pid_, SIGTERM);
        bool exited = wait_for_exit(std::chrono::milliseconds(1000)).has_value();
        if (!exited)
        {
            kill(pid_, SIGKILL);
            waitpid(pid_, nullptr, 0);
        }
        pid_ = -1;
    }

private:
    pid_t pid_ = -1;
    std::string display_;
    std::string config_home_;
    std::string runtime_dir_;
};

// A connection to the test display. Only missing optional infrastructure may skip.
inline X11Connection connect_display()
{
    if (!X11TestEnvironment::instance().available())
        SKIP("X11 test server not available");
    X11Connection conn;
    REQUIRE(conn.ok());
    return conn;
}

// Starts a WM on the test display and waits until it serves; a broken WM fails.
inline LwmProcess start_wm(
    X11Connection& conn,
    std::string config = { },
    std::vector<std::string> args = { },
    int stderr_fd = -1,
    std::filesystem::path executable = find_test_executable_path("lwm"),
    std::vector<std::pair<std::string, std::string>> env = { }
)
{
    LwmProcess wm(
        X11TestEnvironment::instance().display(),
        std::move(config),
        std::move(args),
        stderr_fd,
        std::move(executable),
        std::move(env)
    );
    // The WM_S0 selection and its owner window die with a previous WM.
    bool ready =
        wait_for_condition([&] { return !wm.running() || wait_for_wm_ready(conn, std::chrono::milliseconds(10)); });
    INFO(wm.diagnostics());
    REQUIRE(wm.running());
    REQUIRE(ready);
    return wm;
}

struct TestEnvironment
{
    X11Connection conn;
    LwmProcess wm;

    static TestEnvironment create(std::string config = { })
    {
        auto conn = connect_display();
        auto wm = start_wm(conn, std::move(config));
        return TestEnvironment{ std::move(conn), std::move(wm) };
    }
};

inline std::filesystem::path lwmctl_executable_path()
{
    auto path = find_test_executable_path("lwmctl");
    REQUIRE(std::filesystem::exists(path));
    return path;
}

inline std::optional<CommandResult> run_lwmctl(LwmProcess const& wm, std::vector<std::string> const& args)
{
    return run_command(lwmctl_executable_path(), args, { { "DISPLAY", wm.display() } });
}

} // namespace lwm::test
