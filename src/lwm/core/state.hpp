#pragma once

#include "floating.hpp"
#include "restart.hpp"
#include "types.hpp"
#include "lwm/layout/layout.hpp"
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace lwm {

// Owns domain state. Const views and named mutations preserve membership and
// claims; visibility, fullscreen ownership, and classification are derived.
class State
{
public:
    using Clients = std::unordered_map<xcb_window_t, Client>;
    using Fixtures = std::unordered_map<xcb_window_t, Fixture>;

    // Derived for one read pass, never retained between operations.
    // Ancestry is independent of iconic/workspace eligibility.
    struct FullscreenVisibility
    {
        std::vector<xcb_window_t> owners;
        std::unordered_set<xcb_window_t> exempt;

        bool suppressed(Client const& client) const
        {
            return owners[client.monitor] != XCB_NONE && !exempt.contains(client.id);
        }
    };

    // A pointer interaction. The shell holds the pointer grab while one exists.
    struct WindowDrag
    {
        xcb_window_t window;
        bool tiled;
        size_t monitor;
        size_t workspace;
        Geometry start_geometry;
        floating::ResizeEdge edges;
    };
    struct SplitDrag
    {
        size_t monitor;
        size_t workspace;
        SplitHitResult split;
        Geometry area;
        LayoutStrategy strategy;
        std::vector<xcb_window_t> participants;
    };
    struct Drag
    {
        std::variant<WindowDrag, SplitDrag> operation;
        int16_t start_x, start_y;
        int16_t last_x, last_y;
        uint8_t button; ///< Zero accepts any release (unspecified EWMH button)
        int32_t dx() const { return last_x - start_x; }
        int32_t dy() const { return last_y - start_y; }
    };
    struct SplitHit
    {
        SplitHitResult hit;
        size_t monitor;
    };
    // An interaction to begin once the shell holds the pointer.
    struct Grip
    {
        xcb_window_t window;
        floating::ResizeEdge edges;
    };
    using Interaction = std::variant<Grip, SplitHit>;
    struct Press
    {
        bool consumed; ///< The client does not receive the click
        std::optional<Interaction> interaction;
        std::optional<Action> action; ///< A binding's action, run after this press
        xcb_window_t subject = XCB_NONE; ///< The client that action targets; none over no client
    };

    enum class RelocationGeometry
    {
        Preserve,  ///< The caller already chose the floating rectangle
        Center,    ///< Center on the target workarea when the monitor changes
        Translate, ///< Keep the offset within the workarea when the monitor changes
    };

    // Registry and admission
    Clients const& clients() const { return clients_; }
    Fixtures const& fixtures() const { return fixtures_; }
    std::vector<Monitor> const& monitors() const { return monitors_; }
    Client const* find(xcb_window_t id) const;
    Client const& require(xcb_window_t id) const;
    Fixture const* find_fixture(xcb_window_t id) const;
    std::vector<Client const*> clients_by_order() const;
    // Established identity wins: saved fixtures keep their role and saved
    // clients stay clients. Only newcomers choose a role from current metadata.
    struct Admission
    {
        Admission(restart::Snapshot const* saved = nullptr);
        WindowRole role(WindowObservation const& window) const;

        restart::Snapshot const* snapshot;
        std::unordered_map<xcb_window_t, ClientIntent const*> clients;
        std::unordered_map<xcb_window_t, FixtureIntent const*> fixtures;
    };
    // A live map: classify, register, place and focus one window. Docks and
    // desktops become fixtures; popups stay unregistered for the shell to map.
    void admit(WindowObservation const& window);
    // Startup: register the whole scene, restore a valid predecessor graph,
    // place newcomers, and choose focus. A pointer selects the initial monitor.
    void adopt(
        std::vector<WindowObservation> const& windows,
        Admission const& admission,
        std::optional<std::pair<int16_t, int16_t>> pointer = std::nullopt
    );
    // The candidate's placement must be valid; tiled clients join their workspace.
    void insert(Client client);
    // Dock reservations shape every monitor's workarea while the dock is registered.
    void insert_fixture(xcb_window_t id, WindowRole role, DockStrut strut = { });
    void reserve(xcb_window_t id, DockStrut strut);
    void erase(xcb_window_t id);
    // Records a close request and returns whether to kill the client: it cannot be
    // asked to close, or was asked already. Otherwise the shell asks it.
    bool close(xcb_window_t id, bool deletable);

    // Configuration and topology
    // Layout, scratchpad slots, matching rules and the workspace count follow
    // the installed configuration.
    Config const& config() const { return config_; }
    // The monitor less the deepest dock reservation on each edge.
    Geometry working_area(Monitor const& monitor) const;
    void configure(Config config);
    // Rebind workspaces by output name and reassign clients. A changed topology
    // fits floating rectangles into the new workareas and clears monitor hints.
    void replace_topology(Topology topology);
    // EWMH desktops are monitor-major: monitor * workspaces + workspace.
    uint32_t desktop_index(size_t monitor, size_t workspace) const;
    // A concrete desktop on an existing monitor; the sticky value is not a placement.
    std::optional<std::pair<size_t, size_t>> desktop_placement(uint32_t desktop) const;

    // Derived views. Layout and visibility are never written back into clients.
    uint64_t revision() const { return revision_; }
    // Monotonic bounds for registration and completed focus ranks.
    uint64_t next_order() const { return next_order_; }
    uint64_t next_recency() const { return next_recency_; }
    uint64_t next_claim() const { return next_claim_; }
    bool in_view(Client const& client) const;
    std::vector<xcb_window_t> fullscreen_owners() const;
    FullscreenVisibility fullscreen_visibility() const;
    bool visible(Client const& client) const;
    // Hot loops share fullscreen owners and descendant membership.
    bool visible(Client const& client, FullscreenVisibility const& fullscreen) const;
    // Another window owns fullscreen here and this client is not its descendant.
    bool suppressed(Client const& client) const;
    static bool accepts_focus(Client const& client) { return client.accepts_input || client.supports_take_focus; }
    bool focusable(Client const& client) const;
    bool focusable(Client const& client, FullscreenVisibility const& fullscreen) const;
    // Geometry: the model places frames; borders are drawn inside them.
    // A presentation is the X window rectangle and border inside a frame.
    struct Presentation
    {
        Geometry geometry;
        uint32_t border;
        bool operator==(Presentation const&) const = default;
    };
    // End this client's preview, derive its withdrawal geometry, then relinquish
    // ownership. Destruction uses erase() and needs no geometry restoration.
    std::optional<Presentation> withdraw(xcb_window_t id);
    // One immutable per-pass view per managed client, in registration order.
    // A presentation means visible; absence means hidden.
    struct Projected
    {
        Client const* client;
        std::optional<Presentation> presentation;
    };
    std::vector<Projected> project(FullscreenVisibility const& fullscreen) const;
    // Merge projected clients with fixtures for _NET_CLIENT_LIST.
    std::vector<xcb_window_t> registered_windows(std::span<Projected const> clients) const;
    Presentation presentation(Client const& client) const;
    // The presented frame, and the normal frame that presentation states derive from.
    Geometry frame(Client const& client) const;
    Geometry normal_geometry(Client const& client) const;
    uint32_t border_color(Client const& client) const;

    // Focus
    xcb_window_t active_window() const { return active_window_; }
    size_t focused_monitor() const { return focused_monitor_; }
    // Focus shows an iconic client and selects its workspace. Unknown clients and
    // clients without input or WM_TAKE_FOCUS are refused; NONE releases focus until a
    // later choice, which settling does not override.
    void focus(xcb_window_t id, uint32_t time = 0, bool record_user_time = true);
    // Activation shows any client the same way and focuses it if it accepts focus;
    // otherwise focus stays with, or falls back to, a window on its monitor.
    void activate(xcb_window_t id, uint32_t time = 0);
    bool cycle_focus(bool forward);
    void focus_monitor(size_t monitor);
    // Focus the adjacent monitor or move a client there. Return the pointer
    // destination only when navigation calls for a warp.
    std::optional<std::pair<int32_t, int32_t>> navigate_monitor(int direction, xcb_window_t move = XCB_NONE);
    // Outside drags, focus follows the pointer into visible clients; elsewhere
    // the pointer selects the monitor under it and releases focus there.
    void hover(xcb_window_t window, int16_t x, int16_t y);
    // Settle one operation: end a drag whose context changed, then resolve
    // eligibility, recency and user time for the final focus. input_time is the
    // latest observed input timestamp. Publication reuses the same visibility.
    struct Settlement
    {
        bool focus_requested;
        FullscreenVisibility fullscreen;
    };
    Settlement settle(uint32_t input_time = 0);

    // Placement and mode
    // Moving the active client follows a shown destination or chooses replacement
    // focus on the source monitor. Hidden destinations remember tile preference.
    std::expected<void, std::string> relocate(
        xcb_window_t id,
        size_t monitor,
        size_t workspace,
        RelocationGeometry geometry = RelocationGeometry::Preserve,
        std::optional<size_t> tile_index = std::nullopt
    );
    void floating(xcb_window_t id, bool enabled);
    // The user's float toggle focuses the client; it leaves fullscreen and iconic
    // clients alone. Leaving floating also leaves maximize.
    void toggle_floating(xcb_window_t id);
    void geometry(xcb_window_t id, Geometry rectangle);
    void swap_tiles(size_t monitor, size_t a, size_t b);
    // Swap the focused monitor's current tile with the eligible tile `offset`
    // positions away; monocle focuses it instead, since every slot is shared.
    void swap_tile(int offset);

    // Client state
    void iconic(xcb_window_t id, bool enabled);
    void sticky(xcb_window_t id, bool enabled);
    // Assignment is idempotent. Entering fullscreen establishes a claim.
    void fullscreen(xcb_window_t id, bool enabled);
    // An interaction enables fullscreen and renews priority, even if already enabled.
    void request_fullscreen(xcb_window_t id);
    void maximize(xcb_window_t id, bool horizontal, bool vertical);
    void modal(xcb_window_t id, bool enabled);
    void layer(xcb_window_t id, LayerHint hint);
    void skip_taskbar(xcb_window_t id, bool enabled);
    void skip_pager(xcb_window_t id, bool enabled);
    // Enabling is ignored for the active client, which already has attention.
    void urgency(xcb_window_t id, bool Urgency::* source, bool enabled);
    void fullscreen_monitors(xcb_window_t id, std::optional<FullscreenMonitors> value);

    // Application and pager requests, already decoded by the shell
    // _NET_WM_STATE: read the complete request first; fullscreen dominates maximize.
    void request_states(xcb_window_t id, StateChange change, WindowStates requested);
    // _NET_ACTIVE_WINDOW. Application requests against another active client need a
    // timestamp no older than its user time: the newer of its recorded focus and its
    // observed _NET_WM_USER_TIME. Refusals demand attention. No request surfaces a
    // window suppressed by the fullscreen owner of its placement.
    void request_activation(xcb_window_t id, bool application, uint32_t timestamp, uint32_t active_user_time = 0);
    bool activation_competes(xcb_window_t id, bool application) const;
    // _NET_WM_DESKTOP: a concrete desktop pins the placement; the sticky value sticks.
    void request_desktop(xcb_window_t id, uint32_t desktop);
    // _NET_CURRENT_DESKTOP names a monitor and one of its workspaces.
    void switch_desktop(uint32_t desktop);
    // An application's ConfigureRequest; tiled and fullscreen clients keep WM-owned geometry.
    void configure_request(xcb_window_t id, GeometryRequest request);
    // A pager's _NET_MOVERESIZE_WINDOW changes the normal floating rectangle.
    void moveresize_request(xcb_window_t id, GeometryRequest request);
    // A WM_HINTS urgency that differs from combined urgency is the
    // application's request.
    void hint_urgency(xcb_window_t id, bool urgent);

    // Metadata updates resolve classification defaults, parent placement,
    // changed rule actions and pending scratchpad claims.
    void title(xcb_window_t id, std::string value);
    void window_class(xcb_window_t id, std::string instance, std::string name);
    void window_type(xcb_window_t id, WindowType type);
    void transient(xcb_window_t id, xcb_window_t parent);
    void size_hints(xcb_window_t id, SizeHints hints, std::optional<Geometry> unmanaged_parent = std::nullopt);
    void focus_hints(xcb_window_t id, bool input, bool take_focus);

    // Workspaces
    // Valid no-ops succeed with false; invalid destinations leave State untouched.
    std::expected<bool, std::string> switch_workspace(size_t monitor, size_t workspace);
    // Focused-monitor workspace navigation.
    void cycle_workspace(int step);
    void toggle_workspace();
    void layout(size_t monitor, LayoutStrategy strategy);
    void ratio(size_t monitor, SplitAddress address, double value);
    // The focused monitor's root split, within the configured ratio bounds.
    bool set_ratio(double value);
    void adjust_ratio(double delta);
    void reset_ratios(size_t monitor);

    // Scratchpads: the named slots and the pool are the only membership records.
    std::vector<NamedScratchpad> const& named_scratchpads() const { return named_scratchpads_; }
    std::vector<xcb_window_t> const& scratchpad_pool() const { return scratchpad_pool_; }
    NamedScratchpad const* named_scratchpad(std::string_view name) const;
    NamedScratchpad const* scratchpad_claim(xcb_window_t id) const;
    bool pooled(xcb_window_t id) const;
    void claim_scratchpad(xcb_window_t id, ScratchpadConfig const& config);
    // Returns the configuration whose command the shell should launch, if any.
    std::expected<ScratchpadConfig const*, std::string> toggle_scratchpad(std::string_view name);
    void scratchpad_pending(std::string_view name, bool pending);
    bool pool_scratchpad(xcb_window_t id);
    // Hide the client in the pool. Claims, fullscreen, iconic and dragged
    // clients are left alone.
    void stash(xcb_window_t id);
    // Recall or focus the pool target; an active local target rotates the pool.
    void cycle_scratchpad_pool();

    // Pointer interactions. Domain changes start only after the shell acquires
    // the grab; a drag ends when its client or split context stops existing.
    std::optional<Drag> const& drag() const { return drag_; }
    // A button press on a window (NONE for bare root): mouse bindings, click to
    // focus, and gap clicks that resize or (double or Ctrl click) reset a split.
    Press press(xcb_window_t window, int16_t x, int16_t y, uint8_t button, uint16_t modifiers, uint32_t time);
    // _NET_WM_MOVERESIZE moves or resizes floating clients; cancel ends the same window's drag.
    std::optional<Interaction> moveresize(xcb_window_t id, floating::ResizeEdge edges) const;
    void cancel_moveresize(xcb_window_t id);
    void begin_drag(Interaction const& interaction, int16_t x, int16_t y, uint8_t button);
    std::optional<SplitHit> split_at(int16_t x, int16_t y) const;
    void drag_to(int16_t x, int16_t y);
    // Commit applies a tiled drop; a split drag's ratio is already applied.
    void end_drag(bool commit);
    // The initiating button's release, or any for a zero button, drops the drag at the pointer.
    void release(int16_t x, int16_t y, uint8_t button);

    // Exec handoff
    restart::Snapshot snapshot() const;

    // Publication reads a frozen model; Debug builds reject mutation meanwhile.
    void freeze() { frozen_ = true; }
    void thaw() { frozen_ = false; }

private:
    struct FocusRequest
    {
        uint32_t time;
        bool record_user_time;
    };

    Config config_;
    Topology topology_; ///< Server order supplies Xinerama head indices
    Clients clients_;
    Fixtures fixtures_;
    std::vector<Monitor> monitors_;
    std::vector<NamedScratchpad> named_scratchpads_;
    std::vector<xcb_window_t> scratchpad_pool_;
    xcb_window_t active_window_ = XCB_NONE;
    size_t focused_monitor_ = 0;
    std::optional<FocusRequest> focus_request_;
    std::vector<xcb_window_t> focus_cycle_;
    bool focus_released_ = false; ///< Focus was deliberately cleared, not left without a candidate
    std::optional<Drag> drag_;
    uint64_t next_order_ = 0;
    uint64_t next_recency_ = 1;
    uint64_t next_claim_ = 1;
    uint64_t revision_ = 0;
    bool frozen_ = false;

    // Mutation bookkeeping
    void mutated();
    Client& edit(xcb_window_t id);
    // A field assignment advances the revision only when the value changes.
    template <typename T, typename V> bool assign(T& field, V&& value)
    {
        if (field == value)
            return false;
        mutated();
        field = std::forward<V>(value);
        return true;
    }
    uint64_t register_window(xcb_window_t id);
    void attach(Client const& client, std::optional<size_t> index = std::nullopt);
    std::optional<TileSlot> detach(Client const& client);

    // Admission, rules and metadata
    std::optional<uint64_t> classify(WindowObservation const& window, Admission const& admission);
    Client& register_client(WindowObservation const& window, ClientIntent intent);
    ScratchpadConfig const* install(WindowObservation const& window, uint64_t order, bool live);
    // A positioned frame, or a size to center once its parent has been placed.
    struct PlacementGeometry
    {
        Geometry frame;
        std::optional<xcb_window_t> anchor; ///< NONE centers on the workarea, nullopt keeps the origin
    };
    std::optional<PlacementGeometry> prepare_placement(xcb_window_t id, SizeHints const& hints);
    std::optional<PlacementGeometry> size_hint_geometry(xcb_window_t id, SizeHints const& hints, bool initial);
    Geometry resolve_geometry(xcb_window_t id, PlacementGeometry const& placement, std::optional<Geometry> unmanaged_parent) const;
    void finish_placement(xcb_window_t id, PlacementGeometry const& placement, std::optional<Geometry> unmanaged_parent);
    void apply_rule(xcb_window_t id, PlacementGeometry* placement = nullptr);
    void apply_default_mode(xcb_window_t id);
    bool match_rule(xcb_window_t id);
    void reapply_rules();
    void restore_graph(restart::Snapshot const& snapshot);
    void reconcile_metadata(xcb_window_t id);

    // Configuration and topology
    void rebind(bool heads_changed = false);
    void forget_missing_tile_slot(Client& client) const;

    void erase_ratio(size_t monitor, SplitAddress address);

    // Views and geometry
    Layout layout() const { return { config_.appearance.padding, config_.layout }; }
    bool shows(size_t monitor, size_t workspace) const;
    // Eligible tiles of the current workspace, then sticky tiles of others.
    bool participates(Client const& tile, FullscreenVisibility const& fullscreen) const
    {
        return !tile.fullscreen() && visible(tile, fullscreen);
    }
    std::vector<xcb_window_t> tiled_participants(size_t monitor, FullscreenVisibility const& fullscreen) const;
    template <typename Eligible>
    std::vector<xcb_window_t> workspace_tiles(size_t monitor, size_t workspace, Eligible eligible) const;
    Geometry fullscreen_geometry(Client const& client) const;
    Presentation presentation(Client const& client, Geometry frame) const;
    // Keep one pixel of window inside the frame; entry uses the largest X extent.
    uint32_t border(Client const& client, Geometry frame = { 0, 0, UINT16_MAX, UINT16_MAX }) const;
    Geometry resize_frame(Client const& client, Geometry frame, std::optional<uint16_t> width, std::optional<uint16_t> height) const;
    void request_geometry(xcb_window_t id, Geometry rectangle);
    void set_mode(xcb_window_t id, bool floating);

    // Focus and client state
    void show(Client const& client);
    void select_focus(xcb_window_t id, uint32_t time = 0, bool record_user_time = true);
    void focus_fallback(size_t monitor, bool record_user_time = true);

    // Scratchpads
    auto* slot(this auto& self, std::string_view name)
    {
        auto& slots = self.named_scratchpads_;
        auto it = std::ranges::find(slots, name, &NamedScratchpad::name);
        return it == slots.end() ? nullptr : &*it;
    }
    bool is_scratchpad(xcb_window_t id) const { return scratchpad_claim(id) || pooled(id); }
    ScratchpadConfig const* match_scratchpad(Client const& client, bool pending_only = false) const;
    bool claim_pending_scratchpad(xcb_window_t id);
    bool toggle_claim(xcb_window_t id, ScratchpadConfig const* config = nullptr);
    void show_scratchpad(xcb_window_t id, ScratchpadConfig const* config = nullptr);
    void release_scratchpad(xcb_window_t id);
    void reconcile_scratchpads();

    // Pointer interactions
    struct GapClick
    {
        uint32_t time;
        SplitAddress address;
        std::string output;
        size_t workspace;
    };
    std::optional<GapClick> gap_click_; ///< The last gap click, for double clicks
    bool can_drag(xcb_window_t id) const;
    bool drag_valid(FullscreenVisibility const& fullscreen) const;
    std::optional<Geometry> drag_preview(Client const& client) const;
};

} // namespace lwm
