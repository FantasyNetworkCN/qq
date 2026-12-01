#include "qqcrypto.h"

#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

namespace qq::crypto {
namespace {
std::uint32_t readU32(const std::uint8_t *data)
{
    return (static_cast<std::uint32_t>(data[0]) << 24)
           | (static_cast<std::uint32_t>(data[1]) << 16)
           | (static_cast<std::uint32_t>(data[2]) << 8)
           | static_cast<std::uint32_t>(data[3]);
}

void writeU32(std::uint8_t *data, std::uint32_t value)
{
    data[0] = static_cast<std::uint8_t>(value >> 24);
    data[1] = static_cast<std::uint8_t>(value >> 16);
    data[2] = static_cast<std::uint8_t>(value >> 8);
    data[3] = static_cast<std::uint8_t>(value);
}

std::uint64_t readU64(const std::uint8_t *data)
{
    return (static_cast<std::uint64_t>(readU32(data)) << 32) | readU32(data + 4);
}

void writeU64(std::uint8_t *data, std::uint64_t value)
{
    writeU32(data, static_cast<std::uint32_t>(value >> 32));
    writeU32(data + 4, static_cast<std::uint32_t>(value));
}

std::array<std::uint32_t, 4> keyWords(const std::vector<std::uint8_t> &key)
{
    if (key.size() != 16) throw std::runtime_error("TEA key must be 16 bytes");
    return {readU32(key.data()), readU32(key.data() + 4),
            readU32(key.data() + 8), readU32(key.data() + 12)};
}
} // namespace

std::vector<std::uint8_t> randomBytes(std::size_t size)
{
    std::vector<std::uint8_t> result(size);
    if (size && RAND_bytes(result.data(), static_cast<int>(size)) != 1) {
        throw std::runtime_error("RAND_bytes failed");
    }
    return result;
}

std::vector<std::uint8_t> sha256(const std::vector<std::uint8_t> &data)
{
    std::vector<std::uint8_t> result(32);
    unsigned int length = 0;
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context) throw std::runtime_error("EVP_MD_CTX_new failed");
    if (EVP_DigestInit_ex(context, EVP_sha256(), nullptr) != 1
        || EVP_DigestUpdate(context, data.data(), data.size()) != 1
        || EVP_DigestFinal_ex(context, result.data(), &length) != 1) {
        EVP_MD_CTX_free(context);
        throw std::runtime_error("SHA-256 failed");
    }
    EVP_MD_CTX_free(context);
    result.resize(length);
    return result;
}

std::vector<std::uint8_t> md5(const std::vector<std::uint8_t> &data)
{
    std::vector<std::uint8_t> result(16);
    unsigned int length = 0;
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context) throw std::runtime_error("EVP_MD_CTX_new failed");
    if (EVP_DigestInit_ex(context, EVP_md5(), nullptr) != 1
        || EVP_DigestUpdate(context, data.data(), data.size()) != 1
        || EVP_DigestFinal_ex(context, result.data(), &length) != 1) {
        EVP_MD_CTX_free(context);
        throw std::runtime_error("MD5 failed");
    }
    EVP_MD_CTX_free(context);
    result.resize(length);
    return result;
}

std::vector<std::uint8_t> teaEncrypt(const std::vector<std::uint8_t> &plain,
                                     const std::vector<std::uint8_t> &key)
{
    constexpr std::uint32_t delta = 0x9e3779b9U;
    const auto [a, b, c, d] = keyWords(key);
    const int fill = 10 - ((plain.size() + 1) & 7);
    const std::size_t length = plain.size() + fill + 7;
    std::vector<std::uint8_t> output(length);
    auto random = randomBytes(static_cast<std::size_t>(fill));
    std::copy(random.begin(), random.end(), output.begin());
    output[0] = static_cast<std::uint8_t>((fill - 3) | 0xf8);
    std::copy(plain.begin(), plain.end(), output.begin() + fill);

    std::uint64_t chain = 0;
    std::uint64_t previousPlain = 0;
    for (std::size_t offset = 0; offset < length; offset += 8) {
        const std::uint64_t block = readU64(output.data() + offset) ^ chain;
        std::uint32_t x = static_cast<std::uint32_t>(block >> 32);
        std::uint32_t y = static_cast<std::uint32_t>(block);
        std::uint32_t sum = 0;
        for (int round = 0; round < 16; ++round) {
            sum += delta;
            x += ((y << 4) + a) ^ (y + sum) ^ ((y >> 5) + b);
            y += ((x << 4) + c) ^ (x + sum) ^ ((x >> 5) + d);
        }
        const std::uint64_t encrypted = (static_cast<std::uint64_t>(x) << 32) | y;
        chain = encrypted ^ previousPlain;
        previousPlain = block;
        writeU64(output.data() + offset, chain);
    }
    return output;
}

std::vector<std::uint8_t> teaDecrypt(const std::vector<std::uint8_t> &cipher,
                                     const std::vector<std::uint8_t> &key)
{
    constexpr std::uint32_t delta = 0x9e3779b9U;
    if (cipher.empty() || (cipher.size() & 7)) {
        throw std::runtime_error("invalid TEA cipher length");
    }
    const auto [a, b, c, d] = keyWords(key);
    std::vector<std::uint8_t> output(cipher.size());
    std::uint64_t chain = 0;
    std::uint64_t previousCipher = 0;
    for (std::size_t offset = 0; offset < cipher.size(); offset += 8) {
        const std::uint64_t block = readU64(cipher.data() + offset);
        const std::uint64_t input = block ^ chain;
        std::uint32_t x = static_cast<std::uint32_t>(input >> 32);
        std::uint32_t y = static_cast<std::uint32_t>(input);
        for (std::uint32_t sum = delta * 16; sum; sum -= delta) {
            y -= ((x << 4) + c) ^ (x + sum) ^ ((x >> 5) + d);
            x -= ((y << 4) + a) ^ (y + sum) ^ ((y >> 5) + b);
        }
        const std::uint64_t plain = (static_cast<std::uint64_t>(x) << 32) | y;
        chain = plain;
        writeU64(output.data() + offset, plain ^ previousCipher);
        previousCipher = block;
    }
    const std::size_t fill = (output[0] & 7) + 3;
    if (output.size() < fill + 7) return {};
    return std::vector<std::uint8_t>(output.begin() + fill, output.end() - 7);
}

Secp192KeyPair generateSecp192K1()
{
    EC_KEY *key = EC_KEY_new_by_curve_name(NID_secp192k1);
    if (!key || EC_KEY_generate_key(key) != 1) {
        if (key) EC_KEY_free(key);
        throw std::runtime_error("secp192k1 key generation failed");
    }

    const BIGNUM *privateNumber = EC_KEY_get0_private_key(key);
    Secp192KeyPair result;
    result.privateKey.resize(24);
    BN_bn2binpad(privateNumber, result.privateKey.data(),
                 static_cast<int>(result.privateKey.size()));

    const EC_POINT *publicPoint = EC_KEY_get0_public_key(key);
    const EC_GROUP *group = EC_KEY_get0_group(key);
    result.publicKey.resize(49);
    if (EC_POINT_point2oct(group, publicPoint, POINT_CONVERSION_UNCOMPRESSED,
                           result.publicKey.data(), result.publicKey.size(), nullptr) != 49) {
        EC_KEY_free(key);
        throw std::runtime_error("secp192k1 public key encoding failed");
    }
    result.compressedPublicKey.resize(25);
    if (EC_POINT_point2oct(group, publicPoint, POINT_CONVERSION_COMPRESSED,
                           result.compressedPublicKey.data(),
                           result.compressedPublicKey.size(), nullptr) != 25) {
        EC_KEY_free(key);
        throw std::runtime_error("secp192k1 compressed public key encoding failed");
    }
    EC_KEY_free(key);
    return result;
}

std::vector<std::uint8_t> secp192K1SharedKey(
    const std::vector<std::uint8_t> &privateKey,
    const std::vector<std::uint8_t> &peerPublicKey)
{
    EC_KEY *key = EC_KEY_new_by_curve_name(NID_secp192k1);
    if (!key) throw std::runtime_error("secp192k1 initialization failed");
    const EC_GROUP *group = EC_KEY_get0_group(key);
    BIGNUM *privateNumber = BN_bin2bn(privateKey.data(),
                                     static_cast<int>(privateKey.size()), nullptr);
    EC_POINT *publicPoint = EC_POINT_new(group);
    if (!privateNumber || !publicPoint
        || EC_KEY_set_private_key(key, privateNumber) != 1
        || EC_POINT_oct2point(group, publicPoint, peerPublicKey.data(),
                             peerPublicKey.size(), nullptr) != 1) {
        BN_free(privateNumber);
        EC_POINT_free(publicPoint);
        EC_KEY_free(key);
        throw std::runtime_error("invalid secp192k1 key material");
    }

    std::vector<std::uint8_t> shared(24);
    const int length = ECDH_compute_key(shared.data(), shared.size(), publicPoint, key, nullptr);
    BN_free(privateNumber);
    EC_POINT_free(publicPoint);
    EC_KEY_free(key);
    if (length <= 0) throw std::runtime_error("ECDH failed");
    shared.resize(static_cast<std::size_t>(length));
    return md5(shared);
}

} // namespace qq::crypto
