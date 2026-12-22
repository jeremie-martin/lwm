#include "lwm/core/log.hpp"
#include "lwm/core/xproperty.hpp"
#include "wm.hpp"
#include <algorithm>
#include <rfl/Rename.hpp>
#include <rfl/json/write.hpp>

namespace lwm {

namespace {

// Query records are the IPC wire schema; field order is the JSON order.
struct WorkspaceView
{
    size_t index;
    std::string_view name;
    bool current;
    std::string_view layout;
    double ratio; ///< Root split ratio
};
struct MonitorView
{
    size_t index;
    std::string_view name;
    size_t current_workspace;
    std::vector<WorkspaceView> workspaces;
};
struct WorkspaceList
{
    size_t focused_monitor;
    std::vector<MonitorView> monitors;
};
struct WindowView
{
    uint32_t id;
    size_t monitor, workspace;
    std::string_view kind;
    rfl::Rename<"class", std::string_view> wm_class;
    std::string_view instance, title;
    bool focused, fullscreen, urgent, sticky, iconic;
};
struct WindowList
{
    uint32_t focused;
    std::vector<WindowView> windows;
};
struct NamedView
{
    std::string_view name;
    uint32_t window;
    bool pending;
};
struct ScratchpadList
{
    std::vector<NamedView> named;
    std::vector<xcb_window_t> pool;
};
struct StateView
{
    WorkspaceList workspaces;
    WindowList windows;
    ScratchpadList scratchpads;
};
// Public JSON is ASCII: valid Unicode is escaped, invalid bytes become U+FFFD.
// Private snapshots retain opaque X metadata independently of this display view.
template <typename T> std::string json(T const& value)
{
    return rfl::json::write(value, YYJSON_WRITE_ALLOW_INVALID_UNICODE | YYJSON_WRITE_ESCAPE_UNICODE);
}

StateView view(State const& state)
{
    StateView view{ { state.focused_monitor(), { } }, { state.active_window(), { } }, { { }, state.scratchpad_pool() } };
    for (auto const& [m, monitor] : state.monitors() | std::views::enumerate)
    {
        std::vector<WorkspaceView> workspaces;
        for (auto const& [w, workspace] : monitor.workspaces | std::views::enumerate)
            workspaces.push_back({ static_cast<size_t>(w),
                                   state.config().workspaces[w],
                                   std::cmp_equal(w, monitor.current_workspace),
                                   layout_strategy_str(workspace.layout_strategy),
                                   workspace.ratio(0, state.config().layout.default_ratio) });
        view.workspaces.monitors.push_back(
            { static_cast<size_t>(m), monitor.name, monitor.current_workspace, std::move(workspaces) }
        );
    }
    for (auto const* c : state.clients_by_order())
        view.windows.windows.push_back({ c->id,
                                         c->monitor,
                                         c->workspace,
                                         client_kind_str(*c),
                                         c->wm_class,
                                         c->wm_class_name,
                                         c->name,
                                         c->id == state.active_window(),
                                         c->fullscreen(),
                                         c->urgency.active(),
                                         c->sticky,
                                         c->iconic });
    for (auto const& config : state.config().scratchpads)
    {
        auto it = state.scratchpads().find(config.name);
        bool used = it != state.scratchpads().end();
        auto window = used ? it->second.window : xcb_window_t{ XCB_NONE };
        view.scratchpads.named.push_back({ config.name, window, used && window == XCB_NONE });
    }
    return view;
}

} // namespace

// A requester window carries one command in _LWM_COMMAND. Read-and-delete keeps
// the WM stateless per caller; the reply follows completion on this connection,
// so the X server applies every effect before the caller can observe the reply.
void WindowManager::handle_command(xcb_window_t requester)
{
    auto* c = conn_.get();
    auto utf8 = conn_.ewmh()->UTF8_STRING;
    auto request = xproperty::receive(
        c,
        xcb_get_property(c, 1, requester, conn_.atoms.lwm_command, utf8, 0, command::max_request_bytes / 4)
    );
    if (!request || request->type == XCB_NONE)
        return; // Not a request: the property is missing or the window is gone.
    // A longer request is read truncated at the limit, which the parser rejects as too large.
    auto text = xproperty::string(request, utf8);
    auto parsed = text ? command::parse_command(*text) : std::unexpected("request must be UTF-8 text");
    std::expected<std::string, std::string> response = parsed.and_then(
        [&](command::Request const& request) -> std::expected<std::string, std::string>
        {
            if (auto* action = std::get_if<Action>(&request))
                return execute(*action, "ipc", state_.active_window()).transform([] { return std::string(); });
            switch (std::get<command::Query>(request))
            {
                case command::Query::Version:
                    return LWM_VERSION;
                case command::Query::WorkspaceList:
                    return json(view(state_).workspaces);
                case command::Query::WindowList:
                    return json(view(state_).windows);
                case command::Query::ScratchpadList:
                    return json(view(state_).scratchpads);
                case command::Query::State:
                    return state_json();
            }
            std::unreachable();
        }
    );
    complete_transition();
    auto reply = !response ? "error " + response.error() : response->empty() ? "ok" : "ok " + *response;
    if (!write_property(requester, conn_.atoms.lwm_reply, utf8, 8, reply))
        write_property(requester, conn_.atoms.lwm_reply, utf8, 8, "error response too large");
}

// The exposed state, also published as _LWM_STATE for watchers.
std::string WindowManager::state_json() const
{
    return json(view(state_));
}

} // namespace lwm
