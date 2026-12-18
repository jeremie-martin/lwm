#pragma once

#include "wm_observations.hpp"

namespace lwm::test {

// Stop after the old WM has prepared its handoff and exec'd. The test remains
// the process's parent, so waitpid establishes the boundary without sleeps.
class PausedRestart
{
public:
    // `request` asks the WM to exec the gate; by default over IPC.
    PausedRestart(
        X11Connection& conn,
        LwmProcess const& wm,
        std::function<void()> const& request = [] { ipc_ok("exec " LWM_RESTART_GATE_PATH); }
    )
        : conn_(conn)
        , pid_(wm.pid())
        , previous_(wm_instance(conn))
    {
        REQUIRE(previous_);
        request();
        REQUIRE(wait_for_condition(
            [&]
            {
                int status = 0;
                auto result = waitpid(pid_, &status, WUNTRACED | WNOHANG);
                if (result == 0)
                    return false;
                REQUIRE(result == pid_);
                REQUIRE(WIFSTOPPED(status));
                return true;
            },
            std::chrono::seconds(3)
        ));
    }
    PausedRestart(PausedRestart const&) = delete;
    PausedRestart& operator=(PausedRestart const&) = delete;
    ~PausedRestart()
    {
        if (pid_ > 0)
            kill(pid_, SIGCONT);
    }

    // The predecessor's handoff, as the successor will read it.
    std::string snapshot() const
    {
        auto text = xproperty::text(conn_.get(), conn_.root(), property(), utf8());
        REQUIRE(text);
        return *text;
    }
    // Replaces the handoff; nullopt removes it.
    void replace_snapshot(std::optional<std::string_view> text) const
    {
        if (text)
            xcb_change_property(
                conn_.get(),
                XCB_PROP_MODE_REPLACE,
                conn_.root(),
                property(),
                utf8(),
                8,
                text->size(),
                text->data()
            );
        else
            xcb_delete_property(conn_.get(), conn_.root(), property());
        xcb_flush(conn_.get());
    }

    // Lets the successor start after every request sent on the test connection,
    // and waits until it serves.
    void resume()
    {
        (void)get_input_focus(conn_);
        REQUIRE(kill(pid_, SIGCONT) == 0);
        pid_ = -1;
        REQUIRE(wait_for_wm_restart(conn_, *previous_));
    }

private:
    xcb_atom_t property() const { return intern_atom(conn_.get(), "_LWM_RESTART"); }
    xcb_atom_t utf8() const { return intern_atom(conn_.get(), "UTF8_STRING"); }

    X11Connection& conn_;
    pid_t pid_;
    std::optional<std::string> previous_;
};

} // namespace lwm::test
