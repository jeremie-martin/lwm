#pragma once

#include "types.hpp"
#include "xconnection.hpp"
#include <array>
#include <inplace_vector>
#include <memory>
#include <span>
#include <xcb/randr.h>
#include <xcb/xcb.h>
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_keysyms.h>

namespace lwm {

// The WM's X connection with its atoms, their advertisement and their conversions
// to domain values. Completion writes the properties.
class Connection
{
public:
    // Atoms outside xcb-ewmh's set.
    struct Atoms
    {
        xcb_atom_t wm_state, wm_delete_window, wm_take_focus, wm_change_state, wm_s0;
        xcb_atom_t lwm_command, lwm_reply, lwm_window_class, lwm_state, lwm_restart;
        xcb_atom_t net_wm_state_focused;
    };

    Connection();
    ~Connection() { xcb_ewmh_connection_wipe(&ewmh_); }
    Connection(Connection const&) = delete;
    Connection& operator=(Connection const&) = delete;

    xcb_connection_t* get() const { return conn_.get(); }
    xcb_window_t root() const { return ewmh_.screens[0]->root; }
    xcb_key_symbols_t* keysyms() const { return keysyms_.get(); }
    // Cached: XCB stops answering extension queries once the connection fails.
    uint8_t randr_event_base() const { return randr_event_base_; }
    xcb_ewmh_connection_t* ewmh() const { return &ewmh_; }
    Atoms atoms{ };

    void flush() { xcb_flush(get()); }
    // A request beyond the server's maximum length would close the connection.
    bool fits_property(size_t bytes) const
    {
        return bytes / 4 + (bytes % 4 != 0) + 7 <= xcb_get_maximum_request_length(get());
    }
    // Flush and wait until the server has processed every earlier request.
    void sync() { reply(xcb_get_input_focus_reply(get(), xcb_get_input_focus(get()), nullptr)); }

    // Name the WM's window as the supporting window and advertise the supported
    // atoms, including LWM's extensions.
    void advertise(xcb_window_t check);

    // Only floating clients can maximize, move and resize.
    std::span<xcb_atom_t const> actions(bool tiled) const
    {
        return std::span(actions_).first(actions_.size() - (tiled ? 4 : 0));
    }

    // Decode the _NET_WM_STATE atoms LWM understands.
    WindowStates states(std::span<xcb_atom_t const> atoms) const;
    using StateAtoms = std::inplace_vector<xcb_atom_t, std::to_underlying(WindowState::Count)>;
    StateAtoms state_atoms(WindowStates enabled) const;

    // First recognized _NET_WM_WINDOW_TYPE atom, or Normal.
    WindowType window_type(std::span<xcb_atom_t const> atoms) const;

private:
    std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> conn_ = connect_display();
    mutable xcb_ewmh_connection_t ewmh_{ }; // mutable: XCB EWMH API isn't const-correct
    std::unique_ptr<xcb_key_symbols_t, decltype(&xcb_key_symbols_free)> keysyms_{ xcb_key_symbols_alloc(get()),
                                                                                  xcb_key_symbols_free };
    uint8_t randr_event_base_ = 0;
    std::array<xcb_atom_t, 10> actions_;
    std::array<xcb_atom_t, std::to_underlying(WindowType::Normal) + 1> type_atoms_; ///< Indexed by WindowType
    std::array<xcb_atom_t, StateAtoms::capacity()> state_atoms_;                    ///< Indexed by WindowState
};

} // namespace lwm
