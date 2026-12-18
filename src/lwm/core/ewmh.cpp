#include "ewmh.hpp"
#include "xconnection.hpp"
#include <algorithm>

namespace lwm {
Ewmh::Ewmh(Connection& conn)
    : conn_(conn)
{
    xcb_intern_atom_cookie_t* cookies = xcb_ewmh_init_atoms(conn_.get(), &ewmh_);
    auto focused_cookie = xcb_intern_atom(conn_.get(), 0, 21, "_NET_WM_STATE_FOCUSED");
    bool initialized = xcb_ewmh_init_atoms_replies(&ewmh_, cookies, nullptr);
    auto focused = reply(xcb_intern_atom_reply(conn_.get(), focused_cookie, nullptr));
    if (!initialized || !focused)
        throw std::runtime_error("Failed to initialize EWMH atoms");
    auto& e = ewmh_;
    actions_ = { e._NET_WM_ACTION_CLOSE,         e._NET_WM_ACTION_CHANGE_DESKTOP,
                 e._NET_WM_ACTION_STICK,         e._NET_WM_ACTION_FULLSCREEN,
                 e._NET_WM_ACTION_ABOVE,         e._NET_WM_ACTION_BELOW,
                 e._NET_WM_ACTION_MAXIMIZE_VERT, e._NET_WM_ACTION_MAXIMIZE_HORZ,
                 e._NET_WM_ACTION_MOVE,          e._NET_WM_ACTION_RESIZE };
    // Indexed by WindowType, just as state_atoms_ is indexed by WindowState.
    type_atoms_ = { e._NET_WM_WINDOW_TYPE_DESKTOP,      e._NET_WM_WINDOW_TYPE_DOCK,
                    e._NET_WM_WINDOW_TYPE_TOOLBAR,      e._NET_WM_WINDOW_TYPE_MENU,
                    e._NET_WM_WINDOW_TYPE_UTILITY,      e._NET_WM_WINDOW_TYPE_SPLASH,
                    e._NET_WM_WINDOW_TYPE_DIALOG,       e._NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
                    e._NET_WM_WINDOW_TYPE_POPUP_MENU,   e._NET_WM_WINDOW_TYPE_TOOLTIP,
                    e._NET_WM_WINDOW_TYPE_NOTIFICATION, e._NET_WM_WINDOW_TYPE_COMBO,
                    e._NET_WM_WINDOW_TYPE_DND,          e._NET_WM_WINDOW_TYPE_NORMAL };
    state_atoms_ = { e._NET_WM_STATE_FULLSCREEN,     e._NET_WM_STATE_ABOVE,          e._NET_WM_STATE_BELOW,
                     e._NET_WM_STATE_STICKY,         e._NET_WM_STATE_MODAL,          e._NET_WM_STATE_SKIP_TASKBAR,
                     e._NET_WM_STATE_SKIP_PAGER,     e._NET_WM_STATE_MAXIMIZED_HORZ, e._NET_WM_STATE_MAXIMIZED_VERT,
                     e._NET_WM_STATE_HIDDEN,         e._NET_WM_STATE_DEMANDS_ATTENTION, focused->atom };
}

Ewmh::~Ewmh() { xcb_ewmh_connection_wipe(&ewmh_); }

// Keep advertised atoms aligned with the implemented contract in X11.md.
void Ewmh::advertise(xcb_window_t check, xcb_atom_t window_class)
{
    xcb_ewmh_set_supporting_wm_check(&ewmh_, conn_.screen()->root, check);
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
    supported.push_back(window_class);
    xcb_ewmh_set_supported(&ewmh_, 0, supported.size(), supported.data());
}

WindowStates Ewmh::states(std::span<xcb_atom_t const> atoms) const
{
    WindowStates states;
    for (size_t i = 0; i < state_atoms_.size(); ++i)
        states.set(static_cast<WindowState>(i), std::ranges::contains(atoms, state_atoms_[i]));
    return states;
}

Ewmh::StateAtoms Ewmh::atoms(WindowStates enabled) const
{
    StateAtoms atoms;
    for (size_t i = 0; i < state_atoms_.size(); ++i)
        if (enabled.has(static_cast<WindowState>(i)))
            atoms.push_back(state_atoms_[i]);
    return atoms;
}

WindowType Ewmh::window_type(std::span<xcb_atom_t const> atoms) const
{
    for (auto atom : atoms)
        if (auto it = std::ranges::find(type_atoms_, atom); it != type_atoms_.end())
            return static_cast<WindowType>(it - type_atoms_.begin());
    return WindowType::Normal;
}

} // namespace lwm
