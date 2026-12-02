#include "qqsign.h"

#include "../security/vmsign.h"

#include <stdexcept>

namespace qq::security {

Signature signRequest(const std::string &machineId, std::uint64_t uin,
                      const std::string &command, std::uint32_t sequence,
                      const std::vector<std::uint8_t> &payload)
{
    if (machineId.empty() || command.empty() || payload.empty()) {
        throw std::invalid_argument("invalid security signing request");
    }
    auto vm = vmSign(machineId, uin, command, sequence, payload);
    if (!vm) throw std::runtime_error("内置 VM 签名不可用");
    Signature result;
    result.sign = std::move(vm->sign);
    result.token = std::move(vm->token);
    result.extra = std::move(vm->extra);
    return result;
}

bool signingAvailable()
{
    return vmSignerAvailable();
}

bool usingVmSigner()
{
    return vmSignerAvailable();
}

std::optional<Signature> trySignRequest(const std::string &machineId, std::uint64_t uin,
                                        const std::string &command, std::uint32_t sequence,
                                        const std::vector<std::uint8_t> &payload)
{
    try {
        return signRequest(machineId, uin, command, sequence, payload);
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

} // namespace qq::security
