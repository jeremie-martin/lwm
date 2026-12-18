#include "x11_test_harness.hpp"
#include <catch2/catch_test_macros.hpp>

using namespace lwm::test;

TEST_CASE(
    "Integration: _LWM_WINDOW_CLASS updates when a managed window changes type",
    "[integration][ewmh][lwm_window_class]"
)
{
    auto test_env = TestEnvironment::create();
    auto& conn = test_env.conn;

    xcb_window_t window = create_window(conn, 10, 10, 200, 150);
    map_window(conn, window);

    REQUIRE(wait_for_window_class(conn, window, "tiled"));

    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG"));
    REQUIRE(wait_for_window_class(conn, window, "floating"));

    set_window_type(conn, window, intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_NORMAL"));
    REQUIRE(wait_for_window_class(conn, window, "tiled"));
}

TEST_CASE(
    "Integration: _LWM_WINDOW_CLASS publishes the first recognized window type",
    "[integration][ewmh][lwm_window_class][classification]"
)
{
    auto env = TestEnvironment::create();
    auto& conn = env.conn;
    auto normal = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_NORMAL");
    auto dialog = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DIALOG");
    auto dock = intern_atom(conn.get(), "_NET_WM_WINDOW_TYPE_DOCK");
    auto unknown = intern_atom(conn.get(), "_LWM_TEST_UNKNOWN_TYPE");
    for (auto const& [types, expected] : std::vector<std::pair<std::vector<xcb_atom_t>, std::string>>{
             {                  { dialog }, "floating" },
             {                    { dock },     "dock" },
             { { unknown, normal, dialog },    "tiled" },
             { { unknown, dialog, normal }, "floating" },
             {                 { unknown },    "tiled" }
    })
    {
        CAPTURE(expected);
        auto window = create_window(conn, 10, 10, 200, 150);
        set_atoms(conn, window, "_NET_WM_WINDOW_TYPE", types);
        map_window(conn, window);
        REQUIRE(wait_for_window_class(conn, window, expected));
        destroy_window(conn, window);
    }
}
