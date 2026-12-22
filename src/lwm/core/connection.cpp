#include "connection.hpp"
#include "command.hpp"
#include <algorithm>
#include <stdexcept>

namespace lwm {

Connection::Connection()
{
    std::pair<char const*, xcb_atom_t*> const names[] = {
        {              "WM_STATE",             &atoms.wm_state },
        {      "WM_DELETE_WINDOW",     &atoms.wm_delete_window },
        {         "WM_TAKE_FOCUS",        &atoms.wm_take_focus },
        {       "WM_CHANGE_STATE",      &atoms.wm_change_state },
        {                 "WM_S0",                &atoms.wm_s0 },
        {   command::command_atom,          &atoms.lwm_command },
        {     command::reply_atom,            &atoms.lwm_reply },
        {     "_LWM_WINDOW_CLASS",     &atoms.lwm_window_class },
        {     command::state_atom,            &atoms.lwm_state },
        {          "_LWM_RESTART",          &atoms.lwm_restart },
        { "_NET_WM_STATE_FOCUSED", &atoms.net_wm_state_focused },
    };
    auto* cookies = xcb_ewmh_init_atoms(get(), &ewmh_);
    bool interned = intern_atoms(get(), names);
    if (!keysyms_ || !xcb_ewmh_init_atoms_replies(&ewmh_, cookies, nullptr) || !interned)
        throw std::runtime_error("Failed to initialize atoms and key symbols");
    // Sending QueryVersion also makes xcb cache the extension's event base.
    auto cookie = xcb_randr_query_version(get(), XCB_RANDR_MAJOR_VERSION, XCB_RANDR_MINOR_VERSION);
    auto version = reply(xcb_randr_query_version_reply(get(), cookie, nullptr));
    auto const* extension = xcb_get_extension_data(get(), &xcb_randr_id);
    if (!version || !extension || !extension->present
        || std::pair{ version->major_version, version->minor_version } < std::pair{ 1U, 5U })
        throw std::runtime_error("The X server lacks RandR 1.5");
    randr_event_base_ = extension->first_event;
    auto& e = ewmh_;
    actions_ = { e._NET_WM_ACTION_CLOSE,         e._NET_WM_ACTION_CHANGE_DESKTOP, e._NET_WM_ACTION_STICK,
                 e._NET_WM_ACTION_FULLSCREEN,    e._NET_WM_ACTION_ABOVE,          e._NET_WM_ACTION_BELOW,
                 e._NET_WM_ACTION_MAXIMIZE_VERT, e._NET_WM_ACTION_MAXIMIZE_HORZ,  e._NET_WM_ACTION_MOVE,
                 e._NET_WM_ACTION_RESIZE };
    type_atoms_ = { e._NET_WM_WINDOW_TYPE_DESKTOP,      e._NET_WM_WINDOW_TYPE_DOCK,
                    e._NET_WM_WINDOW_TYPE_TOOLBAR,      e._NET_WM_WINDOW_TYPE_MENU,
                    e._NET_WM_WINDOW_TYPE_UTILITY,      e._NET_WM_WINDOW_TYPE_SPLASH,
                    e._NET_WM_WINDOW_TYPE_DIALOG,       e._NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
                    e._NET_WM_WINDOW_TYPE_POPUP_MENU,   e._NET_WM_WINDOW_TYPE_TOOLTIP,
                    e._NET_WM_WINDOW_TYPE_NOTIFICATION, e._NET_WM_WINDOW_TYPE_COMBO,
                    e._NET_WM_WINDOW_TYPE_DND,          e._NET_WM_WINDOW_TYPE_NORMAL };
    state_atoms_ = { e._NET_WM_STATE_FULLSCREEN,
                     e._NET_WM_STATE_ABOVE,
                     e._NET_WM_STATE_BELOW,
                     e._NET_WM_STATE_STICKY,
                     e._NET_WM_STATE_MODAL,
                     e._NET_WM_STATE_SKIP_TASKBAR,
                     e._NET_WM_STATE_SKIP_PAGER,
                     e._NET_WM_STATE_MAXIMIZED_HORZ,
                     e._NET_WM_STATE_MAXIMIZED_VERT,
                     e._NET_WM_STATE_HIDDEN,
                     e._NET_WM_STATE_DEMANDS_ATTENTION,
                     atoms.net_wm_state_focused };
}

// Keep advertised atoms aligned with the implemented contract in X11.md.
void Connection::advertise(xcb_window_t check)
{
    xcb_ewmh_set_supporting_wm_check(&ewmh_, root(), check);
    xcb_ewmh_set_supporting_wm_check(&ewmh_, check, check);
    std::vector<xcb_atom_t> supported = {
        ewmh_._NET_SUPPORTED,
        ewmh_._NET_SUPPORTING_WM_CHECK,
        ewmh_._NET_WM_NAME,
        ewmh_._NET_NUMBER_OF_DESKTOPS,
        ewmh_._NET_DESKTOP_NAMES,
        ewmh_._NET_CURRENT_DESKTOP,
        ewmh_._NET_ACTIVE_WINDOW,
        ewmh_._NET_CLIENT_LIST,
        ewmh_._NET_CLIENT_LIST_STACKING,
        ewmh_._NET_WM_DESKTOP,
        ewmh_._NET_DESKTOP_VIEWPORT,
        ewmh_._NET_DESKTOP_GEOMETRY,
        ewmh_._NET_WORKAREA,
        ewmh_._NET_WM_STATE,
        ewmh_._NET_CLOSE_WINDOW,
        ewmh_._NET_WM_FULLSCREEN_MONITORS,
        ewmh_._NET_WM_WINDOW_TYPE,
        ewmh_._NET_WM_STRUT,
        ewmh_._NET_WM_STRUT_PARTIAL,
        ewmh_._NET_FRAME_EXTENTS,
        ewmh_._NET_REQUEST_FRAME_EXTENTS,
        ewmh_._NET_WM_ALLOWED_ACTIONS,
        ewmh_._NET_MOVERESIZE_WINDOW,
        ewmh_._NET_WM_MOVERESIZE,
        ewmh_._NET_RESTACK_WINDOW,
        ewmh_._NET_WM_USER_TIME,
        ewmh_._NET_WM_USER_TIME_WINDOW,
    };

    supported.append_range(type_atoms_);
    supported.append_range(actions_);
    supported.append_range(state_atoms_);
    supported.push_back(atoms.lwm_window_class);
    xcb_ewmh_set_supported(&ewmh_, 0, supported.size(), supported.data());
}

WindowStates Connection::states(std::span<xcb_atom_t const> atoms) const
{
    WindowStates states;
    for (size_t i = 0; i < state_atoms_.size(); ++i)
        states.set(static_cast<WindowState>(i), std::ranges::contains(atoms, state_atoms_[i]));
    return states;
}

Connection::StateAtoms Connection::state_atoms(WindowStates enabled) const
{
    StateAtoms result;
    for (size_t i = 0; i < state_atoms_.size(); ++i)
        if (enabled.has(static_cast<WindowState>(i)))
            result.push_back(state_atoms_[i]);
    return result;
}

WindowType Connection::window_type(std::span<xcb_atom_t const> atoms) const
{
    for (auto atom : atoms)
        if (auto it = std::ranges::find(type_atoms_, atom); it != type_atoms_.end())
            return static_cast<WindowType>(it - type_atoms_.begin());
    return WindowType::Normal;
}

} // namespace lwm
