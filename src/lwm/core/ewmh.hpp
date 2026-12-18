#pragma once

#include "connection.hpp"
#include "types.hpp"
#include <array>
#include <span>
#include <inplace_vector>
#include <xcb/xcb_ewmh.h>

namespace lwm {

// Owns the EWMH connection, the WM's advertisement and atom conversions; completion
// writes the properties.
class Ewmh
{
public:
    explicit Ewmh(Connection& conn);
    ~Ewmh();

    Ewmh(Ewmh const&) = delete;
    Ewmh& operator=(Ewmh const&) = delete;

    // Name the WM's window as the supporting window and advertise the supported
    // atoms, including LWM's extensions.
    void advertise(xcb_window_t check, xcb_atom_t window_class);

    // Only floating clients can move and resize.
    std::span<xcb_atom_t const> actions(bool tiled) const
    {
        return std::span(actions_).first(actions_.size() - (tiled ? 2 : 0));
    }

    // Decode the _NET_WM_STATE atoms LWM understands.
    WindowStates states(std::span<xcb_atom_t const> atoms) const;
    using StateAtoms = std::inplace_vector<xcb_atom_t, std::to_underlying(WindowState::Count)>;
    StateAtoms atoms(WindowStates enabled) const;

    // First recognized _NET_WM_WINDOW_TYPE atom, or Normal.
    WindowType window_type(std::span<xcb_atom_t const> atoms) const;

    xcb_ewmh_connection_t* get() const { return &ewmh_; }

private:
    Connection& conn_;
    mutable xcb_ewmh_connection_t ewmh_; // mutable: XCB EWMH API isn't const-correct
    std::array<xcb_atom_t, 10> actions_;
    std::array<xcb_atom_t, std::to_underlying(WindowType::Normal) + 1> type_atoms_;
    std::array<xcb_atom_t, StateAtoms::capacity()> state_atoms_{ }; ///< Indexed by WindowState
};

} // namespace lwm
