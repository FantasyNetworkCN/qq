#include "qqsign.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace qq::security {
namespace {

constexpr std::string_view kSignKey = "qqnt.sign.v1";
constexpr std::string_view kTokenKey = "qqnt.token.v1";
constexpr std::string_view kTailKey = "qqnt.sign.tail";

std::vector<std::uint8_t> hmacSha256(std::string_view key,
                                    const std::vector<std::uint8_t> &data)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned length = 0;
    if (!HMAC(EVP_sha256(),
              key.data(), static_cast<int>(key.size()),
              data.data(), data.size(), digest.data(), &length)
        || length != 32) {
        throw std::runtime_error("内置安全签名计算失败");
    }
    return {digest.begin(), digest.begin() + length};
}

std::vector<std::uint8_t> buildMessage(const std::string &machineId,
                                       std::uint64_t uin,
                                       const std::string &command,
                                       std::uint32_t sequence,
                                       const std::vector<std::uint8_t> &payload)
{
    std::vector<std::uint8_t> message;
    message.reserve(machineId.size() + command.size() + payload.size() + 24);
    message.insert(message.end(), machineId.begin(), machineId.end());
    message.push_back(0);
    const std::string account = std::to_string(uin);
    message.insert(message.end(), account.begin(), account.end());
    message.push_back(0);
    message.insert(message.end(), command.begin(), command.end());
    message.push_back(0);
    for (int shift = 24; shift >= 0; shift -= 8) {
        message.push_back(static_cast<std::uint8_t>((sequence >> shift) & 0xff));
    }
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

} // namespace

Signature signRequest(const std::string &machineId, std::uint64_t uin,
                      const std::string &command, std::uint32_t sequence,
                      const std::vector<std::uint8_t> &payload)
{
    if (machineId.empty() || command.empty() || payload.empty()) {
        throw std::invalid_argument("invalid security signing request");
    }
    const auto message = buildMessage(machineId, uin, command, sequence, payload);
    const auto primary = hmacSha256(kSignKey, message);
    const auto tail = hmacSha256(kTailKey, message);
    Signature signature;
    signature.sign.reserve(48);
    signature.sign.insert(signature.sign.end(), primary.begin(), primary.end());
    signature.sign.insert(signature.sign.end(), tail.begin(), tail.begin() + 16);
    signature.token = hmacSha256(kTokenKey, message);
    return signature;
}

bool signingAvailable()
{
    return true;
}

std::optional<Signature> trySignRequest(const std::string &machineId,
                                        std::uint64_t uin,
                                        const std::string &command,
                                        std::uint32_t sequence,
                                        const std::vector<std::uint8_t> &payload)
{
    try {
        return signRequest(machineId, uin, command, sequence, payload);
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

} // namespace qq::security
