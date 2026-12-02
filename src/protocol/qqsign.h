#pragma once

#include <cstdint>
#include <optional>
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

// Returns nullopt when no matching native module is installed. The QR flow can
// still request a code in that state, but the phone will refuse authorization.
std::optional<Signature> trySignRequest(const std::string &machineId, std::uint64_t uin,
                                        const std::string &command, std::uint32_t sequence,
                                        const std::vector<std::uint8_t> &payload);

bool signingAvailable();

// True when an installed official wrapper.node is used; otherwise the
// built-in HMAC fallback signs requests.
bool usingNativeModule();

} // namespace qq::security
