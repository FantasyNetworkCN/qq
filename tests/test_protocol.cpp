#include "qqcrypto.h"
#include "qqpacket.h"
#include "qqqrcode.h"
#include "qqwtlogin.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

std::string hex(const std::vector<std::uint8_t> &value)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (const std::uint8_t byte : value) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0x0f]);
    }
    return result;
}

void testHash()
{
    const std::vector<std::uint8_t> hello = {'h', 'e', 'l', 'l', 'o'};
    require(hex(qq::crypto::md5(hello)) == "5d41402abc4b2a76b9719d911017c592",
            "MD5 vector failed");
    require(hex(qq::crypto::sha256(hello))
                == "2cf24dba5fb0a30e26e83b2ac5b9e29e"
                   "1b161e5c1fa7425e73043362938b9824",
            "SHA-256 vector failed");
}

void testTea()
{
    for (std::size_t size = 0; size < 80; ++size) {
        std::vector<std::uint8_t> plain(size);
        for (std::size_t i = 0; i < size; ++i) {
            plain[i] = static_cast<std::uint8_t>(i * 31 + size);
        }
        const auto key = qq::crypto::randomBytes(16);
        const auto cipher = qq::crypto::teaEncrypt(plain, key);
        const auto decrypted = qq::crypto::teaDecrypt(cipher, key);
        require(decrypted == plain, "TEA round trip failed");
    }
}

void testKeyExchange()
{
    const auto first = qq::crypto::generateSecp192K1();
    const auto second = qq::crypto::generateSecp192K1();
    require(first.privateKey.size() == 24, "invalid secp192k1 private key");
    require(first.publicKey.size() == 49, "invalid secp192k1 public key");
    require(first.compressedPublicKey.size() == 25,
            "invalid compressed secp192k1 public key");
    const auto firstSecret =
        qq::crypto::secp192K1SharedKey(first.privateKey, second.publicKey);
    const auto secondSecret =
        qq::crypto::secp192K1SharedKey(second.privateKey, first.publicKey);
    require(firstSecret.size() == 16, "invalid shared key length");
    require(firstSecret == secondSecret, "ECDH shared keys differ");
}

void testPacket()
{
    qq::BinaryWriter writer;
    writer.writeU8(0x7f);
    writer.writeU16(0x1234);
    writer.writeU32(0x89abcdef);
    writer.writeU64(0x0123456789abcdefULL);
    writer.writeLengthPrefixedU16({'q', 'q'});
    qq::BinaryReader reader(writer.data());
    require(reader.readU8() == 0x7f, "U8 round trip failed");
    require(reader.readU16() == 0x1234, "U16 round trip failed");
    require(reader.readU32() == 0x89abcdef, "U32 round trip failed");
    require(reader.readU64() == 0x0123456789abcdefULL,
            "U64 round trip failed");
    require(reader.readLengthPrefixedU16()
                == std::vector<std::uint8_t>({'q', 'q'}),
            "length-prefixed value round trip failed");
    require(reader.remaining() == 0, "packet reader did not consume input");
}

void testWtLoginShape()
{
    qq::wtlogin::AppInfo app;
    require(app.currentVersion == "3.2.36-55123", "Linux client version mismatch");
    require(app.appClientVersion == 55123, "app client version mismatch");
    require(app.platformAppId == 537404088, "Linux platform app id mismatch");
    qq::wtlogin::SessionState state;
    state.guid = qq::crypto::randomBytes(16);
    state.randomKey = qq::crypto::randomBytes(16);
    state.keyPair = qq::crypto::generateSecp192K1();
    state.shareKey = qq::crypto::randomBytes(16);
    state.deviceName = "QQ-TEST";

    const auto request = qq::wtlogin::buildQrRequest(app, state);
    require(request.size() > 24, "QR request is too short");
    require(request[0] == 2, "WTLogin packet header mismatch");
    require(((request[1] << 8) | request[2]) == request.size(),
            "WTLogin packet length mismatch");
    require(((request[3] << 8) | request[4]) == 8001,
            "WTLogin version mismatch");
    require(((request[5] << 8) | request[6]) == 0x0812,
            "WTLogin command mismatch");

    qq::BinaryReader reader(request);
    reader.readU8();
    reader.readU16();
    reader.readU16();
    reader.readU16();
    reader.readU16();
    reader.readU32();
    reader.readU8();
    reader.readU8();
    reader.readU32();
    reader.readU8();
    reader.readU16();
    reader.readU16();
    reader.readU32();
    reader.readU8();
    reader.readU8();
    reader.skip(16);
    reader.readU16();
    reader.readBytes(reader.readU16());
    auto encrypted = reader.readBytes(reader.remaining());
    encrypted.pop_back();
    const auto inner = qq::crypto::teaDecrypt(encrypted, state.shareKey);
    qq::BinaryReader innerReader(inner);
    innerReader.readU8();
    innerReader.readU16();
    innerReader.readU32();
    innerReader.readU32();
    innerReader.readBytes(innerReader.readU16());
    innerReader.readBytes(innerReader.readU8());
    auto body = innerReader.readBytes(innerReader.remaining());
    qq::BinaryReader bodyReader(body);
    bodyReader.readU32();
    bodyReader.readU8();
    bodyReader.readU16();
    require(bodyReader.readU16() == 0x31, "QR trans_emp command mismatch");
    bodyReader.skip(21);
    bodyReader.readU8();
    bodyReader.readU16();
    bodyReader.readU16();
    bodyReader.readU32();
    bodyReader.readU64();
    bodyReader.readU16();
    bodyReader.readU32();
    bodyReader.readU64();
    bodyReader.readU8();
    bodyReader.readBytes(bodyReader.readU16());
    const auto tlvs = bodyReader.readBytes(bodyReader.remaining());
    qq::BinaryReader tlvReader(tlvs);
    const std::uint16_t count = tlvReader.readU16();
    std::vector<std::uint8_t> qrExtInfo;
    for (std::uint16_t i = 0; i < count; ++i) {
        const std::uint16_t tag = tlvReader.readU16();
        const auto value = tlvReader.readBytes(tlvReader.readU16());
        if (tag == 0xd1) qrExtInfo = value;
    }
    require(!qrExtInfo.empty(), "QR extension info is missing");
    const std::vector<std::uint8_t> versionMarker =
        {0x10, 0xd3, 0xae, 0x03};
    const std::vector<std::uint8_t> appIdMarker =
        {0x18, 0xb8, 0xc5, 0xa0, 0x80, 0x02};
    require(std::search(qrExtInfo.begin(), qrExtInfo.end(),
                        versionMarker.begin(), versionMarker.end()) != qrExtInfo.end(),
            "QR extension client version is missing");
    require(std::search(qrExtInfo.begin(), qrExtInfo.end(),
                        appIdMarker.begin(), appIdMarker.end()) != qrExtInfo.end(),
            "QR extension platform app id is missing");
}

void testQrPng()
{
    const auto png = qq::qrcode::encodePng("https://txz.qq.com/p?k=test&f=1600001615");
    require(png.size() > 8, "QR PNG is empty");
    require(png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G',
            "QR PNG signature mismatch");
}
} // namespace

int main()
{
    try {
        testHash();
        testTea();
        testKeyExchange();
        testPacket();
        testWtLoginShape();
        testQrPng();
        std::cout << "protocol tests passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "protocol tests failed: " << error.what() << '\n';
        return 1;
    }
}
