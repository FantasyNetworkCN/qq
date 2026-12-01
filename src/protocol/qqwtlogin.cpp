#include "qqwtlogin.h"

#include "qqpacket.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <stdexcept>
#include <utility>

namespace qq::wtlogin {
namespace {
using Bytes = std::vector<std::uint8_t>;

constexpr std::uint8_t kTeaMethodEcdhSt = 0x87;
constexpr std::uint32_t kWtLoginCommand = 0x0812;
constexpr std::uint32_t kServiceProtocol = 12;
constexpr std::uint32_t kServiceEncryptEmpty = 2;
constexpr std::uint32_t kServiceD2Auth = 12;
constexpr std::uint32_t kServiceFlag = 2052;
constexpr std::uint16_t kWtPacketVersion = 8001;

const Bytes kServerPublicKey = {
    0x04, 0x92, 0x8d, 0x88, 0x50, 0x67, 0x30, 0x88, 0xb3, 0x43, 0x26, 0x4e,
    0x0c, 0x6b, 0xac, 0xb8, 0x49, 0x6d, 0x69, 0x77, 0x99, 0xf3, 0x72,
    0x11, 0xde, 0xb2, 0x5b, 0xb7, 0x39, 0x06, 0xcb, 0x08, 0x9f, 0xea,
    0x96, 0x39, 0xb4, 0xe0, 0x26, 0x04, 0x98, 0xb5, 0x1a, 0x99, 0x2d,
    0x50, 0x81, 0x3d, 0xa8,
};

const Bytes kEmptyTeaKey(16, 0);

void debugDump(const char *label, const Bytes &data)
{
    if (!std::getenv("QQ_PROTOCOL_DEBUG")) return;
    std::fprintf(stderr, "%s (%zu): ", label, data.size());
    for (const std::uint8_t byte : data) std::fprintf(stderr, "%02x", byte);
    std::fputc('\n', stderr);
}

std::uint32_t unixTime()
{
    return static_cast<std::uint32_t>(
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
}

Bytes ascii(const std::string &value)
{
    return Bytes(value.begin(), value.end());
}

Bytes hexLower(const Bytes &value)
{
    static constexpr char kHex[] = "0123456789abcdef";
    Bytes result;
    result.reserve(value.size() * 2);
    for (const std::uint8_t byte : value) {
        result.push_back(static_cast<std::uint8_t>(kHex[byte >> 4]));
        result.push_back(static_cast<std::uint8_t>(kHex[byte & 0x0f]));
    }
    return result;
}

void writeLengthPrefixedU32(BinaryWriter &writer, const Bytes &value)
{
    if (value.size() > std::numeric_limits<std::uint32_t>::max() - 4) {
        throw std::length_error("U32 prefixed value overflow");
    }
    writer.writeU32(static_cast<std::uint32_t>(value.size() + 4));
    writer.writeBytes(value);
}

void writeLengthPrefixedU32(BinaryWriter &writer, const std::string &value)
{
    writeLengthPrefixedU32(writer, ascii(value));
}

void addTlv(BinaryWriter &writer, std::uint16_t tag, const Bytes &value)
{
    if (value.size() > 0xffff) throw std::length_error("TLV overflow");
    writer.writeU16(tag);
    writer.writeU16(static_cast<std::uint16_t>(value.size()));
    writer.writeBytes(value);
}

Bytes buildTlvCollection(
    const std::vector<std::pair<std::uint16_t, Bytes>> &entries)
{
    BinaryWriter writer;
    writer.writeU16(static_cast<std::uint16_t>(entries.size()));
    for (const auto &[tag, value] : entries) {
        addTlv(writer, tag, value);
    }
    return writer.take();
}

void writeProtoVarint(BinaryWriter &writer, std::uint64_t value)
{
    while (value >= 0x80) {
        writer.writeU8(static_cast<std::uint8_t>(value | 0x80));
        value >>= 7;
    }
    writer.writeU8(static_cast<std::uint8_t>(value));
}

void writeProtoString(BinaryWriter &writer, int field, const std::string &value)
{
    writeProtoVarint(writer, static_cast<std::uint64_t>(field << 3 | 2));
    writeProtoVarint(writer, value.size());
    writer.writeString(value);
}

void writeProtoMessage(BinaryWriter &writer, int field, const Bytes &value)
{
    writeProtoVarint(writer, static_cast<std::uint64_t>(field << 3 | 2));
    writeProtoVarint(writer, value.size());
    writer.writeBytes(value);
}

void writeProtoUInt(BinaryWriter &writer, int field, std::uint64_t value)
{
    writeProtoVarint(writer, static_cast<std::uint64_t>(field << 3));
    writeProtoVarint(writer, value);
}

Bytes buildQrExtInfo(const AppInfo &appInfo, const std::string &deviceName)
{
    BinaryWriter devInfo;
    writeProtoString(devInfo, 1, appInfo.os);
    writeProtoString(devInfo, 2, deviceName);

    BinaryWriter genInfo;
    writeProtoUInt(genInfo, 1, appInfo.platformType);
    writeProtoUInt(genInfo, 2, appInfo.appClientVersion);
    writeProtoUInt(genInfo, 3, appInfo.platformAppId);
    writeProtoUInt(genInfo, 6, 1);

    BinaryWriter result;
    writeProtoMessage(result, 1, devInfo.data());
    writeProtoMessage(result, 4, genInfo.data());
    return result.take();
}

Bytes buildTraceParent()
{
    static constexpr char kHex[] = "0123456789abcdef";
    const Bytes random = crypto::randomBytes(24);
    Bytes trace;
    trace.reserve(55);
    trace.push_back('0');
    trace.push_back('1');
    trace.push_back('-');
    for (int i = 0; i < 16; ++i) {
        trace.push_back(static_cast<std::uint8_t>(kHex[random[i] >> 4]));
        trace.push_back(static_cast<std::uint8_t>(kHex[random[i] & 0x0f]));
    }
    trace.push_back('-');
    for (int i = 16; i < 24; ++i) {
        trace.push_back(static_cast<std::uint8_t>(kHex[random[i] >> 4]));
        trace.push_back(static_cast<std::uint8_t>(kHex[random[i] & 0x0f]));
    }
    trace.push_back('-');
    trace.push_back('0');
    trace.push_back('1');
    return trace;
}

Bytes buildSsoReserved(const SessionState &state)
{
    const Bytes trace = buildTraceParent();
    BinaryWriter writer;
    writeProtoString(writer, 15, std::string(trace.begin(), trace.end()));
    writeProtoString(writer, 16, state.uid);
    return writer.take();
}

Bytes buildSsoPacket(const AppInfo &appInfo, const SessionState &state,
                     std::uint64_t uin, const std::string &command,
                     const Bytes &payload, int sequence)
{
    BinaryWriter head;
    head.writeU32(static_cast<std::uint32_t>(sequence));
    head.writeU32(appInfo.subAppId);
    head.writeU32(kServiceFlag);
    head.writeBytes({0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
                     0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    writeLengthPrefixedU32(head, state.a2);
    writeLengthPrefixedU32(head, command);
    writeLengthPrefixedU32(head, Bytes{});
    writeLengthPrefixedU32(head, hexLower(state.guid));
    writeLengthPrefixedU32(head, Bytes{});
    const Bytes version = ascii(appInfo.currentVersion);
    head.writeU16(static_cast<std::uint16_t>(version.size() + 2));
    head.writeBytes(version);
    const Bytes reserved = buildSsoReserved(state);
    writeLengthPrefixedU32(head, reserved);

    BinaryWriter sso;
    writeLengthPrefixedU32(sso, head.data());
    writeLengthPrefixedU32(sso, payload);
    (void)uin;
    return sso.take();
}

Bytes wrapService(const AppInfo &appInfo, const SessionState &state,
                  std::uint64_t uin, const std::string &command,
                  const Bytes &payload, int sequence)
{
    const Bytes sso = buildSsoPacket(appInfo, state, uin, command, payload, sequence);
    const Bytes cipher = crypto::teaEncrypt(sso, kEmptyTeaKey);

    BinaryWriter writer;
    const std::size_t lengthOffset = writer.reserveU32();
    writer.writeU32(kServiceProtocol);
    writer.writeU8(kServiceEncryptEmpty);
    writer.writeU32(4);
    writer.writeU8(0);
    writeLengthPrefixedU32(writer, std::to_string(uin));
    writer.writeBytes(cipher);
    writer.patchU32(lengthOffset, static_cast<std::uint32_t>(writer.data().size()));
    return writer.take();
}

Bytes buildWtPacket(const AppInfo &appInfo, const SessionState &state,
                    std::uint16_t command, const Bytes &payload,
                    std::uint8_t method)
{
    const Bytes cipher = crypto::teaEncrypt(payload, state.shareKey);
    BinaryWriter writer;
    writer.writeU8(2);
    const std::size_t lengthOffset = writer.reserveU16();
    writer.writeU16(kWtPacketVersion);
    writer.writeU16(command);
    writer.writeU16(0);
    writer.writeU32(static_cast<std::uint32_t>(state.uin));
    writer.writeU8(3);
    writer.writeU8(method);
    writer.writeU32(0);
    writer.writeU8(2);
    writer.writeU16(0);
    writer.writeU16(appInfo.appClientVersion);
    writer.writeU32(0);
    writer.writeU8(1);
    writer.writeU8(1);
    writer.writeBytes(state.randomKey);
    writer.writeU16(0x0102);
    writer.writeLengthPrefixedU16(state.keyPair.compressedPublicKey);
    writer.writeBytes(cipher);
    writer.writeU8(3);
    writer.patchU16(lengthOffset, static_cast<std::uint16_t>(writer.data().size()));
    return writer.take();
}

Bytes buildCode2dRequest(const AppInfo &appInfo, const SessionState &state,
                         std::uint16_t command, const Bytes &tlvPayload,
                         bool encrypt = false)
{
    BinaryWriter body;
    body.writeU32(unixTime());
    body.writeU8(2);
    const std::size_t lengthOffset = body.reserveU16();
    body.writeU16(command);
    body.skip(21);
    body.writeU8(3);
    body.writeU16(0);
    body.writeU16(0x32);
    body.writeU32(0);
    body.writeU64(state.uin);
    body.writeBytes(tlvPayload);
    body.writeU8(3);
    body.patchU16(lengthOffset,
                  static_cast<std::uint16_t>(body.data().size() - lengthOffset + 1));

    const Bytes requestBody =
        encrypt ? crypto::teaEncrypt(body.data(), state.stKey) : body.data();
    BinaryWriter inner;
    inner.writeU8(encrypt ? 1 : 0);
    inner.writeU16(static_cast<std::uint16_t>(requestBody.size()));
    inner.writeU32(appInfo.appId);
    inner.writeU32(0x72);
    if (encrypt) {
        inner.writeLengthPrefixedU16(state.st);
    } else {
        inner.writeLengthPrefixedU16({});
    }
    inner.writeLengthPrefixedU8({});
    inner.writeBytes(requestBody);
    return buildWtPacket(appInfo, state, 0x0812, inner.data(), kTeaMethodEcdhSt);
}

Bytes buildQrTlvs(const AppInfo &appInfo, const SessionState &state)
{
    std::vector<std::pair<std::uint16_t, Bytes>> entries;

    BinaryWriter tlv16;
    tlv16.writeU32(0);
    tlv16.writeU32(appInfo.appId);
    tlv16.writeU32(appInfo.subAppId);
    tlv16.writeBytes(state.guid);
    tlv16.writeLengthPrefixedU16(ascii(appInfo.packageName));
    tlv16.writeLengthPrefixedU16(ascii(appInfo.ptVersion));
    tlv16.writeLengthPrefixedU16(ascii(appInfo.packageName));
    entries.push_back({0x16, tlv16.take()});

    BinaryWriter tlv1b;
    tlv1b.writeU32(0);
    tlv1b.writeU32(0);
    tlv1b.writeU32(3);
    tlv1b.writeU32(4);
    tlv1b.writeU32(72);
    tlv1b.writeU32(2);
    tlv1b.writeU32(2);
    tlv1b.writeU16(0);
    entries.push_back({0x1b, tlv1b.take()});

    BinaryWriter tlv1d;
    tlv1d.writeU8(1);
    tlv1d.writeU32(appInfo.miscBitMap);
    tlv1d.writeU32(0);
    tlv1d.writeU8(0);
    entries.push_back({0x1d, tlv1d.take()});
    entries.push_back({0x33, state.guid});

    BinaryWriter version;
    version.writeU32(appInfo.ssoVersion);
    const Bytes versionBytes = version.take();
    entries.push_back({0x35, versionBytes});
    entries.push_back({0x66, versionBytes});
    entries.push_back({0xd1, buildQrExtInfo(appInfo, state.deviceName)});
    return buildTlvCollection(entries);
}

Bytes buildLoginTlvs(const AppInfo &appInfo, const SessionState &state,
                     const PollResult &pollResult)
{
    auto nested144 = [&]() {
        BinaryWriter nestedWriter;
        nestedWriter.writeU16(0);
        std::uint16_t count = 0;

        auto nestedTlv = [&](std::uint16_t tag, const Bytes &value) {
            addTlv(nestedWriter, tag, value);
            ++count;
        };

        nestedTlv(0x16e, ascii(state.deviceName));
        BinaryWriter tlv147;
        tlv147.writeU32(appInfo.appId);
        tlv147.writeLengthPrefixedU16(ascii(appInfo.ptVersion));
        tlv147.writeLengthPrefixedU16(ascii(appInfo.packageName));
        nestedTlv(0x147, tlv147.take());

        BinaryWriter tlv128;
        tlv128.writeU16(0);
        tlv128.writeU8(0);
        tlv128.writeU8(0);
        tlv128.writeU8(0);
        tlv128.writeU32(0);
        tlv128.writeLengthPrefixedU16(ascii(appInfo.os));
        tlv128.writeLengthPrefixedU16(state.guid);
        tlv128.writeLengthPrefixedU16({});
        nestedTlv(0x128, tlv128.take());

        Bytes zeros(12);
        nestedTlv(0x124, zeros);
        nestedWriter.patchU16(0, count);
        return crypto::teaEncrypt(nestedWriter.data(), state.tgtgtKey);
    };

    std::vector<std::pair<std::uint16_t, Bytes>> entries;
    entries.push_back({0x106, state.a1});
    entries.push_back({0x144, nested144()});

    BinaryWriter tlv116;
    tlv116.writeU8(0);
    tlv116.writeU32(appInfo.miscBitMap);
    tlv116.writeU32(0);
    tlv116.writeU8(0);
    entries.push_back({0x116, tlv116.take()});

    BinaryWriter tlv142;
    tlv142.writeU16(0);
    tlv142.writeLengthPrefixedU16(ascii(appInfo.packageName));
    entries.push_back({0x142, tlv142.take()});
    entries.push_back({0x145, state.guid});

    BinaryWriter tlv018;
    tlv018.writeU16(0);
    tlv018.writeU32(5);
    tlv018.writeU32(0);
    tlv018.writeU32(8001);
    tlv018.writeU32(static_cast<std::uint32_t>(state.uin));
    tlv018.writeU16(0);
    tlv018.writeU16(0);
    entries.push_back({0x018, tlv018.take()});

    BinaryWriter tlv141;
    tlv141.writeU16(0);
    tlv141.writeLengthPrefixedU16(ascii("Unknown"));
    tlv141.writeU32(0);
    entries.push_back({0x141, tlv141.take()});

    BinaryWriter tlv177;
    tlv177.writeU8(1);
    tlv177.writeU32(0);
    tlv177.writeLengthPrefixedU16(ascii(appInfo.sdkVersion));
    entries.push_back({0x177, tlv177.take()});
    entries.push_back({0x191, Bytes{0}});

    BinaryWriter tlv100;
    tlv100.writeU16(0);
    tlv100.writeU32(5);
    tlv100.writeU32(appInfo.appId);
    tlv100.writeU32(appInfo.subAppId);
    tlv100.writeU32(appInfo.appClientVersion);
    tlv100.writeU32(appInfo.mainSigMap);
    entries.push_back({0x100, tlv100.take()});

    BinaryWriter tlv107;
    tlv107.writeU16(1);
    tlv107.writeU8(0x0d);
    tlv107.writeU16(0);
    tlv107.writeU8(1);
    entries.push_back({0x107, tlv107.take()});
    entries.push_back({0x318, {}});
    entries.push_back({0x16a, pollResult.noPicSig});
    entries.push_back({0x166, Bytes{5}});

    BinaryWriter tlv521;
    tlv521.writeU32(0x13);
    tlv521.writeLengthPrefixedU16(ascii("basicim"));
    entries.push_back({0x521, tlv521.take()});

    BinaryWriter login;
    login.writeU16(0x09);
    login.writeBytes(buildTlvCollection(entries));
    return login.take();
}

std::map<std::uint16_t, Bytes> parseTlvMap(const std::uint8_t *data,
                                           std::size_t size)
{
    BinaryReader reader(data, size);
    const std::uint16_t count = reader.readU16();
    std::map<std::uint16_t, Bytes> result;
    for (std::uint16_t i = 0; i < count; ++i) {
        const std::uint16_t tag = reader.readU16();
        const std::uint16_t length = reader.readU16();
        result[tag] = reader.readBytes(length);
    }
    return result;
}

std::map<std::uint16_t, Bytes> parseTlvMap(const Bytes &data)
{
    return parseTlvMap(data.data(), data.size());
}

std::string parseProtoString(const Bytes &data, int wantedField)
{
    std::size_t offset = 0;
    auto readVarint = [&]() -> std::uint64_t {
        std::uint64_t value = 0;
        unsigned shift = 0;
        while (offset < data.size() && shift < 64) {
            const std::uint8_t byte = data[offset++];
            value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) return value;
            shift += 7;
        }
        throw std::out_of_range("invalid protobuf varint");
    };

    while (offset < data.size()) {
        const std::uint64_t key = readVarint();
        const int field = static_cast<int>(key >> 3);
        const int wire = static_cast<int>(key & 7);
        if (wire == 0) {
            (void)readVarint();
        } else if (wire == 1) {
            if (offset + 8 > data.size()) throw std::out_of_range("truncated protobuf");
            offset += 8;
        } else if (wire == 2) {
            const std::size_t length = static_cast<std::size_t>(readVarint());
            if (offset + length > data.size()) throw std::out_of_range("truncated protobuf");
            if (field == wantedField) {
                return std::string(data.begin() + offset, data.begin() + offset + length);
            }
            offset += length;
        } else if (wire == 5) {
            if (offset + 4 > data.size()) throw std::out_of_range("truncated protobuf");
            offset += 4;
        } else {
            throw std::runtime_error("unsupported protobuf wire type");
        }
    }
    return {};
}

Bytes parseServiceFrame(const Bytes &frame)
{
    BinaryReader reader(frame);
    const std::uint32_t totalLength = reader.readU32();
    if (totalLength != frame.size()) throw std::runtime_error("invalid service frame length");
    const std::uint32_t protocol = reader.readU32();
    if (protocol != kServiceProtocol) throw std::runtime_error("unknown service protocol");
    const std::uint8_t encryptType = reader.readU8();
    (void)reader.readU8();
    const std::uint32_t uinLength = reader.readU32();
    if (uinLength < 4) throw std::runtime_error("invalid service UIN length");
    reader.skip(uinLength - 4);
    const Bytes encrypted = reader.readBytes(reader.remaining());
    Bytes sso;
    if (encryptType == 0) {
        sso = encrypted;
    } else if (encryptType == 2) {
        sso = crypto::teaDecrypt(encrypted, kEmptyTeaKey);
    } else {
        throw std::runtime_error("unsupported service encryption");
    }

    BinaryReader ssoReader(sso);
    const std::uint32_t headLength = ssoReader.readU32();
    if (headLength < 4) throw std::runtime_error("invalid SSO head length");
    const Bytes head = ssoReader.readBytes(headLength - 4);
    const std::uint32_t payloadLength = ssoReader.readU32();
    if (payloadLength < 4) throw std::runtime_error("invalid SSO payload length");
    const Bytes payload = ssoReader.readBytes(payloadLength - 4);
    debugDump("sso-head", head);
    debugDump("sso-payload", payload);

    BinaryReader headReader(head);
    (void)headReader.readU32();
    const std::uint32_t returnCode = headReader.readU32();
    auto readWithPrefixU32 = [&](BinaryReader &source) {
        const std::uint32_t length = source.readU32();
        if (length < 4) throw std::runtime_error("invalid SSO field length");
        return source.readBytes(length - 4);
    };
    const Bytes extra = readWithPrefixU32(headReader);
    const Bytes command = readWithPrefixU32(headReader);
    (void)readWithPrefixU32(headReader);
    const std::uint32_t dataFlag = headReader.readU32();
    (void)readWithPrefixU32(headReader);
    (void)command;
    if (returnCode != 0) {
        throw std::runtime_error("SSO error: " +
                                 std::string(extra.begin(), extra.end()));
    }
    if (dataFlag == 1) throw std::runtime_error("compressed SSO response is unsupported");
    return payload;
}

Bytes parseWtPacket(const Bytes &packet, const SessionState &state,
                    std::uint16_t &command)
{
    BinaryReader reader(packet);
    (void)reader.readU8();
    (void)reader.readU16();
    (void)reader.readU16();
    command = reader.readU16();
    (void)reader.readU16();
    (void)reader.readU32();
    (void)reader.readU8();
    const std::uint8_t encryptType = reader.readU8();
    const std::uint8_t packetState = reader.readU8();
    Bytes encrypted = reader.readBytes(reader.remaining());
    if (encrypted.empty()) throw std::runtime_error("empty WTLogin response");
    encrypted.pop_back();

    Bytes key;
    if (encryptType == 0) {
        key = packetState == 180 ? state.randomKey : state.shareKey;
    } else if (encryptType == 3) {
        key = state.wtSessionTicketKey;
    } else if (encryptType == 4) {
        const Bytes inner = crypto::teaDecrypt(encrypted, state.shareKey);
        BinaryReader innerReader(inner);
        const Bytes publicKey = innerReader.readLengthPrefixedU16();
        key = crypto::secp192K1SharedKey(state.keyPair.privateKey, publicKey);
        encrypted = innerReader.readBytes(innerReader.remaining());
    } else {
        throw std::runtime_error("unsupported WTLogin response encryption");
    }
    if (key.size() != 16) throw std::runtime_error("invalid WTLogin response key");
    return crypto::teaDecrypt(encrypted, key);
}

Bytes extractCode2dPayload(const Bytes &plain, std::uint16_t expectedCommand,
                           const SessionState &state)
{
    auto decode = [&](std::size_t start) -> Bytes {
        if (start >= plain.size()) return {};
        BinaryReader reader(plain.data() + start, plain.size() - start);
        (void)reader.readU8();
        (void)reader.readU16();
        const std::uint16_t command = reader.readU16();
        if (command != expectedCommand) return {};
        reader.skip(21);
        (void)reader.readU8();
        (void)reader.readU16();
        (void)reader.readU16();
        (void)reader.readU32();
        (void)reader.readU64();
        return reader.readBytes(reader.remaining());
    };

    if (plain.size() >= 5) {
        const std::int16_t layer =
            static_cast<std::int16_t>((plain[2] << 8) | plain[3]);
        if (layer > 0 && static_cast<std::size_t>(layer) <= plain.size() - 5) {
            Bytes data(plain.begin() + 5, plain.begin() + 5 + layer);
            if (plain[1] != 0) data = crypto::teaDecrypt(data, state.stKey);
            try {
                Bytes result = decode(0);
                if (!result.empty()) return result;
            } catch (const std::exception &) {
            }
        }
    }

    try {
        Bytes result = decode(5);
        if (!result.empty()) return result;
    } catch (const std::exception &) {
    }
    try {
        Bytes result = decode(7);
        if (!result.empty()) return result;
    } catch (const std::exception &) {
    }
    throw std::runtime_error("failed to parse code2d response");
}

void applyTickets(SessionState &state,
                  const std::map<std::uint16_t, Bytes> &tickets)
{
    auto copy = [&](std::uint16_t tag, Bytes &destination) {
        const auto iterator = tickets.find(tag);
        if (iterator != tickets.end()) destination = iterator->second;
    };
    copy(0x103, state.st);
    copy(0x143, state.d2);
    copy(0x10a, state.a2);
    copy(0x10c, state.a1Key);
    copy(0x10d, state.a2Key);
    copy(0x10e, state.stKey);
    copy(0x114, state.st);
    copy(0x120, state.skey);
    copy(0x133, state.wtSessionTicket);
    copy(0x134, state.wtSessionTicketKey);
    copy(0x305, state.d2Key);
    copy(0x106, state.a1);
}

std::string randomDeviceName()
{
    const Bytes random = crypto::randomBytes(3);
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string result = "QQ-";
    for (const std::uint8_t byte : random) {
        result.push_back(kHex[byte >> 4]);
        result.push_back(kHex[byte & 0x0f]);
    }
    return result;
}
} // namespace

Session::Session(AppInfo appInfo)
    : appInfo_(std::move(appInfo))
    , state_()
    , sequence_(5000000 + static_cast<int>(crypto::randomBytes(2)[0]) * 17)
{
    state_.guid = crypto::randomBytes(16);
    state_.randomKey = crypto::randomBytes(16);
    state_.keyPair = crypto::generateSecp192K1();
    state_.shareKey = crypto::secp192K1SharedKey(state_.keyPair.privateKey,
                                                 kServerPublicKey);
    state_.deviceName = randomDeviceName();
}

bool Session::connect(const std::string &host, std::uint16_t port, int timeoutMs)
{
    return socket_.connect(host, port, timeoutMs);
}

void Session::close()
{
    socket_.close();
}

bool Session::isOpen() const
{
    return socket_.isOpen();
}

const SessionState &Session::state() const
{
    return state_;
}

SessionState &Session::state()
{
    return state_;
}

const AppInfo &Session::appInfo() const
{
    return appInfo_;
}

Bytes Session::receiveServiceFrame()
{
    Bytes header;
    if (!socket_.readExact(header, 4)) {
        throw std::runtime_error("failed to read QQ response header");
    }
    BinaryReader reader(header);
    const std::uint32_t length = reader.readU32();
    if (length < 4 || length > 64 * 1024 * 1024) {
        throw std::runtime_error("invalid QQ response length");
    }
    Bytes result(length);
    std::copy(header.begin(), header.end(), result.begin());
    Bytes body;
    if (!socket_.readExact(body, length - 4)) {
        throw std::runtime_error("failed to read QQ response");
    }
    std::copy(body.begin(), body.end(), result.begin() + 4);
    return result;
}

Bytes Session::sendWtLogin(std::uint16_t command, const Bytes &payload,
                           std::uint8_t method)
{
    (void)method;
    sequence_ += 1;
    const Bytes frame =
        wrapService(appInfo_, state_, state_.uin, "wtlogin.trans_emp",
                    buildWtPacket(appInfo_, state_, command, payload, kTeaMethodEcdhSt),
                    sequence_);
    if (!socket_.writeAll(frame)) {
        throw std::runtime_error("failed to send QQ request");
    }
    const Bytes response = receiveServiceFrame();
    const Bytes wtPacket = parseServiceFrame(response);
    std::uint16_t responseCommand = 0;
    return parseWtPacket(wtPacket, state_, responseCommand);
}

Bytes Session::buildQrRequest()
{
    BinaryWriter body;
    body.writeU16(0);
    body.writeU32(appInfo_.appId);
    body.writeU64(0);
    body.writeU8(0);
    body.writeLengthPrefixedU16({});
    body.writeBytes(buildQrTlvs(appInfo_, state_));
    return body.take();
}

Bytes Session::buildPollRequest()
{
    BinaryWriter body;
    body.writeU16(0);
    body.writeU32(appInfo_.appId);
    body.writeLengthPrefixedU16(state_.qrSig);
    body.writeU64(0);
    body.writeU8(0);
    body.writeLengthPrefixedU16({});
    body.writeU16(0);
    return body.take();
}

QrCodeInfo Session::requestQrCode()
{
    if (!socket_.isOpen()) throw std::runtime_error("QQ transport is not connected");
    const Bytes transEmp = buildQrRequest();
    const Bytes payload =
        buildCode2dRequest(appInfo_, state_, 0x31, transEmp, false);

    sequence_ += 1;
    const Bytes frame = wrapService(appInfo_, state_, state_.uin,
                                    "wtlogin.trans_emp", payload, sequence_);
    if (!socket_.writeAll(frame)) throw std::runtime_error("failed to send QR request");

    const Bytes response = receiveServiceFrame();
    const Bytes wtPacket = parseServiceFrame(response);
    std::uint16_t wtCommand = 0;
    const Bytes plain = parseWtPacket(wtPacket, state_, wtCommand);
    const Bytes code2d = extractCode2dPayload(plain, 0x31, state_);

    BinaryReader reader(code2d);
    (void)reader.readU16();
    const std::uint32_t appId = reader.readU32();
    if (appId != appInfo_.appId) throw std::runtime_error("QR response app id mismatch");
    const std::uint8_t returnCode = reader.readU8();
    if (returnCode != 0) throw std::runtime_error("QR request rejected");
    const Bytes signature = reader.readLengthPrefixedU16();
    const auto tlvs = parseTlvMap(reader.readBytes(reader.remaining()));

    const auto qrInfo = tlvs.find(0xd1);
    if (qrInfo == tlvs.end()) throw std::runtime_error("QR URL is missing");
    const std::string url = parseProtoString(qrInfo->second, 2);
    if (url.empty()) throw std::runtime_error("QR URL is empty");
    state_.qrSig = signature;
    return QrCodeInfo{url, signature};
}

PollResult Session::poll()
{
    const Bytes transEmp = buildPollRequest();
    const Bytes payload =
        buildCode2dRequest(appInfo_, state_, 0x12, transEmp, false);

    sequence_ += 1;
    const Bytes frame = wrapService(appInfo_, state_, state_.uin,
                                    "wtlogin.trans_emp", payload, sequence_);
    if (!socket_.writeAll(frame)) throw std::runtime_error("failed to poll QR state");
    const Bytes response = receiveServiceFrame();
    const Bytes wtPacket = parseServiceFrame(response);
    std::uint16_t wtCommand = 0;
    const Bytes plain = parseWtPacket(wtPacket, state_, wtCommand);
    const Bytes code2d = extractCode2dPayload(plain, 0x12, state_);

    BinaryReader reader(code2d);
    (void)reader.readU16();
    const std::uint32_t appId = reader.readU32();
    if (appId != appInfo_.appId) throw std::runtime_error("poll response app id mismatch");
    const std::uint8_t code = reader.readU8();

    PollResult result;
    result.rawCode = code;
    switch (code) {
    case 0: result.state = PollState::Confirmed; break;
    case 17: result.state = PollState::Expired; break;
    case 48: result.state = PollState::WaitingForScan; break;
    case 53: result.state = PollState::WaitingForConfirm; break;
    case 54: result.state = PollState::Cancelled; break;
    case 144: result.state = PollState::Invalid; break;
    default: result.state = PollState::Unknown; break;
    }

    if (result.state == PollState::Confirmed) {
        result.uin = reader.readU64();
        (void)reader.readU32();
        result.uin = result.uin;
        const auto tlvs = parseTlvMap(reader.readBytes(reader.remaining()));
        if (const auto it = tlvs.find(0x1e); it != tlvs.end()) result.tgtgtKey = it->second;
        if (const auto it = tlvs.find(0x19); it != tlvs.end()) result.noPicSig = it->second;
        if (const auto it = tlvs.find(0x18); it != tlvs.end()) result.tempPassword = it->second;
    }
    return result;
}

LoginResult Session::finishLogin(const PollResult &pollResult)
{
    state_.uin = pollResult.uin;
    state_.tgtgtKey = pollResult.tgtgtKey;
    state_.a1 = pollResult.tempPassword;

    const Bytes loginBody = buildLoginTlvs(appInfo_, state_, pollResult);
    const Bytes wtPacket =
        buildWtPacket(appInfo_, state_, 0x0810, loginBody, kTeaMethodEcdhSt);
    sequence_ += 1;
    const Bytes frame = wrapService(appInfo_, state_, state_.uin,
                                    "wtlogin.login", wtPacket, sequence_);
    if (!socket_.writeAll(frame)) throw std::runtime_error("failed to send login request");
    const Bytes response = receiveServiceFrame();
    const Bytes responsePacket = parseServiceFrame(response);
    std::uint16_t command = 0;
    const Bytes plain = parseWtPacket(responsePacket, state_, command);

    BinaryReader reader(plain);
    (void)reader.readU16();
    const std::uint8_t state = reader.readU8();
    auto tickets = parseTlvMap(reader.readBytes(reader.remaining()));

    LoginResult result;
    result.code = state;
    if (const auto error = tickets.find(0x146); error != tickets.end()) {
        BinaryReader errorReader(error->second);
        (void)errorReader.readU32();
        const Bytes title = errorReader.readLengthPrefixedU16();
        const Bytes message = errorReader.readLengthPrefixedU16();
        result.message.assign(message.begin(), message.end());
        if (result.message.empty()) result.message.assign(title.begin(), title.end());
    }

    if (const auto tgtgt = tickets.find(0x119); tgtgt != tickets.end()) {
        const Bytes decrypted =
            crypto::teaDecrypt(tgtgt->second, state_.tgtgtKey);
        tickets = parseTlvMap(decrypted);
    }
    result.tickets = tickets;
    result.success = state == 0;
    if (result.success) {
        applyTickets(state_, tickets);
        if (result.message.empty()) result.message = "登录成功";
    } else {
        if (state == 235) {
            result.message = "客户端版本不被服务器接受（235）";
        } else if (result.message.empty()) {
            result.message = "QQ 登录失败，状态码 " + std::to_string(state);
        } else {
            result.message += "（状态码 " + std::to_string(state) + "）";
        }
    }
    return result;
}

Bytes buildQrRequest(const AppInfo &appInfo, const SessionState &state)
{
    BinaryWriter body;
    body.writeU16(0);
    body.writeU32(appInfo.appId);
    body.writeU64(0);
    body.writeU8(0);
    body.writeLengthPrefixedU16({});
    body.writeBytes(buildQrTlvs(appInfo, state));
    return buildCode2dRequest(appInfo, state, 0x31, body.data());
}

Bytes buildPollRequest(const AppInfo &appInfo, const SessionState &state)
{
    BinaryWriter body;
    body.writeU16(0);
    body.writeU32(appInfo.appId);
    body.writeLengthPrefixedU16(state.qrSig);
    body.writeU64(0);
    body.writeU8(0);
    body.writeLengthPrefixedU16({});
    body.writeU16(0);
    return buildCode2dRequest(appInfo, state, 0x12, body.data());
}

} // namespace qq::wtlogin
