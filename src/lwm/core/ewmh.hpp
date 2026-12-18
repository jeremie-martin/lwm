#pragma once

#include "connection.hpp"
#include "types.hpp"
#include <array>
#include <span>
#include <inplace_vector>
#include <xcb/xcb_ewmh.h>

namespace lwm {

// Owns the EWMH connection, the WM's other atoms, its advertisement and atom
// conversions; completion writes the properties.
class Ewmh
{
public:
    // Atoms outside xcb-ewmh's set.
    struct Atoms
    {
        xcb_atom_t wm_state, wm_delete_window, wm_take_focus, wm_change_state, wm_s0;
        xcb_atom_t lwm_command, lwm_reply, lwm_window_class, lwm_state, lwm_restart;
        xcb_atom_t net_wm_state_focused;
    };

    explicit Ewmh(Connection& conn);
    ~Ewmh();

    Ewmh(Ewmh const&) = delete;
    Ewmh& operator=(Ewmh const&) = delete;

    // Name the WM's window as the supporting window and advertise the supported
    // atoms, including LWM's extensions.
    void advertise(xcb_window_t check);

    // Only floating clients can move and resize.
    std::span<xcb_atom_t const> actions(bool tiled) const
    {
        return std::span(actions_).first(actions_.size() - (tiled ? 2 : 0));
    }

    // Decode the _NET_WM_STATE atoms LWM understands.
    WindowStates states(std::span<xcb_atom_t const> atoms) const;
    using StateAtoms = std::inplace_vector<xcb_atom_t, std::to_underlying(WindowState::Count)>;
    StateAtoms state_atoms(WindowStates enabled) const;

    // First recognized _NET_WM_WINDOW_TYPE atom, or Normal.
    WindowType window_type(std::span<xcb_atom_t const> atoms) const;

    xcb_ewmh_connection_t* get() const { return &ewmh_; }
    Atoms atoms{ };

private:
    Connection& conn_;
    mutable xcb_ewmh_connection_t ewmh_; // mutable: XCB EWMH API isn't const-correct
    std::array<xcb_atom_t, 10> actions_;
    std::array<xcb_atom_t, std::to_underlying(WindowType::Normal) + 1> type_atoms_;
    std::array<xcb_atom_t, StateAtoms::capacity()> state_atoms_{ }; ///< Indexed by WindowState
};

} // namespace lwm
