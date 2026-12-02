#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace qq::security {

struct VmSignature
{
    std::vector<std::uint8_t> sign;
    std::vector<std::uint8_t> token;
    std::vector<std::uint8_t> extra;
};

// Signs a request with the in-process VM signer image. Returns nullopt when
// the embedded image cannot be initialised.
std::optional<VmSignature> vmSign(const std::string &machineId, std::uint64_t uin,
                                  const std::string &command, std::uint32_t sequence,
                                  const std::vector<std::uint8_t> &payload);

bool vmSignerAvailable();

} // namespace qq::security
