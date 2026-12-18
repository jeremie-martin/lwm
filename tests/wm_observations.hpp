#pragma once
#include "x11_test_harness.hpp"
#include <nlohmann/json.hpp>

namespace lwm::test {
// Sends an IPC command that must succeed and returns its complete reply.
inline std::string ipc_ok(std::string const& command)
{
    auto reply = send_ipc_command(command);
    REQUIRE(reply);
    INFO(command << " -> " << *reply);
    REQUIRE(reply->starts_with("ok"));
    return *reply;
}

// Hides a window the only way LWM hides one: focusing it and stashing it.
inline void stash(xcb_window_t window)
{
    ipc_ok("window focus " + std::to_string(window));
    ipc_ok("scratchpad stash");
}

// Sends a query that must succeed and returns its JSON value.
inline nlohmann::json ipc_json(std::string const& command)
{
    auto reply = ipc_ok(command);
    REQUIRE(reply.starts_with("ok "));
    return nlohmann::json::parse(reply.substr(3));
}

// Tiled members of one workspace, as `window list` reports them.
inline int tiled_count(size_t workspace, size_t monitor = 0)
{
    auto windows = ipc_json("window list").at("windows");
    return static_cast<int>(std::ranges::count_if(windows, [&](auto const& window) {
        return window.at("kind") == "tiled" && window.at("monitor") == monitor && window.at("workspace") == workspace;
    }));
}

// A WM lifetime is identified by its WM_S0 owner window once it has published
// state. A successor connects while its predecessor's resources still exist,
// so its window ID always differs.
inline std::optional<std::string> wm_instance(X11Connection& conn)
{
    auto owner = wm_owner(conn);
    auto state = xproperty::receive(
        conn.get(),
        xproperty::request(conn.get(), owner, intern_atom(conn.get(), "_LWM_STATE"), XCB_GET_PROPERTY_TYPE_ANY, 0)
    );
    bool published = state && state->type != XCB_NONE;
    return owner != XCB_NONE && published ? std::optional{ std::to_string(owner) } : std::nullopt;
}

inline bool wait_for_wm_restart(
    X11Connection& conn,
    std::string const& previous,
    std::chrono::milliseconds timeout = std::chrono::seconds(5)
)
{
    return wait_for_condition(
        [&]
        {
            auto current = wm_instance(conn);
            return current && *current != previous;
        },
        timeout
    );
}

// Sends a restarting command, such as "restart" or an exec that may fail, and waits
// until the successor, or the recovered WM, serves.
inline void restart_wm(X11Connection& conn, std::string const& command = "restart")
{
    auto previous = wm_instance(conn);
    REQUIRE(previous);
    ipc_ok(command);
    REQUIRE(wait_for_wm_restart(conn, *previous));
}

// Use only on a managed window whose title does not participate in rules.
// The WM observes this title after earlier events sent on this X connection.
// Reading it through IPC proves handling/completion, unlike an X client roundtrip.
inline void observe_title_after_events(X11Connection& conn, xcb_window_t window)
{
    static uint64_t sequence = 0;
    auto title = "test-event-marker-" + std::to_string(++sequence);
    auto name = intern_atom(conn.get(), "_NET_WM_NAME");
    auto utf8 = intern_atom(conn.get(), "UTF8_STRING");
    xcb_change_property(conn.get(), XCB_PROP_MODE_REPLACE, window, name, utf8, 8, title.size(), title.data());
    xcb_flush(conn.get());
    REQUIRE(wait_for_condition(
        [&]
        {
            auto reply = send_ipc_command("window list");
            if (!reply)
                return false;
            REQUIRE(reply->starts_with("ok "));
            auto snapshot = nlohmann::json::parse(reply->substr(3));
            for (auto const& entry : snapshot.at("windows"))
                if (entry.at("id") == window && entry.at("title") == title)
                    return true;
            return false;
        },
        std::chrono::seconds(2)
    ));
}
} // namespace lwm::test
