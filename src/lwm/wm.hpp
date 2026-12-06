#pragma once

#include "lwm/config/config.hpp"
#include "lwm/core/connection.hpp"
#include "lwm/core/ewmh.hpp"
#include "lwm/core/command.hpp"
#include "lwm/core/state.hpp"
#include <deque>
#include <expected>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace lwm {

// ButtonPress is exclusive: selecting it alongside an application's mask can
// reject the whole ChangeWindowAttributes request. Use passive client grabs for
// clicks; ReplayPointer skips ancestor grabs, so root grabs alone are insufficient.
// PointerMotion is shared and lets focus-following recover when an application
// selected motion events before another window took focus. Every observed role
// shares this interest; only its property reads and management effects differ.
constexpr uint32_t kObservedWindowEventMask =
    XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_POINTER_MOTION;

enum class RunResult
{
    Exit,
    Restart,
    Failed
};

// The imperative shell around State: it translates X input and IPC requests
// into State operations, and completion projects State onto the X server.
class WindowManager
{
public:
    WindowManager(Config config, std::string config_path);

    RunResult run();
    std::string const& restart_binary() const { return restart_binary_; }

private:
    // Atoms outside xcb-ewmh's set, interned once at startup.
    struct Atoms
    {
        xcb_atom_t wm_state;
        xcb_atom_t wm_delete_window;
        xcb_atom_t wm_take_focus;
        xcb_atom_t wm_change_state;
        xcb_atom_t wm_s0;
        xcb_atom_t lwm_command;
        xcb_atom_t lwm_reply;
        xcb_atom_t lwm_window_class;
        xcb_atom_t lwm_state;
        xcb_atom_t lwm_restart;
    };

    // Last published window state outside plain properties; forget an externally
    // changed field to reconcile it. Domain decisions must use State, not caches.
    struct Output
    {
        bool mapped = false;
        std::optional<State::Presentation> presentation; ///< Last submitted server rectangle and border
        std::optional<uint32_t> border_color;
        std::optional<bool> urgent; ///< Urgency mirrored into the application's WM_HINTS
    };

    using StateUpdates = std::vector<std::pair<xcb_window_t, WindowStates>>;

    Connection conn_;
    Ewmh ewmh_;
    Atoms atoms_{ };
    State state_;
    std::unordered_map<xcb_window_t, Output> outputs_;
    // Last submitted bytes (nullopt records deletion), or the owned EWMH states
    // successfully merged into a shared property. Neither records refused writes.
    // An unknown property is always written, so a fresh WM replaces stale values.
    // The sequence is LWM's write, or the read that found the value current: a
    // notification carrying a later one is another client's change.
    struct Published
    {
        std::variant<std::optional<std::string>, WindowStates> value;
        uint32_t sequence = 0;
    };
    std::map<std::pair<xcb_window_t, xcb_atom_t>, Published> properties_;
    std::string config_path_;
    xcb_window_t wm_window_ = XCB_NONE; ///< Owns WM_S0, the EWMH supporting check and IPC
    std::optional<restart::Snapshot> handoff_; ///< Predecessor state, consumed during startup adoption

    // Obligations of the current operation that are not projections of state.
    std::set<xcb_window_t> configure_replies_;
    // Properties a client request concerned. Each is rewritten even when State
    // refused the request or nothing changed: clients such as Wine wait for it.
    std::set<std::pair<xcb_window_t, xcb_atom_t>> property_replies_;
    bool restack_requested_ = false;
    bool monitors_dirty_ = false;
    // Republish window properties a client rewrote (urgency hints, shared
    // _NET_WM_STATE). State changes are tracked by revision.
    bool republish_properties_ = false;
    uint64_t published_revision_ = UINT64_MAX;

    // Events read during synchronous requests, dispatched in order by the event loop.
    std::deque<xcb_generic_event_t> deferred_events_;
    bool pointer_grabbed_ = false; ///< Taken before a drag begins; completion releases it once State has none
    std::optional<RunResult> stop_; ///< Set when the event loop should end
    std::string restart_binary_;
    // Latest key, button, motion or crossing time. User time reflects interaction,
    // never property churn.
    uint32_t last_input_time_ = XCB_CURRENT_TIME;
    xcb_cursor_t cursor_default_ = XCB_NONE;
    xcb_cursor_t cursor_resize_h_ = XCB_NONE;
    xcb_cursor_t cursor_resize_v_ = XCB_NONE;
    xcb_cursor_t current_root_cursor_ = XCB_NONE;

    // wm.cpp: process, X setup, and X reads
    void intern_atoms();
    void create_wm_window();
    void create_cursors();
    void setup_root();
    void claim_wm_ownership();
    void grab_buttons();
    void grab_keys();
    Config const& config() const { return state_.config(); }
    Topology discover_topology();
    void refresh_topology();
    void defer_queued_events();
    void sync_events();
    std::vector<xcb_window_t> root_children();
    std::vector<xcb_window_t> root_children(xcb_query_tree_cookie_t cookie);
    void dispatch_event(xcb_generic_event_t const& event);
    std::expected<void, std::string> reload_config(std::string_view source);
    bool launch_program(std::vector<std::string> const& command, std::string_view source);
    void close_window(xcb_window_t window);
    uint32_t server_time();
    void set_root_cursor(xcb_cursor_t cursor);

    // wm_observe.cpp: X reads. Requests are pipelined; decoders are shared by
    // batch admission and single-property updates.
    // Adoption requires viewability.
    std::vector<WindowObservation> observe(std::span<xcb_window_t const> windows, bool adopting);
    std::vector<xcb_atom_t> read_protocols(xcb_window_t window) const;
    uint32_t read_user_time(xcb_window_t window) const;
    std::optional<Geometry> read_window_geometry(xcb_window_t window) const;
    void handle_property_notify(xcb_property_notify_event_t const& event);

    // wm_manage.cpp: admission adapters
    void scan_existing_windows(bool restarted);
    void manage(WindowObservation const& observed);
    void restore_clients(); ///< Move hidden clients back on screen before releasing X

    // wm_transition.cpp: operation completion and publication
    void complete_transition();
    bool publish_clients(std::vector<State::Projected> const& clients);
    bool write_geometry(xcb_window_t window, Output& output, State::Presentation const& presentation);
    void send_configure_notify(xcb_window_t window, State::Presentation const& presentation);
    bool publish(
        xcb_window_t window, xcb_atom_t property, xcb_atom_t type, uint8_t format, std::optional<std::string_view> bytes
    );
    bool publish(xcb_window_t window, xcb_atom_t property, xcb_atom_t type, std::span<uint32_t const> words);
    // The submitted request's sequence; nothing when the server would refuse it.
    std::optional<uint32_t> write_property(
        xcb_window_t window,
        xcb_atom_t property,
        xcb_atom_t type,
        uint8_t format,
        std::optional<std::string_view> bytes
    );
    bool states_current(Client const& client) const;
    void publish_states(StateUpdates const& updates);
    void publish_properties(Client const& client, Output& output, StateUpdates& updates);
    void publish_urgency(Client const& client, Output& output);
    void publish_fixtures();
    void publish_root();
    struct StackingRepair
    {
        std::vector<xcb_window_t> order;
        xcb_query_tree_cookie_t tree;
    };
    std::optional<StackingRepair> request_stacking(State::FullscreenVisibility const& fullscreen, bool reassert);
    std::optional<uint32_t> restack(StackingRepair const& repair);
    void restore_withdrawn(xcb_window_t window, State::Presentation const& presentation);
    std::vector<xcb_window_t> withdraw_removed();
    // Drops LWM's button grab and event selection on a window it no longer tracks.
    void release_window(xcb_window_t window);
    void forget_withdrawn(std::span<xcb_window_t const> windows);
    void commit_focus();

    // wm_events.cpp: X event handlers
    void handle_event(xcb_generic_event_t const& event);
    void handle_map_request(xcb_map_request_event_t const& e);
    void handle_enter_notify(xcb_enter_notify_event_t const& e);
    void handle_motion_notify(xcb_motion_notify_event_t const& e);
    void handle_button_press(xcb_button_press_event_t const& e);
    void handle_key_press(xcb_key_press_event_t const& e);
    void handle_client_message(xcb_client_message_event_t const& e);
    void handle_restack_message(xcb_client_message_event_t const& e);
    void handle_wm_state_change(xcb_client_message_event_t const& e);
    void handle_moveresize_window(xcb_client_message_event_t const& e);
    void handle_wm_moveresize(xcb_client_message_event_t const& e);
    void handle_configure_request(xcb_configure_request_event_t const& e);
    bool grab_pointer(xcb_cursor_t cursor = XCB_NONE);
    bool release_pointer(); ///< Whether a grab ended, generating crossings to drain
    void begin_interaction(State::Interaction const& interaction, int16_t x, int16_t y, uint8_t button);
    xcb_cursor_t split_cursor(State::SplitHit const& split) const;

    // wm_actions.cpp: the one executor for key bindings and IPC
    // Window actions act on `active`: the active window, or for a mouse binding the
    // client State chose, which is none over the root.
    std::expected<void, std::string> execute(Action const& action, std::string_view source, xcb_window_t active);
    void warp_to_monitor(Monitor const& monitor);

    // wm_ipc.cpp
    void handle_command(xcb_window_t requester);
    std::string handle_request(std::string_view text);
    std::string state_json() const;

    // wm_restart.cpp
    bool release_predecessor();
    void prepare_restart();
};

} // namespace lwm
