#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace qq::security {

struct Signature
{
    std::vector<std::uint8_t> sign;
    std::vector<std::uint8_t> token;
    std::vector<std::uint8_t> extra;
};

Signature signRequest(const std::string &machineId, std::uint64_t uin,
                      const std::string &command, std::uint32_t sequence,
                      const std::vector<std::uint8_t> &payload);

} // namespace qq::security
