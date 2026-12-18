// Admission adapters: observe windows, let State decide their roles, then
// install the X resources each role needs.

#include "lwm/core/xproperty.hpp"
#include "wm.hpp"
#include <algorithm>

namespace lwm {

// Before X is released, hidden clients move back to the rectangle they would have if shown.
void WindowManager::restore_clients()
{
    auto clients = state_.project(state_.fullscreen_visibility());
    for (auto& [client, presentation] : clients)
        if (!presentation)
            presentation = state_.presentation(*client);
    publish_clients(clients);
}

void WindowManager::scan_existing_windows(bool restarted)
{
    // Every managed client is mapped, so an unmapped one has withdrawn.
    auto windows = observe(root_children(), true);

    std::optional<std::pair<int16_t, int16_t>> pointer;
    if (!restarted)
        if (auto query = reply(xcb_query_pointer_reply(conn_.get(), xcb_query_pointer(conn_.get(), conn_.screen()->root), nullptr)))
            pointer = { query->root_x, query->root_y };
    state_.adopt(windows, handoff_ ? &*handoff_ : nullptr, pointer);
    handoff_.reset();
    for (auto const& window : windows) manage(window);
}

// X resources follow the role State chose; observation already selected its
// events. Mapping is observed, not inferred from the admission path.
void WindowManager::manage(WindowObservation const& observed)
{
    auto window = observed.id;
    if (!state_.find(window))
    {
        // Fixtures and popups keep their own geometry, so they map at once. A fixture
        // is tracked until it withdraws; a popup keeps nothing of LWM's.
        auto const* fixture = state_.find_fixture(window);
        if (fixture)
            outputs_.try_emplace(window);
        else
            release_window(window);
        // Desktops start below every sibling, not just below managed clients.
        if (uint32_t below = XCB_STACK_MODE_BELOW; fixture && fixture->role == WindowRole::Desktop)
            xcb_configure_window(conn_.get(), window, XCB_CONFIG_WINDOW_STACK_MODE, &below);
        if (!observed.mapped)
            xcb_map_window(conn_.get(), window);
        return;
    }
    // Seed publication with what the window already carries.
    auto& output = outputs_[window];
    output.mapped = observed.mapped;
    output.urgent = observed.urgent;
    xcb_grab_button(
        conn_.get(),
        0,
        window,
        XCB_EVENT_MASK_BUTTON_PRESS,
        XCB_GRAB_MODE_SYNC,
        XCB_GRAB_MODE_ASYNC,
        XCB_NONE,
        XCB_NONE,
        XCB_BUTTON_INDEX_ANY,
        XCB_MOD_MASK_ANY
    );
    xcb_ewmh_set_frame_extents(ewmh_.get(), window, 0, 0, 0, 0);
}

} // namespace lwm
