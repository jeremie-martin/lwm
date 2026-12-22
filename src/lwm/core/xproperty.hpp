#pragma once

#include <optional>
#include <span>
#include <string>
#include "xconnection.hpp"

namespace lwm::xproperty {
using Reply = lwm::Reply<xcb_get_property_reply_t>;

// Reads up to 8 KiB of any type; decoders check the type and completeness.
inline xcb_get_property_cookie_t request(xcb_connection_t* connection, xcb_window_t window, xcb_atom_t property)
{
    return xcb_get_property(connection, false, window, property, XCB_GET_PROPERTY_TYPE_ANY, 0, 2048);
}

inline Reply receive(xcb_connection_t* connection, xcb_get_property_cookie_t cookie)
{
    return reply(xcb_get_property_reply(connection, cookie, nullptr));
}

// Callers decide the fallback; malformed, missing and incomplete numeric data
// must never be interpreted as a valid prefix.
inline std::span<uint32_t const> words(Reply const& reply, xcb_atom_t type)
{
    if (!reply || reply->type != type || reply->format != 32 || reply->bytes_after)
        return { };
    return { static_cast<uint32_t const*>(xcb_get_property_value(reply.get())),
             static_cast<size_t>(xcb_get_property_value_length(reply.get())) / 4 };
}

inline std::optional<uint32_t> scalar(Reply const& reply, xcb_atom_t type)
{
    auto values = words(reply, type);
    return values.size() == 1 ? std::optional{ values.front() } : std::nullopt;
}

// 8-bit text of one type, possibly a prefix bounded by the request.
inline std::optional<std::string> string(Reply const& reply, xcb_atom_t type)
{
    if (!reply || reply->type != type || reply->format != 8)
        return std::nullopt;
    return std::string(
        static_cast<char const*>(xcb_get_property_value(reply.get())),
        static_cast<size_t>(xcb_get_property_value_length(reply.get()))
    );
}

// Complete 8-bit text of one type, optionally deleted by the same request.
inline std::optional<std::string>
text(xcb_connection_t* connection, xcb_window_t window, xcb_atom_t property, xcb_atom_t type, bool remove = false)
{
    auto value = receive(connection, xcb_get_property(connection, remove, window, property, type, 0, UINT32_MAX / 4));
    return value && value->bytes_after == 0 ? string(value, type) : std::nullopt;
}

} // namespace lwm::xproperty
