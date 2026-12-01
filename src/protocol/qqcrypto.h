#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace qq::crypto {

std::vector<std::uint8_t> randomBytes(std::size_t size);
std::vector<std::uint8_t> sha256(const std::vector<std::uint8_t> &data);
std::vector<std::uint8_t> md5(const std::vector<std::uint8_t> &data);

std::vector<std::uint8_t> teaEncrypt(const std::vector<std::uint8_t> &plain,
                                     const std::vector<std::uint8_t> &key16);
std::vector<std::uint8_t> teaDecrypt(const std::vector<std::uint8_t> &cipher,
                                     const std::vector<std::uint8_t> &key16);

struct Secp192KeyPair
{
    std::vector<std::uint8_t> privateKey;
    std::vector<std::uint8_t> publicKey;
    std::vector<std::uint8_t> compressedPublicKey;
};

Secp192KeyPair generateSecp192K1();
std::vector<std::uint8_t> secp192K1SharedKey(
    const std::vector<std::uint8_t> &privateKey,
    const std::vector<std::uint8_t> &peerPublicKey);

} // namespace qq::crypto
