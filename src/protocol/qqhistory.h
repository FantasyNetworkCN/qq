#pragma once

#include <cstdint>

namespace qq {

struct HistoryCursor
{
    // Inclusive ending sequence for a group, or the roam timestamp for a DM.
    std::uint64_t position = 0;
    std::uint32_t random = 0;

    bool operator==(const HistoryCursor &) const = default;
};

} // namespace qq
