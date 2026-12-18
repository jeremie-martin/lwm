#include "restart.hpp"
#include "invariants.hpp"
#include <rfl/AddTagsToVariants.hpp>
#include <rfl/NoExtraFields.hpp>
#include <rfl/NoOptionals.hpp>
#include <rfl/json/read.hpp>
#include <rfl/json/write.hpp>
#include <utility>

namespace lwm::restart {

using Wire = rfl::Processors<rfl::NoExtraFields, rfl::NoOptionals, rfl::AddTagsToVariants>;

std::string encode(Snapshot const& snapshot)
{
    return rfl::json::write<Wire>(snapshot, YYJSON_WRITE_ALLOW_INVALID_UNICODE);
}

std::optional<Snapshot> decode(std::string_view text)
{
    // The predecessor wrote this from the same schema; format mismatches are rejected.
    auto snapshot = rfl::json::read<Snapshot, Wire>(text, YYJSON_READ_ALLOW_INVALID_UNICODE);
    // Observation, released scratchpads and final fullscreen ordering can each
    // rank the X11 window-ID space. Bound incoming ranks before any mutation.
    constexpr uint64_t rank_limit = UINT64_MAX - 3 * uint64_t{ UINT32_MAX };
    if (!snapshot || snapshot->format != format || invariants::validate(*snapshot, rank_limit).has_value())
        return std::nullopt;
    return std::move(*snapshot);
}

} // namespace lwm::restart
