#include "qqwtlogin.h"

#include "qqpacket.h"
#include "qqhttp.h"
#include "qqsign.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <poll.h>
#include <span>
#include <stdexcept>
#include <utility>
#include <unordered_set>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>
#include <unicode/ucol.h>
#include <unicode/uchar.h>
#include <unicode/ustring.h>
#include <zlib.h>
#include <json-c/json.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>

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

std::string localDeviceName()
{
    std::array<char, 256> hostname{};
    if (::gethostname(hostname.data(), hostname.size() - 1) == 0) {
        hostname.back() = '\0';
        std::string name(hostname.data());
        if (!name.empty()) return name;
    }
    return "Linux";
}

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

Bytes digest(std::span<const std::uint8_t> data, const EVP_MD *algorithm)
{
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context) return {};
    Bytes result(EVP_MD_size(algorithm));
    unsigned length = 0;
    if (EVP_DigestInit_ex(context, algorithm, nullptr) != 1
        || EVP_DigestUpdate(context, data.data(), data.size()) != 1
        || EVP_DigestFinal_ex(context, result.data(), &length) != 1) {
        EVP_MD_CTX_free(context);
        return {};
    }
    EVP_MD_CTX_free(context);
    result.resize(length);
    return result;
}

std::string hexDigest(const Bytes &value)
{
    static constexpr char upper[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(value.size() * 2);
    for (const std::uint8_t byte : value) {
        result.push_back(upper[byte >> 4]);
        result.push_back(upper[byte & 0x0f]);
    }
    return result;
}

Bytes decodeChunkedBody(const Bytes &body)
{
    Bytes result;
    std::size_t offset = 0;
    while (offset < body.size()) {
        const auto end = std::search(
            body.begin() + offset, body.end(), "\r\n", "\r\n" + 2);
        if (end == body.end()) break;
        std::string lengthText(body.begin() + offset, end);
        const auto extension = lengthText.find(';');
        if (extension != std::string::npos) lengthText.resize(extension);
        const std::size_t length = static_cast<std::size_t>(
            std::strtoull(lengthText.c_str(), nullptr, 16));
        offset = static_cast<std::size_t>(end - body.begin()) + 2;
        if (length == 0 || length > body.size() - offset) break;
        result.insert(result.end(), body.begin() + offset,
                      body.begin() + offset + length);
        offset += length;
        if (offset + 1 < body.size() && body[offset] == '\r'
            && body[offset + 1] == '\n') {
            offset += 2;
        }
    }
    return result;
}

Bytes httpsPost(const std::string &host, const std::string &path,
                const Bytes &body)
{
    static SSL_CTX *context = [] {
        SSL_CTX *value = SSL_CTX_new(TLS_client_method());
        if (!value) return static_cast<SSL_CTX *>(nullptr);
        SSL_CTX_set_verify(value, SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_default_verify_paths(value);
        return value;
    }();
    if (!context) return {};
    qq::TcpSocket socket;
    if (!socket.connect(host, 443, 15000)) return {};
    SSL *connection = SSL_new(context);
    if (!connection) return {};
    SSL_set_mode(connection, SSL_MODE_AUTO_RETRY);
    SSL_set_tlsext_host_name(connection, host.c_str());
    SSL_set1_host(connection, host.c_str());
    SSL_set_fd(connection, socket.nativeHandle());
    if (SSL_connect(connection) != 1) {
        SSL_free(connection);
        return {};
    }
    const std::string request =
        "POST " + path + " HTTP/1.1\r\n"
        "Host: " + host + "\r\n"
        "User-Agent: Mozilla/5.0 (compatible; MSIE 10.0; Windows NT 6.2)\r\n"
        "Accept: */*\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "Connection: close\r\n\r\n";
    const auto writeAll = [&](const std::uint8_t *data, std::size_t size) {
        std::size_t sent = 0;
        while (sent < size) {
            const int count = SSL_write(
                connection, data + sent,
                static_cast<int>(std::min<std::size_t>(
                    size - sent, 1U << 20)));
            if (count <= 0) return false;
            sent += static_cast<std::size_t>(count);
        }
        return true;
    };
    if (!writeAll(reinterpret_cast<const std::uint8_t *>(request.data()),
                  request.size())
        || !writeAll(body.data(), body.size())) {
        SSL_free(connection);
        return {};
    }
    Bytes response;
    std::array<std::uint8_t, 16384> buffer{};
    for (;;) {
        const int count = SSL_read(connection, buffer.data(), buffer.size());
        if (count <= 0) break;
        response.insert(response.end(), buffer.begin(), buffer.begin() + count);
        if (response.size() > 16 * 1024 * 1024) break;
    }
    SSL_set_quiet_shutdown(connection, 1);
    SSL_shutdown(connection);
    SSL_free(connection);
    const std::string marker = "\r\n\r\n";
    const auto headerEnd = std::search(
        response.begin(), response.end(), marker.begin(), marker.end());
    if (headerEnd == response.end()) return {};
    std::string headers(response.begin(), headerEnd);
    std::transform(headers.begin(), headers.end(), headers.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    if (headers.find(" 200 ") == std::string::npos) return {};
    const std::size_t bodyOffset =
        static_cast<std::size_t>(headerEnd - response.begin()) + marker.size();
    Bytes result(response.begin() + bodyOffset, response.end());
    if (headers.find("transfer-encoding: chunked") != std::string::npos) {
        result = decodeChunkedBody(result);
    }
    return result;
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
    writeProtoUInt(genInfo, 6, 1);

    BinaryWriter result;
    writeProtoMessage(result, 1, devInfo.data());
    writeProtoMessage(result, 4, genInfo.data());
    return result.take();
}

Bytes buildSsoReserved(const AppInfo &appInfo, const SessionState &state,
                      const security::Signature *signature)
{
    const Bytes machineId = hexLower(state.guid);
    BinaryWriter writer;
    writeProtoMessage(writer, 12, machineId);
    writeProtoMessage(writer, 13, Bytes{0});
    writeProtoString(writer, 15,
                     "00-00000000000000000000000000000000-0000000000000000-00");
    if (!state.uid.empty()) writeProtoString(writer, 16, state.uid);
    BinaryWriter transportInfo;
    writeProtoString(transportInfo, 1, "client_conn_seq");
    writeProtoString(transportInfo, 2, std::to_string(state.connectionSequence));
    writeProtoMessage(writer, 23, transportInfo.data());
    if (signature) {
        BinaryWriter secureInfo;
        writeProtoMessage(secureInfo, 1, signature->sign);
        if (!signature->token.empty()) writeProtoMessage(secureInfo, 2, signature->token);
        if (!signature->extra.empty()) writeProtoMessage(secureInfo, 3, signature->extra);
        writeProtoMessage(writer, 24, secureInfo.data());
    }
    writeProtoUInt(writer, 26, appInfo.ntCoreVersion);
    return writer.take();
}

Bytes buildSsoPacket(const AppInfo &appInfo, const SessionState &state,
                     const std::string &command,
                     const Bytes &payload, int sequence,
                     const security::Signature *signature)
{
    BinaryWriter head;
    head.writeU32(static_cast<std::uint32_t>(sequence));
    head.writeU32(appInfo.platformAppId);
    head.writeU32(kServiceFlag);
    head.writeBytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                     0x00, 0x00, 0x00, 0x00, 0x03, 0x00});
    writeLengthPrefixedU32(head, state.a2);
    writeLengthPrefixedU32(head, command);
    writeLengthPrefixedU32(head, Bytes{});
    writeLengthPrefixedU32(head, hexLower(state.guid));
    writeLengthPrefixedU32(head, Bytes{});
    head.writeU16(2);
    const Bytes reserved = buildSsoReserved(appInfo, state, signature);
    writeLengthPrefixedU32(head, reserved);

    BinaryWriter sso;
    writeLengthPrefixedU32(sso, head.data());
    writeLengthPrefixedU32(sso, payload);
    return sso.take();
}

} // namespace

Bytes buildServiceRequest(const AppInfo &appInfo, const SessionState &state,
                          const std::string &command,
                          const Bytes &payload, int sequence,
                          const security::Signature *signature, bool includeSignature)
{
    security::Signature generated;
    const security::Signature *effective = signature;
    if (!effective && includeSignature) {
        const Bytes machineId = hexLower(state.guid);
        auto result = security::trySignRequest(
            std::string(machineId.begin(), machineId.end()), state.uin,
            command, static_cast<std::uint32_t>(sequence), payload);
        if (result) {
            generated = std::move(*result);
            effective = &generated;
        }
    }
    const Bytes sso =
        buildSsoPacket(appInfo, state, command, payload, sequence, effective);
    const Bytes cipher = crypto::teaEncrypt(sso, kEmptyTeaKey);

    BinaryWriter writer;
    const std::size_t lengthOffset = writer.reserveU32();
    writer.writeU32(kServiceProtocol);
    writer.writeU8(kServiceEncryptEmpty);
    writer.writeU32(4);
    writer.writeU8(0);
    writeLengthPrefixedU32(writer, std::to_string(state.uin));
    writer.writeBytes(cipher);
    writer.patchU32(lengthOffset, static_cast<std::uint32_t>(writer.data().size()));
    return writer.take();
}

namespace {

Bytes buildD2ServiceRequest(const AppInfo &appInfo, const SessionState &state,
                            const std::string &command, const Bytes &payload,
                            int sequence)
{
    if (state.d2.empty() || state.d2Key.size() != 16 || state.uin == 0) {
        throw std::runtime_error("QQ session does not contain D2 credentials");
    }
    security::Signature signature;
    const Bytes machineId = hexLower(state.guid);
    const auto generated = security::trySignRequest(
        std::string(machineId.begin(), machineId.end()), state.uin, command,
        static_cast<std::uint32_t>(sequence), payload);
    const security::Signature *effective = nullptr;
    if (generated) {
        signature = *generated;
        effective = &signature;
    }
    const Bytes sso =
        buildSsoPacket(appInfo, state, command, payload, sequence, effective);
    const Bytes cipher = crypto::teaEncrypt(sso, state.d2Key);

    BinaryWriter writer;
    const std::size_t lengthOffset = writer.reserveU32();
    writer.writeU32(kServiceProtocol);
    writer.writeU8(1);
    writeLengthPrefixedU32(writer, state.d2);
    writer.writeU8(0);
    writeLengthPrefixedU32(writer, std::to_string(state.uin));
    writer.writeBytes(cipher);
    writer.patchU32(lengthOffset, static_cast<std::uint32_t>(writer.data().size()));
    return writer.take();
}

bool validSsoPayload(const Bytes &data)
{
    if (data.size() < 8) return false;
    BinaryReader reader(data);
    const std::uint32_t headLength = reader.readU32();
    if (headLength < 4 || headLength > data.size() - 4) return false;
    reader.skip(headLength - 4);
    if (reader.remaining() < 4) return false;
    const std::uint32_t payloadLength = reader.readU32();
    return payloadLength >= 4 && payloadLength - 4 <= reader.remaining();
}

struct ServiceMessage
{
    Bytes payload;
    std::string command;
    std::uint32_t sequence = 0;
};

ServiceMessage readSsoPayload(const Bytes &sso, bool &kicked)
{
    BinaryReader reader(sso);
    const std::uint32_t headLength = reader.readU32();
    if (headLength < 4) throw std::runtime_error("invalid D2 SSO head");
    const Bytes head = reader.readBytes(headLength - 4);
    const std::uint32_t payloadLength = reader.readU32();
    if (payloadLength < 4) throw std::runtime_error("invalid D2 SSO payload");
    const Bytes payload = reader.readBytes(payloadLength - 4);

    BinaryReader headReader(head);
    const std::uint32_t sequence = headReader.readU32();
    const std::uint32_t returnCode = headReader.readU32();
    const auto readString = [&](BinaryReader &source) {
        const std::uint32_t length = source.readU32();
        if (length < 4) throw std::runtime_error("invalid SSO field");
        return source.readBytes(length - 4);
    };
    const Bytes extra = readString(headReader);
    const Bytes command = readString(headReader);
    // A push may arrive while any synchronous request is awaiting its response.
    const std::string name(command.begin(), command.end());
    if (name == "trpc.qq_new_tech.status_svc.StatusService.KickNT"
        || name == "StatSvc.ReqMSFOffline" || name == "MessageSvc.PushForceOffline") {
        kicked = true;
        throw std::runtime_error("当前账号已被强制下线");
    }
    (void)readString(headReader);
    const std::uint32_t dataFlag = headReader.readU32();
    (void)readString(headReader);
    if (returnCode != 0) {
        throw std::runtime_error("QQ service error: " +
                                 std::string(extra.begin(), extra.end()));
    }
    Bytes decoded = payload;
    if (dataFlag == 1) {
        uLongf size = std::max<uLongf>(payload.size() * 4, 8192);
        bool decompressed = false;
        for (int attempt = 0; attempt < 6; ++attempt) {
            decoded.resize(size);
            const int status =
                ::uncompress(decoded.data(), &size, payload.data(), payload.size());
            if (status == Z_OK) {
                decoded.resize(size);
                decompressed = true;
                break;
            }
            if (status != Z_BUF_ERROR) {
                throw std::runtime_error("failed to decompress QQ response");
            }
            size *= 2;
        }
        if (!decompressed) {
            throw std::runtime_error("failed to decompress QQ response");
        }
    }
    return {std::move(decoded), name, sequence};
}

ServiceMessage parseD2ServiceFrame(const Bytes &frame, const SessionState &state, bool &kicked)
{
    debugDump("d2-service", frame);
    BinaryReader reader(frame);
    (void)reader.readU32();
    const std::uint32_t protocol = reader.readU32();
    const std::uint8_t auth = reader.readU8();
    if (protocol != kServiceProtocol || auth != 1) {
        throw std::runtime_error("unexpected D2 service response");
    }

    constexpr std::size_t authOffset = 9;
    std::vector<Bytes> candidates;

    auto tryCandidate = [&](std::size_t offset, bool hasD2Field) {
        if (offset >= frame.size()) return;
        BinaryReader candidate(frame.data() + offset, frame.size() - offset);
        try {
            if (hasD2Field) {
                const std::uint32_t length = candidate.readU32();
                if (length < 4) return;
                candidate.skip(length - 4);
                (void)candidate.readU8();
            } else {
                (void)candidate.readU8();
            }
            const std::uint32_t uinLength = candidate.readU32();
            if (uinLength < 4) return;
            candidate.skip(uinLength - 4);
            const Bytes decrypted =
                crypto::teaDecrypt(candidate.readBytes(candidate.remaining()),
                                   state.d2Key);
            if (validSsoPayload(decrypted)) candidates.push_back(decrypted);
        } catch (const std::exception &) {
        }
    };

    // Current NT clients differ slightly in whether D2 is echoed in responses.
    tryCandidate(authOffset, false);
    tryCandidate(authOffset, true);
    if (candidates.empty()) throw std::runtime_error("cannot parse D2 service response");
    return readSsoPayload(candidates.front(), kicked);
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
    writer.writeU8(static_cast<std::uint8_t>(appInfo.ssoVersion));
    writer.writeU16(0);
    writer.writeU16(appInfo.wtLoginClientVersion);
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
    tlv16.writeU32(appInfo.platformAppId);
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
    tlv1d.writeU8(0);
    tlv1d.writeU32(appInfo.qrMiscBitMap);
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
    tlv116.writeU32(appInfo.loginMiscBitMap);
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
            if (shift == 63 && (byte & 0xfe) != 0) {
                throw std::out_of_range("protobuf varint overflow");
            }
            value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) return value;
            shift += 7;
        }
        throw std::out_of_range("invalid protobuf varint");
    };

    while (offset < data.size()) {
        const std::uint64_t key = readVarint();
        if ((key >> 3) == 0 || (key >> 3) > 0x1fffffff) {
            throw std::runtime_error("invalid protobuf field number");
        }
        const int field = static_cast<int>(key >> 3);
        const int wire = static_cast<int>(key & 7);
        if (wire == 0) {
            (void)readVarint();
        } else if (wire == 1) {
            if (data.size() - offset < 8) throw std::out_of_range("truncated protobuf");
            offset += 8;
        } else if (wire == 2) {
            const std::uint64_t length = readVarint();
            if (length > data.size() - offset) {
                throw std::out_of_range("truncated protobuf");
            }
            if (field == wantedField) {
                return std::string(data.begin() + offset, data.begin() + offset + length);
            }
            offset += length;
        } else if (wire == 5) {
            if (data.size() - offset < 4) throw std::out_of_range("truncated protobuf");
            offset += 4;
        } else {
            throw std::runtime_error("unsupported protobuf wire type");
        }
    }
    return {};
}

struct ProtoField
{
    int number = 0;
    int wire = 0;
    std::uint64_t value = 0;
    Bytes data;
};

std::vector<ProtoField> parseProtoFields(const Bytes &data)
{
    std::vector<ProtoField> result;
    std::size_t offset = 0;
    const auto readVarint = [&]() -> std::uint64_t {
        std::uint64_t value = 0;
        unsigned shift = 0;
        while (offset < data.size() && shift < 64) {
            const std::uint8_t byte = data[offset++];
            if (shift == 63 && (byte & 0xfe) != 0) {
                throw std::out_of_range("protobuf varint overflow");
            }
            value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) return value;
            shift += 7;
        }
        throw std::out_of_range("invalid protobuf varint");
    };

    while (offset < data.size()) {
        const std::uint64_t key = readVarint();
        ProtoField field;
        field.number = static_cast<int>(key >> 3);
        field.wire = static_cast<int>(key & 7);
        if (field.number <= 0) throw std::runtime_error("invalid protobuf field");
        if (field.wire == 0) {
            field.value = readVarint();
        } else if (field.wire == 1) {
            if (data.size() - offset < 8) throw std::out_of_range("truncated protobuf");
            field.data.assign(data.begin() + offset, data.begin() + offset + 8);
            offset += 8;
        } else if (field.wire == 2) {
            const std::uint64_t length = readVarint();
            if (length > data.size() - offset) {
                throw std::out_of_range("truncated protobuf");
            }
            field.data.assign(data.begin() + offset,
                              data.begin() + offset + length);
            offset += static_cast<std::size_t>(length);
        } else if (field.wire == 5) {
            if (data.size() - offset < 4) throw std::out_of_range("truncated protobuf");
            field.data.assign(data.begin() + offset, data.begin() + offset + 4);
            offset += 4;
        } else {
            throw std::runtime_error("unsupported protobuf wire type");
        }
        result.push_back(std::move(field));
    }
    return result;
}

std::string readProtoStringAt(const Bytes &data, std::span<const int> path)
{
    for (const auto &field : parseProtoFields(data)) {
        if (field.number != path.front() || field.wire != 2
            || field.data.empty()) continue;
        if (path.size() == 1) return {field.data.begin(), field.data.end()};
        auto value = readProtoStringAt(field.data, path.subspan(1));
        if (!value.empty()) return value;
    }
    return {};
}

std::vector<Bytes> readProtoMessages(const Bytes &data, int fieldNumber)
{
    std::vector<Bytes> result;
    for (const auto &field : parseProtoFields(data)) {
        if (field.number == fieldNumber && field.wire == 2) {
            result.push_back(field.data);
        }
    }
    return result;
}

std::optional<std::uint64_t> readProtoUIntAt(
    const Bytes &data, std::span<const int> path)
{
    for (const auto &field : parseProtoFields(data)) {
        if (field.number != path.front()) continue;
        if (path.size() == 1) {
            if (field.wire == 0) return field.value;
            continue;
        }
        if (field.wire != 2 || field.data.empty()) continue;
        auto value = readProtoUIntAt(field.data, path.subspan(1));
        if (value) return value;
    }
    return std::nullopt;
}

std::string lowercaseAscii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    return value;
}

std::string urlExtension(std::string value)
{
    const std::size_t query = value.find_first_of("?#");
    if (query != std::string::npos) value.resize(query);
    const std::size_t slash = value.find_last_of('/');
    if (slash != std::string::npos) value.erase(0, slash + 1);
    const std::size_t dot = value.find_last_of('.');
    if (dot == std::string::npos || dot + 1 == value.size()) return {};
    return lowercaseAscii(value.substr(dot + 1));
}

bool imageExtension(const std::string &extension)
{
    static constexpr std::array<std::string_view, 12> extensions{
        "jpg", "jpeg", "png", "gif", "webp", "bmp",
        "avif", "heic", "heif", "jxl", "tif", "tiff"};
    return std::find(extensions.begin(), extensions.end(), extension)
        != extensions.end();
}

bool videoExtension(const std::string &extension)
{
    static constexpr std::array<std::string_view, 14> extensions{
        "mp4", "m4v", "mov", "mkv", "avi", "webm", "wmv", "flv",
        "3gp", "ts", "m2ts", "mpeg", "mpg", "ogv"};
    return std::find(extensions.begin(), extensions.end(), extension)
        != extensions.end();
}

MediaKind mediaKindForFile(const std::string &name, const std::string &url)
{
    std::string extension = urlExtension(name);
    if (extension.empty()) extension = urlExtension(url);
    if (imageExtension(extension)) return MediaKind::Image;
    if (videoExtension(extension)) return MediaKind::Video;
    return MediaKind::File;
}

bool gifMediaUrl(std::string_view url)
{
    const std::size_t query = url.find_first_of("?#");
    if (query != std::string_view::npos) url = url.substr(0, query);
    if (url.size() < 4) return false;
    const std::string_view suffix = url.substr(url.size() - 4);
    return suffix[0] == '.'
        && std::tolower(static_cast<unsigned char>(suffix[1])) == 'g'
        && std::tolower(static_cast<unsigned char>(suffix[2])) == 'i'
        && std::tolower(static_cast<unsigned char>(suffix[3])) == 'f';
}

std::string urlFromBytes(const Bytes &bytes)
{
    for (std::size_t offset = 0; offset + 4 <= bytes.size(); ++offset) {
        const bool secure = offset + 8 <= bytes.size()
            && std::string_view(
                   reinterpret_cast<const char *>(bytes.data() + offset), 8)
                == "https://";
        const bool plain = offset + 7 <= bytes.size()
            && std::string_view(
                   reinterpret_cast<const char *>(bytes.data() + offset), 7)
                == "http://";
        if (!secure && !plain) continue;
        const std::size_t schemeSize = secure ? 8 : 7;
        if (offset + schemeSize >= bytes.size()
            || bytes[offset + schemeSize] <= 0x20) {
            continue;
        }
        std::size_t end = offset;
        while (end < bytes.size()) {
            const unsigned char character = bytes[end];
            if (character <= 0x20 || character == 0x7f || character == '"'
                || character == '\'' || character == '\\') {
                break;
            }
            ++end;
        }
        std::string url(bytes.begin() + offset, bytes.begin() + end);
        if (!secure) url = "https://" + url.substr(7);
        return url;
    }
    return {};
}

std::string appendInternalCookie(std::string url, const std::string &cookie)
{
    if (cookie.empty()) return url;
    const auto encoded = hexLower(
        Bytes(cookie.begin(), cookie.end()));
    url += "#qqcookie=";
    url.append(encoded.begin(), encoded.end());
    return url;
}

std::string percentEncodeFileName(const std::string &value)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (const unsigned char character : value) {
        if (std::isalnum(character) || character == '-' || character == '_'
            || character == '.' || character == '~') {
            result.push_back(static_cast<char>(character));
        } else {
            result.push_back('%');
            result.push_back(hex[character >> 4]);
            result.push_back(hex[character & 0x0f]);
        }
    }
    return result;
}

std::string urlFromProto(const Bytes &data, int depth = 0)
{
    if (depth > 5) return {};
    std::string direct = urlFromBytes(data);
    if (!direct.empty()) return direct;
    try {
        for (const auto &field : parseProtoFields(data)) {
            if (field.wire != 2 || field.data.empty()) continue;
            if (auto url = urlFromProto(field.data, depth + 1); !url.empty()) {
                return url;
            }
        }
    } catch (const std::exception &) {
    }
    return {};
}

std::string decodeXmlEntities(std::string value)
{
    const std::array<std::pair<std::string_view, std::string_view>, 5> entities{{
        {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
        {"&apos;", "'"}, {"&amp;", "&"},
    }};
    for (const auto &[encoded, decoded] : entities) {
        std::size_t position = 0;
        while ((position = value.find(encoded, position)) != std::string::npos) {
            value.replace(position, encoded.size(), decoded);
            position += decoded.size();
        }
    }
    return value;
}

std::string xmlAttribute(std::string_view xml, std::string_view name)
{
    const std::string key = " " + std::string(name) + "=\"";
    const std::size_t start = xml.find(key);
    if (start == std::string_view::npos) return {};
    const std::size_t valueStart = start + key.size();
    const std::size_t end = xml.find('"', valueStart);
    if (end == std::string_view::npos) return {};
    return decodeXmlEntities(
        std::string(xml.substr(valueStart, end - valueStart)));
}

std::string firstXmlText(std::string_view xml, std::string_view tag)
{
    const std::string open = "<" + std::string(tag);
    const std::string close = "</" + std::string(tag) + ">";
    const std::size_t start = xml.find(open);
    if (start == std::string_view::npos) return {};
    const std::size_t contentStart = xml.find('>', start);
    if (contentStart == std::string_view::npos) return {};
    const std::size_t end = xml.find(close, contentStart + 1);
    if (end == std::string_view::npos) return {};
    std::string value(xml.substr(
        contentStart + 1, end - contentStart - 1));
    const std::size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const std::size_t last = value.find_last_not_of(" \t\r\n");
    value = value.substr(first, last - first + 1);
    return decodeXmlEntities(std::move(value));
}

std::string decodeRichTemplate(Bytes data)
{
    if (data.empty()) return {};
    if (data.size() > 1 && data[0] == 0x01
        && static_cast<unsigned char>(data[1]) == 0x78) {
        data.erase(data.begin());
    }
    if (!data.empty() && (data.front() == '<' || data.front() == '{')) {
        return std::string(data.begin(), data.end());
    }

    z_stream stream{};
    stream.next_in = data.data();
    stream.avail_in = static_cast<uInt>(
        std::min<std::size_t>(data.size(), std::numeric_limits<uInt>::max()));
    if (inflateInit2(&stream, 15 + 32) != Z_OK) return {};
    std::string result;
    std::array<std::uint8_t, 16384> buffer{};
    int status = Z_OK;
    while (status == Z_OK && result.size() < 1024 * 1024) {
        stream.next_out = buffer.data();
        stream.avail_out = static_cast<uInt>(buffer.size());
        status = inflate(&stream, Z_NO_FLUSH);
        const std::size_t produced = buffer.size() - stream.avail_out;
        result.append(reinterpret_cast<const char *>(buffer.data()), produced);
        if (stream.avail_in == 0 && produced == 0) break;
    }
    inflateEnd(&stream);
    return status == Z_STREAM_END ? result : std::string{};
}

Bytes inflateGzip(const Bytes &data)
{
    if (data.empty()) return {};
    z_stream stream{};
    stream.next_in = const_cast<Bytef *>(data.data());
    stream.avail_in = static_cast<uInt>(
        std::min<std::size_t>(data.size(), std::numeric_limits<uInt>::max()));
    if (inflateInit2(&stream, 15 + 32) != Z_OK) return {};
    Bytes result;
    std::array<std::uint8_t, 16384> buffer{};
    int status = Z_OK;
    while (status == Z_OK && result.size() < 16 * 1024 * 1024) {
        stream.next_out = buffer.data();
        stream.avail_out = static_cast<uInt>(buffer.size());
        status = inflate(&stream, Z_NO_FLUSH);
        const std::size_t produced = buffer.size() - stream.avail_out;
        result.insert(result.end(), buffer.begin(), buffer.begin() + produced);
        if (stream.avail_in == 0 && produced == 0) break;
    }
    inflateEnd(&stream);
    return status == Z_STREAM_END ? result : Bytes{};
}

struct RichMessageMeta
{
    std::string label;
    std::string resId;
    std::string fileName;
    bool forwarded = false;
};

RichMessageMeta lightAppMeta(const Bytes &data)
{
    const auto encoded = readProtoStringAt(data, std::array{1});
    if (encoded.empty()) return {};
    const std::string json = decodeRichTemplate(Bytes(encoded.begin(), encoded.end()));
    if (json.empty()) return {};
    json_tokener *tokener = json_tokener_new();
    if (!tokener) return {};
    json_object *root = json_tokener_parse_ex(tokener, json.data(), json.size());
    const auto error = json_tokener_get_error(tokener);
    json_tokener_free(tokener);
    if (error != json_tokener_success || !root) {
        if (root) json_object_put(root);
        return {};
    }
    RichMessageMeta result;
    json_object *app = nullptr;
    json_object *meta = nullptr;
    json_object *detail = nullptr;
    json_object *resId = nullptr;
    if (json_object_is_type(root, json_type_object)
        && json_object_object_get_ex(root, "app", &app)
        && json_object_is_type(app, json_type_string)
        && std::string_view(json_object_get_string(app)) == "com.tencent.multimsg"
        && json_object_object_get_ex(root, "meta", &meta)
        && json_object_object_get_ex(meta, "detail", &detail)) {
        if (json_object_object_get_ex(detail, "resid", &resId)
            && json_object_is_type(resId, json_type_string)) {
            result.resId = json_object_get_string(resId);
        }
        json_object *fileName = nullptr;
        if (json_object_object_get_ex(detail, "uniseq", &fileName)
            && json_object_is_type(fileName, json_type_string)) {
            result.fileName = json_object_get_string(fileName);
        }
        result.forwarded = !result.resId.empty() || !result.fileName.empty();
        result.label = "[聊天记录]";
        json_object *title = nullptr;
        if (json_object_object_get_ex(detail, "source", &title)
            && json_object_is_type(title, json_type_string)) {
            const std::string value = json_object_get_string(title);
            if (!value.empty() && value != "聊天记录") result.label += " " + value;
        }
    }
    json_object_put(root);
    return result;
}

RichMessageMeta richMessageMeta(const Bytes &data)
{
    std::string xml;
    try {
        for (const auto &field : parseProtoFields(data)) {
            if (field.number == 1 && field.wire == 2) {
                xml = decodeRichTemplate(field.data);
                break;
            }
        }
    } catch (const std::exception &) {
        return {};
    }
    if (xml.empty()) return {};
    const std::string brief = xmlAttribute(xml, "brief");
    const std::string action = xmlAttribute(xml, "action");
    const std::string title = firstXmlText(xml, "title");
    RichMessageMeta result;
    if (action == "viewMultiMsg" || brief.find("聊天记录") != std::string::npos) {
        result.forwarded = true;
        result.resId = xmlAttribute(xml, "m_resid");
        result.fileName = xmlAttribute(xml, "m_fileName");
        if (!title.empty() && title != "聊天记录") {
            result.label = "[聊天记录] " + title;
        } else {
            result.label = "[聊天记录]";
        }
        return result;
    }
    if (!brief.empty()) result.label = "[卡片消息] " + brief;
    else if (!title.empty()) result.label = "[卡片消息] " + title;
    return result;
}

void assignFileMetadata(IncomingMessage &message, std::string name,
                        std::uint64_t size, std::string fileId,
                        std::string fileUuid, std::string fileHash,
                        std::string fileMd5, std::string url)
{
    message.fileName = std::move(name);
    message.fileSize = size;
    message.fileId = std::move(fileId);
    message.fileUuid = std::move(fileUuid);
    message.fileHash = std::move(fileHash);
    message.fileMd5 = std::move(fileMd5);
    message.mediaKind = mediaKindForFile(message.fileName, url);
    if (message.mediaKind == MediaKind::Video) {
        message.mediaDownloadUrl = std::move(url);
    } else if (message.mediaKind == MediaKind::Image) {
        message.mediaUrl = url;
        message.mediaAnimated = gifMediaUrl(url);
    } else {
        message.mediaDownloadUrl = std::move(url);
    }
    if (message.fileName.empty()) {
        message.fileName = message.mediaKind == MediaKind::Video ? "视频"
            : message.mediaKind == MediaKind::Image ? "图片"
            : "QQ 文件";
    }
}

void parseNotOnlineFile(const Bytes &data, IncomingMessage &message)
{
    std::string name;
    std::string uuid;
    std::string fileHash;
    std::string md5;
    std::string url;
    std::uint64_t size = 0;
    try {
        for (const auto &field : parseProtoFields(data)) {
            if (field.number == 3 && field.wire == 2) {
                uuid.assign(field.data.begin(), field.data.end());
            } else if (field.number == 4 && field.wire == 2) {
                const auto encoded = hexLower(field.data);
                md5.assign(encoded.begin(), encoded.end());
            } else if (field.number == 5 && field.wire == 2) {
                name.assign(field.data.begin(), field.data.end());
            } else if (field.number == 6 && field.wire == 0) {
                size = field.value;
            } else if (field.number == 11 && field.wire == 2) {
                if (url.empty()) url = urlFromBytes(field.data);
            } else if (field.number == 57 && field.wire == 2) {
                fileHash.assign(field.data.begin(), field.data.end());
            }
        }
    } catch (const std::exception &) {
        return;
    }
    if (url.empty()) url = urlFromProto(data);
    if (name.empty() && uuid.empty() && size == 0 && url.empty()) return;
    assignFileMetadata(message, std::move(name), size, {}, std::move(uuid),
                       std::move(fileHash), std::move(md5), std::move(url));
}

void parseTransElemFile(const Bytes &data, IncomingMessage &message)
{
    std::uint64_t type = 0;
    Bytes value;
    try {
        for (const auto &field : parseProtoFields(data)) {
            if (field.number == 1 && field.wire == 0) type = field.value;
            if (field.number == 2 && field.wire == 2) value = field.data;
        }
    } catch (const std::exception &) {
        return;
    }
    if (type != 24 || value.size() < 3) return;
    const std::size_t packedSize =
        static_cast<std::size_t>(value[1]) << 8 | value[2];
    if (packedSize == 0 || packedSize > value.size() - 3) return;
    const Bytes packed(value.begin() + 3, value.begin() + 3 + packedSize);

    Bytes info;
    std::string outerName;
    try {
        for (const auto &field : parseProtoFields(packed)) {
            if (field.number == 2 && field.wire == 2) {
                outerName.assign(field.data.begin(), field.data.end());
            } else if (field.number == 7 && field.wire == 2) {
                for (const auto &inner : parseProtoFields(field.data)) {
                    if (inner.number == 2 && inner.wire == 2) info = inner.data;
                }
            }
        }
    } catch (const std::exception &) {
        return;
    }
    if (info.empty()) return;

    std::string fileId;
    std::string name = std::move(outerName);
    std::string md5;
    std::uint64_t size = 0;
    try {
        for (const auto &field : parseProtoFields(info)) {
            if (field.number == 2 && field.wire == 2) {
                fileId.assign(field.data.begin(), field.data.end());
            } else if (field.number == 3 && field.wire == 0) {
                size = field.value;
            } else if (field.number == 4 && field.wire == 2) {
                name.assign(field.data.begin(), field.data.end());
            } else if (field.number == 8 && field.wire == 2) {
                md5.assign(field.data.begin(), field.data.end());
            }
        }
    } catch (const std::exception &) {
        return;
    }
    if (fileId.empty()) return;
    assignFileMetadata(message, std::move(name), size, std::move(fileId), {},
                       {}, std::move(md5), {});
}

void parseFileExtra(const Bytes &data, IncomingMessage &message)
{
    try {
        for (const auto &field : parseProtoFields(data)) {
            if (field.number == 1 && field.wire == 2) {
                parseNotOnlineFile(field.data, message);
                return;
            }
        }
    } catch (const std::exception &) {
    }
}

void parseVoiceMsgInfo(const Bytes &payload, IncomingMessage &message)
{
    try {
        const auto bodies = readProtoMessages(payload, 1);
        if (bodies.empty()) return;
        const auto node = readProtoStringAt(bodies.front(), std::array{1});
        message.mediaNode.assign(node.begin(), node.end());
        const auto duration =
            readProtoUIntAt(bodies.front(), std::array{1, 1, 8});
        message.voiceDuration =
            duration ? static_cast<std::uint32_t>(*duration) : 0;
        message.mediaKind = MediaKind::Voice;
    } catch (const std::exception &) {
    }
}

bool parseLegacyVoice(const Bytes &data, IncomingMessage &message)
{
    std::string url;
    std::uint32_t duration = 0;
    bool voiceFields = false;
    try {
        for (const auto &field : parseProtoFields(data)) {
            if (field.number == 1) voiceFields = true;
            if (field.number == 19 && field.wire == 0) {
                duration = static_cast<std::uint32_t>(field.value);
            } else if ((field.number == 17 || field.number == 31)
                       && field.wire == 2 && url.empty()) {
                url = urlFromBytes(field.data);
            }
        }
    } catch (const std::exception &) {
    }
    if (duration == 0 && (url.empty() || !voiceFields)) return false;
    if (url.empty()) url = urlFromProto(data);
    message.mediaKind = MediaKind::Voice;
    message.voiceDuration = duration;
    if (!url.empty()) message.mediaUrl = std::move(url);
    return true;
}

void parseRichText(const Bytes &richText, IncomingMessage &message, bool allowReply = true)
{
    debugDump("rich-text", richText);
    std::string fallback;
    MediaKind fallbackKind = MediaKind::NoMedia;
    bool modernMedia = false;
    enum class ReplyPrefix { Outside, Leading, Automatic, Duplicate };
    auto replyPrefix = ReplyPrefix::Outside;
    std::string automaticMention;
    auto remember = [&](std::string label, MediaKind kind = MediaKind::NoMedia) {
        if (fallback.empty() || (fallbackKind == MediaKind::NoMedia && kind != MediaKind::NoMedia)) {
            fallback = std::move(label);
            fallbackKind = kind;
        }
    };
    auto addFace = [&](std::uint64_t id) {
        if (id <= std::numeric_limits<std::uint32_t>::max()) {
            message.faces.push_back({message.text.size(), static_cast<std::uint32_t>(id)});
        }
        message.text += facePlaceholder;
    };
    auto setMedia = [&](MediaKind kind, std::string url, bool modern) {
        if (url.empty() || (!message.mediaUrl.empty() && (!modern || modernMedia))) return;
        message.mediaKind = kind;
        message.mediaAnimated =
            kind != MediaKind::Video && gifMediaUrl(url);
        message.mediaUrl = std::move(url);
        modernMedia = modern;
    };
    auto imageUrl = [](const std::vector<ProtoField> &fields, std::array<int, 4> order) {
        for (const int number : order) {
            for (const auto &field : fields) {
                if (field.number != number || field.wire != 2 || field.data.empty()) continue;
                std::string value(field.data.begin(), field.data.end());
                if (value.starts_with("https://")) return value;
                if (value.starts_with("http://")) return "https://" + value.substr(7);
                if (value.starts_with('/')) return "https://gchat.qpic.cn" + value;
            }
        }
        return std::string{};
    };

    for (const auto &field : parseProtoFields(richText)) {
        if (field.number == 4 && field.wire == 2) {
            if (parseLegacyVoice(field.data, message)) {
                remember("[语音]", MediaKind::Voice);
            }
            continue;
        }
        if (field.number == 3 && field.wire == 2) {
            parseNotOnlineFile(field.data, message);
            if (message.mediaKind == MediaKind::File) {
                remember("[文件] " + message.fileName, MediaKind::File);
            } else if (message.mediaKind == MediaKind::Video) {
                remember("[视频]", MediaKind::Video);
            } else if (message.mediaKind == MediaKind::Image) {
                remember("[图片]", MediaKind::Image);
            }
            continue;
        }
        if (field.number != 2 || field.wire != 2) continue;
        try {
            for (const auto &element : parseProtoFields(field.data)) {
                if (element.wire != 2) continue;
                // Flags and extra sender metadata can occur between SrcMsg
                // and the first text element; they are not user content.
                if (element.number != 1 && element.number != 45
                    && element.number != 9 && element.number != 16 && element.number != 37) {
                    replyPrefix = ReplyPrefix::Outside;
                }
                switch (element.number) {
                case 1: {
                    std::string text;
                    std::uint64_t mentionType = 0, target = 0, legacyTarget = 0;
                    const bool afterQuote = replyPrefix != ReplyPrefix::Outside;
                    for (const auto &entry : parseProtoFields(element.data)) {
                        if (entry.number == 1 && entry.wire == 2) {
                            text.assign(entry.data.begin(), entry.data.end());
                        } else if (afterQuote && entry.number == 3 && entry.wire == 2
                                   && entry.data.size() >= 11) {
                            for (std::size_t i = 7; i < 11; ++i) {
                                legacyTarget = (legacyTarget << 8) | entry.data[i];
                            }
                        } else if (afterQuote && entry.number == 12 && entry.wire == 2) {
                            try {
                                for (const auto &extra : parseProtoFields(entry.data)) {
                                    if (extra.number == 3 && extra.wire == 0) mentionType = extra.value;
                                    if (extra.number == 4 && extra.wire == 0) target = extra.value;
                                }
                            } catch (const std::out_of_range &) {
                            } catch (const std::runtime_error &) {
                            }
                        }
                    }
                    if (afterQuote) {
                        const auto sender = message.reply->sender;
                        const bool matchesSender = !sender
                            || ((!target || target == sender)
                                && (!legacyTarget || legacyTarget == sender));
                        if (mentionType == 2 && matchesSender && text.starts_with('@')) {
                            if (replyPrefix == ReplyPrefix::Leading && target == 0
                                && (sender == 0 || legacyTarget == sender)) {
                                automaticMention = text;
                                replyPrefix = ReplyPrefix::Automatic;
                                break;
                            }
                            // Some replies repeat the leading addressee in a second
                            // text element, with either the legacy or NT UIN set.
                            if (replyPrefix == ReplyPrefix::Automatic && text == automaticMention
                                && (target || legacyTarget)) {
                                replyPrefix = ReplyPrefix::Duplicate;
                                break;
                            }
                        }
                        const bool blank = text.find_first_not_of(" \t\r\n") == std::string::npos;
                        if (blank && mentionType == 0 && legacyTarget == 0) break;
                        replyPrefix = ReplyPrefix::Outside;
                    }
                    message.text += text;
                    break;
                }
                case 2: {
                    std::uint64_t id = 0; // Face 0 is the protobuf default.
                    for (const auto &face : parseProtoFields(element.data)) {
                        if (face.number == 1 && face.wire == 0) id = face.value;
                    }
                    addFace(id);
                    break;
                }
                case 4:
                case 8: {
                    if (element.number == 4
                        && parseLegacyVoice(element.data, message)) {
                        remember("[语音]", MediaKind::Voice);
                        break;
                    }
                    remember("[图片]", MediaKind::Image);
                    setMedia(MediaKind::Image,
                             imageUrl(parseProtoFields(element.data),
                                      element.number == 4 ? std::array{12, 14, 15, 3}
                                                          : std::array{14, 15, 16, 2}),
                             false);
                    break;
                }
                case 6: {
                    std::string summary;
                    Bytes faceId;
                    for (const auto &entry : parseProtoFields(element.data)) {
                        if (entry.number == 1 && entry.wire == 2) {
                            summary.assign(entry.data.begin(), entry.data.end());
                        } else if (entry.number == 4 && entry.wire == 2) {
                            faceId = entry.data;
                        }
                    }
                    remember(summary.empty() ? "[动画表情]" : summary,
                             MediaKind::Sticker);
                    if (faceId.size() >= 2) {
                        const auto encoded = hexLower(faceId);
                        const std::string emojiId(encoded.begin(), encoded.end());
                        setMedia(
                            MediaKind::Sticker,
                            "https://gxh.vip.qq.com/club/item/parcel/item/"
                                + emojiId.substr(0, 2) + "/" + emojiId
                                + "/raw300.gif",
                            true);
                    }
                    break;
                }
                case 5:
                    parseTransElemFile(element.data, message);
                    if (!message.fileId.empty()) {
                        remember("[文件] " + message.fileName, MediaKind::File);
                    }
                    break;
                case 12: {
                    auto meta = richMessageMeta(element.data);
                    if (meta.forwarded) {
                        message.forwardResId = std::move(meta.resId);
                        message.forwardFileName = std::move(meta.fileName);
                    }
                    remember(meta.label.empty()
                                 ? "[卡片消息]" : std::move(meta.label));
                    break;
                }
                case 19: remember("[视频]", MediaKind::Video); break;
                case 45: {
                    if (!allowReply || message.reply) break;
                    ReplyQuote reply;
                    BinaryWriter quotedRichText;
                    for (const auto &entry : parseProtoFields(element.data)) {
                        if (entry.number == 1 && entry.wire == 0 && !reply.sequence) {
                            reply.sequence = entry.value;
                        } else if (entry.number == 2 && entry.wire == 0) {
                            reply.sender = entry.value;
                        } else if (entry.number == 5 && entry.wire == 2) {
                            writeProtoMessage(quotedRichText, 2, entry.data);
                        } else if (entry.number == 8 && entry.wire == 2) {
                            for (const auto &attr :
                                 parseProtoFields(entry.data)) {
                                if (attr.number == 3 && attr.wire == 0) {
                                    reply.messageId = attr.value;
                                } else if (attr.number == 6
                                           && attr.wire == 2) {
                                    reply.senderUid.assign(
                                        attr.data.begin(), attr.data.end());
                                }
                            }
                        }
                    }
                    IncomingMessage quoted;
                    try {
                        parseRichText(quotedRichText.data(), quoted, false);
                    } catch (const std::out_of_range &) {
                    } catch (const std::runtime_error &) {
                    }
                    reply.text = std::move(quoted.text);
                    for (auto &character : reply.text) {
                        if (character == '\n' || character == '\r' || character == '\t') {
                            character = ' ';
                        }
                    }
                    if (reply.text.find_first_not_of(' ') == std::string::npos) reply.text.clear();
                    constexpr std::size_t limit = 240;
                    if (reply.text.size() > limit) {
                        auto end = limit;
                        while ((static_cast<unsigned char>(reply.text[end]) & 0xc0) == 0x80) --end;
                        reply.text.resize(end);
                        reply.text += "…";
                    }
                    message.reply = std::move(reply);
                    replyPrefix = ReplyPrefix::Leading;
                    break;
                }
                case 51: {
                    const auto meta = lightAppMeta(element.data);
                    if (meta.forwarded) {
                        message.forwardResId = meta.resId;
                        message.forwardFileName = meta.fileName;
                        remember(meta.label);
                    } else {
                        remember("[链接]");
                    }
                    break;
                }
                case 53: {
                    std::uint64_t service = 0, business = 0;
                    Bytes payload;
                    for (const auto &common : parseProtoFields(element.data)) {
                        if (common.number == 1 && common.wire == 0) service = common.value;
                        if (common.number == 2 && common.wire == 2) payload = common.data;
                        if (common.number == 3 && common.wire == 0) business = common.value;
                    }
                    if (service == 33 || service == 37) {
                        const int idField = service == 33 ? 1 : 3;
                        const auto face = parseProtoFields(payload);
                        const auto id = std::find_if(face.begin(), face.end(), [idField](const auto &entry) {
                            return entry.number == idField && entry.wire == 0;
                        });
                        if (id != face.end()) addFace(id->value);
                        else if (service == 33 && !face.empty()) addFace(0);
                        else message.text += facePlaceholder;
                        break;
                    }
                    if (service != 48) {
                        remember("[卡片消息]");
                        break;
                    }
                    if (business == 12 || business == 22) {
                        parseVoiceMsgInfo(payload, message);
                        remember("[语音]", MediaKind::Voice);
                        break;
                    }
                    const bool video = business == 11 || business == 21;
                    if (!video && business != 10 && business != 20) {
                        IncomingMessage file;
                        parseNotOnlineFile(payload, file);
                        if (file.mediaKind != MediaKind::NoMedia) {
                            message.mediaKind = file.mediaKind;
                            message.mediaUrl = std::move(file.mediaUrl);
                            message.mediaDownloadUrl =
                                std::move(file.mediaDownloadUrl);
                            message.fileName = std::move(file.fileName);
                            message.fileSize = file.fileSize;
                            message.fileId = std::move(file.fileId);
                            message.fileUuid = std::move(file.fileUuid);
                            message.fileHash = std::move(file.fileHash);
                            message.fileMd5 = std::move(file.fileMd5);
                            remember(
                                message.mediaKind == MediaKind::File
                                    ? "[文件] " + message.fileName
                                    : message.mediaKind == MediaKind::Video
                                        ? "[视频]" : "[图片]",
                                message.mediaKind);
                        } else {
                            remember("[附件]");
                        }
                        break;
                    }
                    const auto kind = video ? MediaKind::Video : MediaKind::Image;
                    remember(video ? "[视频]" : "[图片]", kind);
                    try {
                        const auto bodies = readProtoMessages(payload, 1);
                        if (!bodies.empty()) {
                            const auto node =
                                readProtoStringAt(bodies.front(), std::array{1});
                            message.mediaNode.assign(node.begin(), node.end());
                        }
                        if (bodies.empty()) break;
                        std::optional<Bytes> coverBody;
                        for (std::size_t index = 0; index < bodies.size(); ++index) {
                            const auto candidate = readProtoStringAt(
                                bodies[index], std::array{2, 1});
                            if (candidate.starts_with('/')) {
                                coverBody = bodies[index];
                                if (video && index > 0) break;
                            }
                        }
                        if (!coverBody) coverBody = bodies.front();
                        const auto path = readProtoStringAt(
                            *coverBody, std::array{2, 1});
                        auto host = readProtoStringAt(
                            *coverBody, std::array{2, 3});
                        const auto coverNode = readProtoStringAt(
                            *coverBody, std::array{1});
                        message.mediaThumbnailNode.assign(
                            coverNode.begin(), coverNode.end());
                        if (!path.starts_with('/')) break;
                        if (host.empty()) host = "multimedia.nt.qq.com.cn";
                        const auto rkey =
                            readProtoStringAt(payload, std::array{2, 1, 12, 30});
                        std::string thumbnail;
                        try {
                            thumbnail = readProtoStringAt(
                                *coverBody, std::array{2, 2, 3});
                        } catch (const std::out_of_range &) {
                        } catch (const std::runtime_error &) {
                        }
                        std::string url = "https://" + host + path;
                        const auto appendParameter = [&](std::string_view value) {
                            url += url.find('?') == std::string::npos ? "?" : "&";
                            if (value.starts_with('&')
                                || value.starts_with('?')) {
                                value.remove_prefix(1);
                            }
                            url += value;
                        };
                        if (thumbnail.starts_with("&spec=")
                            || thumbnail.starts_with("?spec=")) {
                            appendParameter(thumbnail);
                        } else {
                            appendParameter("spec=198");
                        }
                        if (url.find("rkey=") == std::string::npos
                            && rkey.starts_with("&rkey=")) {
                            appendParameter(rkey);
                        }
                        setMedia(kind, std::move(url), true);
                        if (!video) {
                            const auto picFormat = readProtoUIntAt(
                                *coverBody, std::array{1, 1, 5, 2});
                            if (picFormat && *picFormat == 2000) {
                                message.mediaAnimated = true;
                            }
                        }
                    } catch (const std::exception &) {
                    }
                    break;
                }
                default: break;
                }
            }
        } catch (const std::out_of_range &) {
            // An invalid optional element must not drop the adjacent text.
        } catch (const std::runtime_error &) {
        }
    }
    if (message.mediaKind == MediaKind::NoMedia) message.mediaKind = fallbackKind;
    if (message.text.empty()) {
        message.mediaOnly = message.mediaKind != MediaKind::NoMedia;
        message.text = std::move(fallback);
    }
}

Bytes buildInfoSyncRequest(const AppInfo &appInfo, const SessionState &state)
{
    BinaryWriter cookie;
    writeProtoUInt(cookie, 1, 0);

    BinaryWriter c2c;
    writeProtoMessage(c2c, 1, cookie.data());
    writeProtoUInt(c2c, 2, 0);
    writeProtoMessage(c2c, 3, cookie.data());

    BinaryWriter device;
    writeProtoString(device, 1, state.deviceName);
    writeProtoString(device, 2, appInfo.os);
    writeProtoString(device, 3, "");
    writeProtoString(device, 4, "");
    writeProtoString(device, 5, "linux");

    BinaryWriter business;
    writeProtoUInt(business, 1, 1);
    writeProtoUInt(business, 2, 1);

    const Bytes machineId = hexLower(state.guid);
    BinaryWriter registration;
    writeProtoString(registration, 1,
                     std::string(machineId.begin(), machineId.end()));
    writeProtoUInt(registration, 2, 0);
    writeProtoString(registration, 3, appInfo.currentVersion);
    writeProtoUInt(registration, 4, 1);
    writeProtoUInt(registration, 5, 2052);
    writeProtoMessage(registration, 6, device.data());
    writeProtoUInt(registration, 7, 0);
    writeProtoUInt(registration, 8, 6);
    writeProtoUInt(registration, 9, 0);
    writeProtoMessage(registration, 10, business.data());
    writeProtoUInt(registration, 11, 0);
    writeProtoUInt(registration, 12, 1);

    BinaryWriter unknown;
    writeProtoUInt(unknown, 1, 0);
    writeProtoUInt(unknown, 2, 2);

    BinaryWriter appState;
    writeProtoUInt(appState, 1, 0);
    writeProtoUInt(appState, 2, 0);
    writeProtoUInt(appState, 3, 0);

    const Bytes random = crypto::randomBytes(4);
    const std::uint32_t requestRandom =
        (static_cast<std::uint32_t>(random[0]) << 24)
        | (static_cast<std::uint32_t>(random[1]) << 16)
        | (static_cast<std::uint32_t>(random[2]) << 8) | random[3];

    BinaryWriter request;
    writeProtoUInt(request, 1, 735);
    writeProtoUInt(request, 2, requestRandom);
    writeProtoUInt(request, 4, 2);
    writeProtoUInt(request, 5, 0);
    writeProtoMessage(request, 6, c2c.data());
    writeProtoMessage(request, 8, {});
    writeProtoMessage(request, 9, registration.data());
    writeProtoMessage(request, 10, unknown.data());
    writeProtoMessage(request, 11, appState.data());
    return request.take();
}

void writeRepeatedUInts(BinaryWriter &writer, int field,
                        const std::vector<std::uint64_t> &values)
{
    for (const std::uint64_t value : values) writeProtoUInt(writer, field, value);
}

Bytes buildFriendListRequest(const Bytes &cookie = {})
{
    BinaryWriter biz1Data;
    writeRepeatedUInts(biz1Data, 1, {103, 102, 20002, 27394, 20009, 20037});
    BinaryWriter biz1;
    writeProtoUInt(biz1, 1, 1);
    writeProtoMessage(biz1, 2, biz1Data.data());

    BinaryWriter biz4Data;
    writeRepeatedUInts(biz4Data, 1, {100, 101, 102});
    BinaryWriter biz4;
    writeProtoUInt(biz4, 1, 4);
    writeProtoMessage(biz4, 2, biz4Data.data());

    BinaryWriter pull;
    writeProtoUInt(pull, 2, 300);
    writeProtoUInt(pull, 3, 0);
    writeProtoUInt(pull, 4, 13);
    if (!cookie.empty()) writeProtoMessage(pull, 5, cookie);
    writeProtoUInt(pull, 6, 1);
    writeProtoUInt(pull, 7, 0x7fffffffU);
    writeProtoMessage(pull, 10001, biz1.data());
    writeProtoMessage(pull, 10001, biz4.data());
    for (const std::uint64_t value : {13578, 13579, 13573, 13572, 13568}) {
        writeProtoUInt(pull, 10002, value);
    }
    writeProtoUInt(pull, 10003, 4051);

    BinaryWriter oidb;
    writeProtoUInt(oidb, 1, 0x0fd4);
    writeProtoUInt(oidb, 2, 1);
    writeProtoUInt(oidb, 3, 0);
    writeProtoMessage(oidb, 4, pull.data());
    writeProtoString(oidb, 5, "");
    writeProtoUInt(oidb, 12, 0);
    return oidb.take();
}

Bytes buildGroupListRequest()
{
    BinaryWriter fields1;
    for (const int field :
         {1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
          19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 5001,
          5002, 5003}) {
        writeProtoUInt(fields1, field, 1);
    }
    BinaryWriter fields2;
    for (int field = 1; field <= 8; ++field) {
        writeProtoUInt(fields2, field, 1);
    }
    BinaryWriter fields3;
    writeProtoUInt(fields3, 5, 1);
    writeProtoUInt(fields3, 6, 1);

    BinaryWriter config;
    writeProtoMessage(config, 1, fields1.data());
    writeProtoMessage(config, 2, fields2.data());
    writeProtoMessage(config, 3, fields3.data());

    BinaryWriter request;
    writeProtoMessage(request, 1, config.data());

    BinaryWriter oidb;
    writeProtoUInt(oidb, 1, 0x0fe5);
    writeProtoUInt(oidb, 2, 2);
    writeProtoUInt(oidb, 3, 0);
    writeProtoMessage(oidb, 4, request.data());
    writeProtoString(oidb, 5, "");
    writeProtoUInt(oidb, 12, 0);
    return oidb.take();
}

struct FriendListPage
{
    std::vector<ChatContact> contacts;
    Bytes cookie;
};

std::string cleanChatName(std::string name, std::uint64_t uin, int &rank)
{
    UErrorCode status = U_ZERO_ERROR;
    int32_t length = 0;
    u_strFromUTF8(nullptr, 0, &length, name.c_str(),
                  static_cast<int32_t>(name.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        rank = 1;
        return "QQ号 " + std::to_string(uin);
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> text(static_cast<std::size_t>(length) + 1);
    u_strFromUTF8(text.data(), static_cast<int32_t>(text.size()), &length,
                  name.c_str(), static_cast<int32_t>(name.size()), &status);
    if (U_FAILURE(status)) {
        rank = 1;
        return "QQ号 " + std::to_string(uin);
    }
    text.resize(length);
    while (!text.empty() && u_isUWhiteSpace(text.front())) text.erase(text.begin());
    while (!text.empty() && u_isUWhiteSpace(text.back())) text.pop_back();

    rank = 4;
    for (const UChar character : text) {
        const int type = u_charType(character);
        if (u_isUWhiteSpace(character) || type == U_CONTROL_CHAR
            || type == U_FORMAT_CHAR) {
            continue;
        }
        if ((type >= U_UPPERCASE_LETTER && type <= U_OTHER_LETTER)
            || type == U_TITLECASE_LETTER || type == U_MODIFIER_LETTER) {
            rank = 0;
        } else if (type >= U_DECIMAL_DIGIT_NUMBER
                   && type <= U_OTHER_NUMBER) {
            rank = std::min(rank, 1);
        } else if (type >= U_MATH_SYMBOL && type <= U_MODIFIER_SYMBOL) {
            rank = std::min(rank, 2);
        } else {
            rank = std::min(rank, 3);
        }
        break;
    }
    if (rank == 4) return "QQ号 " + std::to_string(uin);

    int32_t utf8Length = 0;
    status = U_ZERO_ERROR;
    u_strToUTF8(nullptr, 0, &utf8Length, text.data(),
                static_cast<int32_t>(text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return "QQ号 " + std::to_string(uin);
    }
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(utf8Length), '\0');
    u_strToUTF8(result.data(), utf8Length, &utf8Length, text.data(),
                static_cast<int32_t>(text.size()), &status);
    return U_FAILURE(status) ? "QQ号 " + std::to_string(uin) : result;
}

FriendListPage parseFriendListPayload(const Bytes &payload)
{
    const auto oidb = parseProtoFields(payload);
    std::uint64_t result = 0;
    std::string message;
    Bytes body;
    for (const auto &field : oidb) {
        if (field.number == 3 && field.wire == 0) result = field.value;
        if (field.number == 4 && field.wire == 2) body = field.data;
        if (field.number == 5 && field.wire == 2) {
            message.assign(field.data.begin(), field.data.end());
        }
    }
    if (result != 0) {
        throw std::runtime_error("QQ friend list error " + std::to_string(result)
                                 + (message.empty() ? "" : ": " + message));
    }

    const auto bodyFields = parseProtoFields(body);
    std::map<int, int> categorySort;
    for (const auto &field : bodyFields) {
        if (field.number != 102 || field.wire != 2) continue;
        int categoryId = 0;
        int sortId = 0;
        for (const auto &entry : parseProtoFields(field.data)) {
            if (entry.number == 1 && entry.wire == 0) {
                categoryId = static_cast<int>(entry.value);
            } else if (entry.number == 4 && entry.wire == 0) {
                sortId = static_cast<int>(entry.value);
            }
        }
        categorySort[categoryId] = sortId;
    }

    FriendListPage page;
    for (const auto &field : bodyFields) {
        if (field.number == 2 && field.wire == 2) {
            page.cookie = field.data;
            continue;
        }
        if (field.number != 101 || field.wire != 2) continue;
        ChatContact contact;
        std::string nickname;
        std::string remark;
        for (const auto &entryField : parseProtoFields(field.data)) {
            if (entryField.number == 1 && entryField.wire == 2) {
                contact.uid.assign(entryField.data.begin(), entryField.data.end());
            } else if (entryField.number == 2 && entryField.wire == 0) {
                contact.categoryId = static_cast<int>(entryField.value);
            } else if (entryField.number == 3 && entryField.wire == 0) {
                contact.uin = entryField.value;
            } else if (entryField.number == 10001 && entryField.wire == 2) {
                int key = -1;
                Bytes value;
                for (const auto &mapField : parseProtoFields(entryField.data)) {
                    if (mapField.number == 1 && mapField.wire == 0) {
                        key = static_cast<int>(mapField.value);
                    } else if (mapField.number == 2 && mapField.wire == 2) {
                        value = mapField.data;
                    }
                }
                if (key != 1 || value.empty()) continue;
                for (const auto &subField : parseProtoFields(value)) {
                    if (subField.number != 2 || subField.wire != 2) continue;
                    int dataKey = -1;
                    std::string dataValue;
                    for (const auto &mapField : parseProtoFields(subField.data)) {
                        if (mapField.number == 1 && mapField.wire == 0) {
                            dataKey = static_cast<int>(mapField.value);
                        } else if (mapField.number == 2 && mapField.wire == 2) {
                            dataValue.assign(mapField.data.begin(),
                                             mapField.data.end());
                        }
                    }
                    if (dataKey == 20002) nickname = dataValue;
                    if (dataKey == 103) remark = dataValue;
                }
            }
        }
        if (contact.uin == 0) continue;
        contact.nickname = !remark.empty() ? remark
                           : !nickname.empty() ? nickname
                                               : std::to_string(contact.uin);
        contact.nickname = cleanChatName(contact.nickname, contact.uin,
                                         contact.nameRank);
        contact.remark = remark;
        contact.categorySortId = categorySort[contact.categoryId];
        page.contacts.push_back(std::move(contact));
    }
    std::stable_sort(page.contacts.begin(), page.contacts.end(),
                     [](const ChatContact &left, const ChatContact &right) {
                         if (left.categorySortId != right.categorySortId) {
                             return left.categorySortId < right.categorySortId;
                         }
                         if (left.categoryId != right.categoryId) {
                             return left.categoryId < right.categoryId;
                         }
                         if (left.nameRank != right.nameRank) {
                             return left.nameRank < right.nameRank;
                         }
                         static UCollator *collator = [] {
                             UErrorCode status = U_ZERO_ERROR;
                             UCollator *value = ucol_open("zh_CN", &status);
                             return U_SUCCESS(status) ? value : nullptr;
                         }();
                         if (!collator) return left.nickname < right.nickname;
                         UErrorCode status = U_ZERO_ERROR;
                         const UCollationResult order = ucol_strcollUTF8(
                             collator, left.nickname.data(),
                             static_cast<int32_t>(left.nickname.size()),
                             right.nickname.data(),
                             static_cast<int32_t>(right.nickname.size()), &status);
                         if (U_FAILURE(status)) return left.nickname < right.nickname;
                         return order == UCOL_LESS;
                     });
    return page;
}

std::vector<ChatGroup> parseGroupListPayload(const Bytes &payload)
{
    std::uint64_t result = 0;
    std::string message;
    Bytes body;
    for (const auto &field : parseProtoFields(payload)) {
        if (field.number == 3 && field.wire == 0) result = field.value;
        if (field.number == 4 && field.wire == 2) body = field.data;
        if (field.number == 5 && field.wire == 2) {
            message.assign(field.data.begin(), field.data.end());
        }
    }
    if (result != 0) {
        throw std::runtime_error("QQ group list error " + std::to_string(result)
                                 + (message.empty() ? "" : ": " + message));
    }

    std::vector<ChatGroup> groups;
    for (const auto &field : parseProtoFields(body)) {
        if (field.number != 2 || field.wire != 2) continue;
        ChatGroup group;
        std::string remark;
        for (const auto &entry : parseProtoFields(field.data)) {
            if (entry.number == 3 && entry.wire == 0) {
                group.uin = entry.value;
            } else if (entry.number == 4 && entry.wire == 2) {
                for (const auto &info : parseProtoFields(entry.data)) {
                    if (info.number == 5 && info.wire == 2) {
                        group.name.assign(info.data.begin(), info.data.end());
                    }
                }
            } else if (entry.number == 5 && entry.wire == 2) {
                for (const auto &custom : parseProtoFields(entry.data)) {
                    if (custom.number == 3 && custom.wire == 2) {
                        remark.assign(custom.data.begin(), custom.data.end());
                    }
                }
            }
        }
        if (group.uin == 0) continue;
        if (!remark.empty()) group.name = std::move(remark);
        if (group.name.empty()) group.name = std::to_string(group.uin);
        groups.push_back(std::move(group));
    }
    return groups;
}

void appendReplyElement(BinaryWriter &richText,
                        const std::optional<ReplyQuote> &reply)
{
    if (!reply) return;
    BinaryWriter source;
    writeProtoUInt(source, 1, reply->sequence);
    writeProtoUInt(source, 2, reply->sender);
    writeProtoUInt(source, 3, unixTime());
    writeProtoUInt(source, 4, 0);
    BinaryWriter reserve;
    writeProtoUInt(reserve, 2, 2);
    writeProtoUInt(reserve, 3,
                   reply->messageId ? reply->messageId : reply->sequence);
    writeProtoString(reserve, 6, reply->senderUid);
    writeProtoMessage(source, 8, reserve.data());
    BinaryWriter replyElement;
    writeProtoMessage(replyElement, 45, source.data());
    writeProtoMessage(richText, 2, replyElement.data());
}

void appendTextWithMentions(BinaryWriter &richText,
                            const std::string &text,
                            const std::vector<MentionTarget> &mentions)
{
    struct MentionSpan
    {
        std::size_t start = 0;
        std::size_t end = 0;
        MentionTarget target;
    };
    std::vector<MentionSpan> spans;
    for (const auto &mention : mentions) {
        if (mention.name.empty()) continue;
        if (mention.uin == 0 && mention.name != "全体成员") continue;
        const std::string marker = "@" + mention.name;
        std::size_t offset = 0;
        while ((offset = text.find(marker, offset)) != std::string::npos) {
            spans.push_back({offset, offset + marker.size(), mention});
            offset += marker.size();
        }
    }
    std::sort(spans.begin(), spans.end(),
              [](const MentionSpan &left, const MentionSpan &right) {
                  if (left.start != right.start) return left.start < right.start;
                  return left.end > right.end;
              });
    std::vector<MentionSpan> ordered;
    for (const auto &span : spans) {
        if (!ordered.empty() && span.start < ordered.back().end) continue;
        ordered.push_back(span);
    }
    const auto appendTextElement = [&](std::string_view value) {
        if (value.empty()) return;
        BinaryWriter textMessage;
        writeProtoString(textMessage, 1, std::string(value));
        BinaryWriter element;
        writeProtoMessage(element, 1, textMessage.data());
        writeProtoMessage(richText, 2, element.data());
    };
    std::size_t offset = 0;
    for (const auto &span : ordered) {
        appendTextElement(std::string_view(text).substr(
            offset, span.start - offset));
        Bytes attribute(13);
        attribute[1] = 1;
        std::size_t characters = 0;
        for (std::size_t index = span.start; index < span.end; ++index) {
            const auto byte = static_cast<std::uint8_t>(text[index]);
            if ((byte & 0xc0) == 0x80) continue;
            characters += byte >= 0xf0 ? 2 : 1;
        }
        const auto length = static_cast<std::uint16_t>(
            std::min<std::size_t>(65535, characters));
        attribute[4] = static_cast<std::uint8_t>(length >> 8);
        attribute[5] = static_cast<std::uint8_t>(length & 0xff);
        attribute[6] = span.target.uin == 0 ? 1 : 0;
        for (int index = 0; index != 4; ++index) {
            attribute[7 + index] = static_cast<std::uint8_t>(
                (span.target.uin >> (24 - 8 * index)) & 0xff);
        }
        BinaryWriter mentionInfo;
        writeProtoUInt(mentionInfo, 3, span.target.uin == 0 ? 1 : 2);
        writeProtoUInt(mentionInfo, 4, 0);
        writeProtoUInt(mentionInfo, 5, 0);
        if (!span.target.uid.empty()) {
            writeProtoString(mentionInfo, 9, span.target.uid);
        }
        writeProtoUInt(mentionInfo, 11, 0);
        BinaryWriter textMessage;
        writeProtoString(
            textMessage, 1, text.substr(span.start, span.end - span.start));
        writeProtoMessage(textMessage, 3, attribute);
        writeProtoMessage(textMessage, 12, mentionInfo.data());
        BinaryWriter element;
        writeProtoMessage(element, 1, textMessage.data());
        writeProtoMessage(richText, 2, element.data());
        offset = span.end;
    }
    appendTextElement(std::string_view(text).substr(offset));
}

Bytes buildSendTextPayload(std::uint64_t peerUin, const std::string &peerUid,
                           const std::string &text, std::uint64_t clientSequence,
                           std::uint32_t random, bool group,
                           const std::optional<ReplyQuote> &reply = std::nullopt,
                           const std::vector<MentionTarget> &mentions = {},
                           const std::vector<FaceSpan> &faces = {})
{
    if (peerUin == 0 || text.empty() || (!group && peerUid.empty())) {
        throw std::invalid_argument("invalid QQ text message payload");
    }
    BinaryWriter richText;
    appendReplyElement(richText, reply);
    // FaceSpan offsets are UTF-8 byte positions, just like the receive path.
    std::size_t cursor = 0;
    for (const auto &span : faces) {
        if (span.offset < cursor || span.offset > text.size()
            || !std::string_view(text).substr(span.offset).starts_with(facePlaceholder)) {
            throw std::invalid_argument("invalid QQ face offset");
        }
        appendTextWithMentions(richText, text.substr(cursor, span.offset - cursor), mentions);
        BinaryWriter face, element;
        writeProtoUInt(face, 1, span.id);
        if (span.id < 260) {
            writeProtoMessage(element, 2, face.data());
        } else {
            BinaryWriter common;
            writeProtoUInt(common, 1, 33);
            writeProtoMessage(common, 2, face.data());
            writeProtoUInt(common, 3, 1);
            writeProtoMessage(element, 53, common.data());
        }
        writeProtoMessage(richText, 2, element.data());
        cursor = span.offset + facePlaceholder.size();
    }
    appendTextWithMentions(richText, text.substr(cursor), mentions);

    BinaryWriter body;
    writeProtoMessage(body, 1, richText.data());

    BinaryWriter routing;
    if (group) {
        BinaryWriter groupRoute;
        writeProtoUInt(groupRoute, 1, peerUin);
        writeProtoMessage(routing, 2, groupRoute.data());
    } else {
        BinaryWriter c2c;
        writeProtoUInt(c2c, 1, peerUin);
        writeProtoString(c2c, 2, peerUid);
        writeProtoMessage(routing, 1, c2c.data());
    }

    BinaryWriter content;
    writeProtoUInt(content, 1, 1);
    writeProtoUInt(content, 2, 0);
    writeProtoUInt(content, 3, 0);
    writeProtoUInt(content, 4, 0);

    BinaryWriter request;
    writeProtoMessage(request, 1, routing.data());
    writeProtoMessage(request, 2, content.data());
    writeProtoMessage(request, 3, body.data());
    writeProtoUInt(request, 4, clientSequence);
    writeProtoUInt(request, 5, random);
    return request.take();
}

Bytes httpPostInsecure(const std::string &host, std::uint16_t port,
                       const std::string &path, const Bytes &body,
                       Session *session, TcpSocket *connection = nullptr)
{
    TcpSocket local;
    auto &socket = connection ? *connection : local;
    if (socket.isOpen() && socket.waitReadable(0)) socket.close();
    if (!socket.isOpen() && !socket.connect(host, port, 15000)) return {};
    const std::string request =
        "POST " + path + " HTTP/1.1\r\n"
        "Host: " + host + ":" + std::to_string(port) + "\r\n"
        "User-Agent: Mozilla/5.0 (compatible; MSIE 10.0; Windows NT 6.2)\r\n"
        "Accept: */*\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        + (connection ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n");
    Bytes payload(request.begin(), request.end());
    payload.insert(payload.end(), body.begin(), body.end());
    if (!socket.writeAll(payload)) return {};
    Bytes response;
    const std::string marker = "\r\n\r\n";
    std::size_t bodyOffset = 0;
    std::optional<std::size_t> contentLength;
    bool chunked = false;
    bool complete = false;
    bool persistent = false;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        if (session) session->pumpIncoming(0);
        if (std::chrono::steady_clock::now() >= deadline) break;
        pollfd descriptor{socket.nativeHandle(), POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, 100);
        if (ready < 0) break;
        if (ready == 0) continue;
        std::array<std::uint8_t, 16384> buffer{};
        const ssize_t count = ::read(socket.nativeHandle(), buffer.data(),
                                     buffer.size());
        if (count <= 0) {
            complete = count == 0 && bodyOffset != 0 && !contentLength && !chunked;
            break;
        }
        response.insert(response.end(), buffer.begin(), buffer.begin() + count);
        if (response.size() > 16 * 1024 * 1024) break;
        if (bodyOffset == 0) {
            const auto headerEnd = std::search(
                response.begin(), response.end(), marker.begin(), marker.end());
            if (headerEnd == response.end()) continue;
            bodyOffset = static_cast<std::size_t>(headerEnd - response.begin()) + marker.size();
            std::string headers(response.begin(), headerEnd);
            std::transform(headers.begin(), headers.end(), headers.begin(),
                           [](unsigned char character) {
                               return static_cast<char>(std::tolower(character));
                           });
            if (headers.find(" 200 ") == std::string::npos) return {};
            persistent = headers.starts_with("http/1.1 ")
                && headers.find("\r\nconnection: close") == std::string::npos;
            chunked = headers.find("transfer-encoding: chunked") != std::string::npos;
            const auto lengthHeader = headers.find("\r\ncontent-length:");
            if (!chunked && lengthHeader != std::string::npos) {
                const auto first = headers.find_first_not_of(" \t", lengthHeader + 17);
                if (first == std::string::npos) return {};
                const auto end = headers.find("\r\n", first);
                const auto last = end == std::string::npos ? headers.size() : end;
                std::size_t length = 0;
                const auto parsed = std::from_chars(headers.data() + first,
                                                     headers.data() + last, length);
                if (parsed.ec != std::errc{} || parsed.ptr != headers.data() + last
                    || length > 16 * 1024 * 1024) return {};
                contentLength = length;
            }
        }
        if (contentLength && response.size() - bodyOffset >= *contentLength) {
            response.resize(bodyOffset + *contentLength);
            complete = true;
            break;
        }
        if (chunked) {
            std::size_t offset = bodyOffset;
            for (;;) {
                const auto end = std::search(response.begin() + offset, response.end(),
                                             "\r\n", "\r\n" + 2);
                if (end == response.end()) break;
                const auto lineEnd = static_cast<std::size_t>(end - response.begin());
                const auto semicolon = std::find(response.begin() + offset, end, ';');
                std::size_t length = 0;
                const auto *first = reinterpret_cast<const char *>(response.data() + offset);
                const auto *last = reinterpret_cast<const char *>(
                    response.data() + (semicolon - response.begin()));
                const auto parsed = std::from_chars(first, last, length, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != last || first == last) return {};
                offset = lineEnd + 2;
                if (length == 0) {
                    if (response.size() >= offset + 2
                        && response[offset] == '\r' && response[offset + 1] == '\n') {
                        complete = true;
                    } else {
                        const auto trailerEnd = std::search(response.begin() + offset, response.end(),
                                                            marker.begin(), marker.end());
                        complete = trailerEnd != response.end();
                    }
                    break;
                }
                if (length > response.size() - offset
                    || response.size() - offset - length < 2) break;
                offset += length;
                if (response[offset] != '\r' || response[offset + 1] != '\n') return {};
                offset += 2;
            }
            if (complete) break;
        }
    }
    if (!complete || bodyOffset == 0) return {};
    // Reuse only an explicitly framed HTTP/1.1 response, never a close-delimited body.
    if (connection && (!persistent || !contentLength || chunked)) socket.close();
    Bytes result(response.begin() + bodyOffset, response.end());
    if (chunked) result = decodeChunkedBody(result);
    return result;
}

struct HighwayEndpoint
{
    std::string host;
    std::uint16_t port = 0;
    Bytes ticket;
};

std::vector<HighwayEndpoint> fetchHighwayEndpoints(Session &session)
{
    BinaryWriter body;
    writeProtoUInt(body, 1, 0);
    writeProtoUInt(body, 2, 0);
    writeProtoUInt(body, 3, 16);
    writeProtoUInt(body, 4, 0);
    writeProtoString(
        body, 5,
        std::string(session.state().a2.begin(), session.state().a2.end()));
    writeProtoUInt(body, 6, 3);
    for (const std::uint64_t service : {1, 5, 10, 21}) {
        writeProtoUInt(body, 7, service);
    }
    writeProtoUInt(body, 9, 2);
    writeProtoUInt(body, 10, 9);
    writeProtoUInt(body, 11, 8);
    writeProtoString(body, 15, "1.0.1");
    BinaryWriter request;
    writeProtoMessage(request, 1281, body.data());
    const Bytes response =
        session.requestService("HttpConn.0x6ff_501", request.take());
    const auto responseBody = readProtoStringAt(response, std::array{1281});
    if (responseBody.empty()) {
        throw std::runtime_error("QQ highway session returned no data");
    }
    const Bytes bytes(responseBody.begin(), responseBody.end());
    const auto ticket = readProtoStringAt(bytes, std::array{1});
    std::vector<HighwayEndpoint> endpoints;
    for (const auto &server : readProtoMessages(bytes, 3)) {
        const auto service = readProtoUIntAt(server, std::array{1});
        if (!service || *service != 1) continue;
        for (const auto &address : readProtoMessages(server, 2)) {
            std::uint32_t ip = 0;
            std::uint16_t port = 0;
            bool haveIp = false;
            for (const auto &field : parseProtoFields(address)) {
                if (field.number == 2 && field.wire == 5
                    && field.data.size() == 4) {
                    ip = static_cast<std::uint32_t>(field.data[0])
                        | (static_cast<std::uint32_t>(field.data[1]) << 8)
                        | (static_cast<std::uint32_t>(field.data[2]) << 16)
                        | (static_cast<std::uint32_t>(field.data[3]) << 24);
                    haveIp = true;
                } else if (field.number == 2 && field.wire == 0) {
                    ip = static_cast<std::uint32_t>(field.value);
                    haveIp = true;
                } else if (field.number == 3 && field.wire == 0) {
                    port = static_cast<std::uint16_t>(field.value);
                }
            }
            if (haveIp && port != 0) {
                HighwayEndpoint endpoint;
                endpoint.ticket.assign(ticket.begin(), ticket.end());
                endpoint.host =
                    std::to_string(ip & 0xff) + "."
                    + std::to_string((ip >> 8) & 0xff) + "."
                    + std::to_string((ip >> 16) & 0xff) + "."
                    + std::to_string((ip >> 24) & 0xff);
                endpoint.port = port;
                endpoints.push_back(std::move(endpoint));
            }
        }
    }
    if (endpoints.empty() || ticket.empty()) {
        throw std::runtime_error("QQ highway endpoint is unavailable");
    }
    return endpoints;
}

HighwayEndpoint fetchHighwayEndpoint(Session &session)
{
    return fetchHighwayEndpoints(session).front();
}

Bytes buildHighwayExtend(const std::string &ukey, const Bytes &msgInfo,
                         const std::string &fileUuid, const Bytes &sha1,
                         const Bytes &uploadInfo)
{
    BinaryWriter extend;
    writeProtoString(extend, 1, fileUuid);
    writeProtoString(extend, 2, ukey);
    BinaryWriter network;
    for (const auto &field : parseProtoFields(uploadInfo)) {
        if (field.number != 3 || field.wire != 2) continue;
        std::uint32_t ip = 0;
        std::uint16_t port = 0;
        for (const auto &entry : parseProtoFields(field.data)) {
            if (entry.number == 1 && entry.wire == 0) {
                ip = static_cast<std::uint32_t>(entry.value);
            } else if (entry.number == 2 && entry.wire == 0) {
                port = static_cast<std::uint16_t>(entry.value);
            }
        }
        if (port == 0) continue;
        BinaryWriter domain;
        writeProtoUInt(domain, 1, 1);
        writeProtoString(domain, 2,
                         std::to_string(ip & 0xff) + "."
                             + std::to_string((ip >> 8) & 0xff) + "."
                             + std::to_string((ip >> 16) & 0xff) + "."
                             + std::to_string((ip >> 24) & 0xff));
        BinaryWriter ipv4;
        writeProtoMessage(ipv4, 1, domain.data());
        writeProtoUInt(ipv4, 2, port);
        writeProtoMessage(network, 1, ipv4.data());
    }
    writeProtoMessage(extend, 5, network.data());
    const Bytes msgInfoBytes(msgInfo.begin(), msgInfo.end());
    for (const auto &body : readProtoMessages(msgInfoBytes, 1)) {
        writeProtoMessage(extend, 6, body);
    }
    writeProtoUInt(extend, 10, 1024 * 1024);
    BinaryWriter hash;
    writeProtoString(hash, 1, std::string(sha1.begin(), sha1.end()));
    writeProtoMessage(extend, 11, hash.data());
    return extend.take();
}

bool uploadHighway(Session &session, const std::string &ukey,
                   const Bytes &msgInfo, const std::string &fileUuid,
                   const Bytes &uploadInfo, const Bytes &data, bool group)
{
    const HighwayEndpoint endpoint = fetchHighwayEndpoint(session);
    const Bytes fileMd5 = digest(data, EVP_md5());
    const Bytes fileSha1 = digest(data, EVP_sha1());
    const Bytes extend = buildHighwayExtend(
        ukey, msgInfo, fileUuid, fileSha1, uploadInfo);
    constexpr std::size_t chunkSize = 1024 * 1024;
    std::uint32_t sequence = 0;
    for (std::size_t offset = 0; offset < data.size(); offset += chunkSize) {
        const std::size_t length = std::min(chunkSize, data.size() - offset);
        const Bytes chunk(data.begin() + offset, data.begin() + offset + length);
        const Bytes chunkMd5 = digest(chunk, EVP_md5());
        BinaryWriter base;
        writeProtoUInt(base, 1, 1);
        writeProtoString(base, 2, std::to_string(session.state().uin));
        writeProtoString(base, 3, "PicUp.DataUp");
        writeProtoUInt(base, 4, ++sequence);
        writeProtoUInt(base, 6, session.appInfo().appId);
        writeProtoUInt(base, 7, 16);
        writeProtoUInt(base, 8, group ? 1004 : 1003);
        BinaryWriter segment;
        writeProtoUInt(segment, 2, data.size());
        writeProtoUInt(segment, 3, offset);
        writeProtoUInt(segment, 4, length);
        writeProtoString(
            segment, 6,
            std::string(endpoint.ticket.begin(), endpoint.ticket.end()));
        writeProtoString(
            segment, 8,
            std::string(chunkMd5.begin(), chunkMd5.end()));
        writeProtoString(
            segment, 9,
            std::string(fileMd5.begin(), fileMd5.end()));
        BinaryWriter signature;
        writeProtoUInt(signature, 1, 8);
        writeProtoString(
            signature, 2,
            std::string(session.state().a2.begin(), session.state().a2.end()));
        writeProtoUInt(signature, 3, session.appInfo().appId);
        BinaryWriter head;
        writeProtoMessage(head, 1, base.data());
        writeProtoMessage(head, 2, segment.data());
        if (!extend.empty()) writeProtoMessage(head, 3, extend);
        writeProtoUInt(head, 4, 0);
        writeProtoMessage(head, 5, signature.data());
        const Bytes headBytes = head.take();
        Bytes request(1 + 4 + 4 + headBytes.size() + chunk.size() + 1);
        std::size_t cursor = 0;
        request[cursor++] = 0x28;
        request[cursor++] = static_cast<std::uint8_t>((headBytes.size() >> 24) & 0xff);
        request[cursor++] = static_cast<std::uint8_t>((headBytes.size() >> 16) & 0xff);
        request[cursor++] = static_cast<std::uint8_t>((headBytes.size() >> 8) & 0xff);
        request[cursor++] = static_cast<std::uint8_t>(headBytes.size() & 0xff);
        request[cursor++] = static_cast<std::uint8_t>((chunk.size() >> 24) & 0xff);
        request[cursor++] = static_cast<std::uint8_t>((chunk.size() >> 16) & 0xff);
        request[cursor++] = static_cast<std::uint8_t>((chunk.size() >> 8) & 0xff);
        request[cursor++] = static_cast<std::uint8_t>(chunk.size() & 0xff);
        std::copy(headBytes.begin(), headBytes.end(), request.begin() + cursor);
        cursor += headBytes.size();
        std::copy(chunk.begin(), chunk.end(), request.begin() + cursor);
        cursor += chunk.size();
        request[cursor] = 0x29;
        const std::string path =
            "/cgi-bin/httpconn?htcmd=0x6FF0087&uin="
            + std::to_string(session.state().uin);
        const Bytes response = httpPostInsecure(
            endpoint.host, endpoint.port, path, request, &session);
        if (response.size() < 10 || response.front() != 0x28
            || response.back() != 0x29) {
            return false;
        }
        const std::size_t headLength =
            (static_cast<std::size_t>(response[1]) << 24)
            | (static_cast<std::size_t>(response[2]) << 16)
            | (static_cast<std::size_t>(response[3]) << 8) | response[4];
        if (headLength == 0 || headLength + 10 > response.size()) return false;
        const Bytes responseHead(response.begin() + 9,
                                 response.begin() + 9 + headLength);
        const auto errorCode = readProtoUIntAt(responseHead, std::array{3});
        const auto segmentCode = readProtoUIntAt(responseHead, std::array{2, 5});
        if ((errorCode && *errorCode != 0) || (segmentCode && *segmentCode != 0)) {
            return false;
        }
    }
    return true;
}

struct UploadedImage
{
    Bytes messageInfo;
    Bytes compat;
};

struct PreparedImageUpload
{
    UploadedImage uploaded;
    std::string ukey;
    std::string fileUuid;
    HighwayEndpoint endpoint;
    Bytes extend;
    Bytes data;
    Bytes fileMd5;
    bool group = false;
    std::uint64_t uin = 0;
    Bytes a2;
    std::uint32_t appId = 0;
};

Bytes buildOidbEnvelope(std::uint32_t command, std::uint32_t service,
                        const Bytes &body, bool byUin = false)
{
    BinaryWriter oidb;
    writeProtoUInt(oidb, 1, command);
    writeProtoUInt(oidb, 2, service);
    writeProtoUInt(oidb, 3, 0);
    writeProtoMessage(oidb, 4, body);
    writeProtoString(oidb, 5, "");
    writeProtoUInt(oidb, 12, byUin ? 1 : 0);
    return oidb.take();
}

PreparedImageUpload prepareImageUpload(
    Session &session, std::uint64_t peerUin, const std::string &peerUid,
    Bytes image, int type, std::uint32_t width, std::uint32_t height,
    std::uint32_t pictureFormat, std::optional<HighwayEndpoint> &endpoint)
{
    const bool group = type == 82;
    const Bytes fileMd5 = digest(image, EVP_md5());
    const Bytes fileSha1 = digest(image, EVP_sha1());
    if (fileMd5.empty() || fileSha1.empty()) {
        throw std::runtime_error("failed to hash QQ image");
    }
    const std::string md5 = hexDigest(fileMd5);
    const std::string sha1 = hexDigest(fileSha1);
    const std::string suffix = pictureFormat == 1000 ? "jpg"
        : pictureFormat == 1001 ? "png"
        : pictureFormat == 1002 ? "webp"
        : pictureFormat == 2000 ? "gif" : "img";

    BinaryWriter fileType;
    writeProtoUInt(fileType, 1, 1);
    writeProtoUInt(fileType, 2, pictureFormat);
    BinaryWriter fileInfo;
    writeProtoUInt(fileInfo, 1, image.size());
    writeProtoString(fileInfo, 2, md5);
    writeProtoString(fileInfo, 3, sha1);
    writeProtoString(fileInfo, 4, md5 + "." + suffix);
    writeProtoMessage(fileInfo, 5, fileType.data());
    writeProtoUInt(fileInfo, 6, width);
    writeProtoUInt(fileInfo, 7, height);
    writeProtoUInt(fileInfo, 9, 1);
    BinaryWriter uploadInfo;
    writeProtoMessage(uploadInfo, 1, fileInfo.data());
    writeProtoUInt(uploadInfo, 2, 0);

    const Bytes c2cReserve{
        0x08, 0x00, 0x18, 0x00, 0x20, 0x00, 0x42, 0x00, 0x50, 0x00,
        0x62, 0x00, 0x92, 0x01, 0x00, 0x9a, 0x01, 0x00, 0xa2, 0x01,
        0x0c, 0x08, 0x00, 0x12, 0x00, 0x18, 0x00, 0x20, 0x00, 0x28,
        0x00, 0x3a, 0x00,
    };
    const Bytes groupReserve{
        0x08, 0x00, 0x18, 0x00, 0x20, 0x00, 0x4a, 0x00, 0x50, 0x00,
        0x62, 0x00, 0x92, 0x01, 0x00, 0x9a, 0x01, 0x00, 0xaa, 0x01,
        0x0c, 0x08, 0x00, 0x12, 0x00, 0x18, 0x00, 0x20, 0x00, 0x28,
        0x00, 0x3a, 0x00,
    };
    BinaryWriter pictureExtension;
    writeProtoUInt(pictureExtension, 1, 0);
    writeProtoString(pictureExtension, 2, "[图片]");
    writeProtoMessage(
        pictureExtension, group ? 12 : 11,
        Bytes(group ? groupReserve.begin() : c2cReserve.begin(),
              group ? groupReserve.end() : c2cReserve.end()));
    BinaryWriter businessExtension;
    writeProtoMessage(businessExtension, 1, pictureExtension.data());
    writeProtoMessage(businessExtension, 2, {});
    writeProtoMessage(businessExtension, 3, {});

    BinaryWriter common;
    writeProtoUInt(common, 1, 1);
    writeProtoUInt(common, 2, 100);
    BinaryWriter scene;
    writeProtoUInt(scene, 101, 2);
    writeProtoUInt(scene, 102, 1);
    if (group) {
        BinaryWriter groupInfo;
        writeProtoUInt(groupInfo, 1, peerUin);
        writeProtoUInt(scene, 200, 2);
        writeProtoMessage(scene, 202, groupInfo.data());
    } else {
        BinaryWriter c2c;
        writeProtoUInt(c2c, 1, 2);
        writeProtoString(c2c, 2, peerUid);
        writeProtoUInt(scene, 200, 1);
        writeProtoMessage(scene, 201, c2c.data());
    }
    BinaryWriter client;
    writeProtoUInt(client, 1, 2);
    BinaryWriter requestHead;
    writeProtoMessage(requestHead, 1, common.data());
    writeProtoMessage(requestHead, 2, scene.data());
    writeProtoMessage(requestHead, 3, client.data());

    const Bytes random = crypto::randomBytes(8);
    std::uint64_t clientRandomId = 0;
    for (const std::uint8_t byte : random) {
        clientRandomId = (clientRandomId << 8) | byte;
    }
    BinaryWriter uploadRequest;
    writeProtoMessage(uploadRequest, 1, uploadInfo.data());
    writeProtoUInt(uploadRequest, 2, 1);
    writeProtoUInt(uploadRequest, 3, 0);
    writeProtoUInt(uploadRequest, 4, clientRandomId);
    writeProtoUInt(uploadRequest, 5, group ? 2 : 1);
    writeProtoMessage(uploadRequest, 6, businessExtension.data());
    writeProtoUInt(uploadRequest, 7, 10);
    writeProtoUInt(uploadRequest, 8, 0);

    BinaryWriter mediaRequest;
    writeProtoMessage(mediaRequest, 1, requestHead.data());
    writeProtoMessage(mediaRequest, 2, uploadRequest.data());
    const std::uint32_t command = group ? 0x11c4 : 0x11c5;
    static constexpr char hex[] = "0123456789abcdef";
    std::string service = "OidbSvcTrpcTcp.0x";
    for (int shift = 12; shift >= 0; shift -= 4) {
        service.push_back(hex[(command >> shift) & 0xf]);
    }
    service += "_100";
    const Bytes response = session.requestService(
        service, buildOidbEnvelope(command, 100, mediaRequest.take()));

    std::int32_t result = 0;
    std::string error;
    Bytes mediaResponse;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number == 3 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 4 && field.wire == 2) {
            mediaResponse = field.data;
        } else if (field.number == 5 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ image upload failed: "
                                           + std::to_string(result)
                                     : error);
    }

    const auto responseCode = readProtoUIntAt(
        mediaResponse, std::array{1, 2});
    if (responseCode && *responseCode != 0) {
        const auto message = readProtoStringAt(
            mediaResponse, std::array{1, 3});
        throw std::runtime_error(message.empty()
                                     ? "QQ image upload was rejected"
                                     : message);
    }
    const auto uploadValue = readProtoStringAt(mediaResponse, std::array{2});
    if (uploadValue.empty()) {
        throw std::runtime_error("QQ image upload returned no data");
    }
    const Bytes upload(uploadValue.begin(), uploadValue.end());
    const auto ukey = readProtoStringAt(upload, std::array{1});
    UploadedImage uploaded;
    const auto uploadInfoBytes = readProtoStringAt(upload, std::array{6});
    uploaded.messageInfo.assign(uploadInfoBytes.begin(), uploadInfoBytes.end());
    const auto compat = readProtoStringAt(upload, std::array{8});
    uploaded.compat.assign(compat.begin(), compat.end());

    if (uploaded.messageInfo.empty()) {
        throw std::runtime_error("QQ image upload returned no message metadata");
    }
    PreparedImageUpload prepared;
    prepared.uploaded = std::move(uploaded);
    prepared.ukey = ukey;
    prepared.data = std::move(image);
    prepared.fileMd5 = fileMd5;
    prepared.group = group;
    prepared.uin = session.state().uin;
    prepared.a2 = session.state().a2;
    prepared.appId = session.appInfo().appId;
    if (!prepared.ukey.empty()) {
        const Bytes messageInfo(
            prepared.uploaded.messageInfo.begin(),
            prepared.uploaded.messageInfo.end());
        prepared.fileUuid = readProtoStringAt(
            messageInfo, std::array{1, 1, 2});
        if (prepared.fileUuid.empty()) {
            throw std::runtime_error("QQ image upload returned no file UUID");
        }
        if (!endpoint) endpoint = fetchHighwayEndpoint(session);
        prepared.endpoint = *endpoint;
        prepared.extend = buildHighwayExtend(
            prepared.ukey, messageInfo, prepared.fileUuid, fileSha1, upload);
    }
    return prepared;
}

Bytes buildHighwayChunk(const PreparedImageUpload &prepared, std::size_t offset,
                        std::size_t length, std::uint32_t sequence)
{
    const std::span<const std::uint8_t> chunk(prepared.data.data() + offset, length);
    const Bytes chunkMd5 = digest(chunk, EVP_md5());
    BinaryWriter base;
    writeProtoUInt(base, 1, 1);
    writeProtoString(base, 2, std::to_string(prepared.uin));
    writeProtoString(base, 3, "PicUp.DataUp");
    writeProtoUInt(base, 4, sequence);
    writeProtoUInt(base, 6, prepared.appId);
    writeProtoUInt(base, 7, 16);
    writeProtoUInt(base, 8, prepared.group ? 1004 : 1003);
    BinaryWriter segment;
    writeProtoUInt(segment, 2, prepared.data.size());
    writeProtoUInt(segment, 3, offset);
    writeProtoUInt(segment, 4, length);
    writeProtoString(
        segment, 6,
        std::string(prepared.endpoint.ticket.begin(),
                    prepared.endpoint.ticket.end()));
    writeProtoString(
        segment, 8, std::string(chunkMd5.begin(), chunkMd5.end()));
    writeProtoString(
        segment, 9, std::string(prepared.fileMd5.begin(), prepared.fileMd5.end()));
    BinaryWriter signature;
    writeProtoUInt(signature, 1, 8);
    writeProtoString(
        signature, 2,
        std::string(prepared.a2.begin(), prepared.a2.end()));
    writeProtoUInt(signature, 3, prepared.appId);
    BinaryWriter head;
    writeProtoMessage(head, 1, base.data());
    writeProtoMessage(head, 2, segment.data());
    if (!prepared.extend.empty()) writeProtoMessage(head, 3, prepared.extend);
    writeProtoUInt(head, 4, 0);
    writeProtoMessage(head, 5, signature.data());
    const Bytes headBytes = head.take();
    Bytes request(9 + headBytes.size() + chunk.size() + 1);
    std::size_t cursor = 0;
    request[cursor++] = 0x28;
    for (int shift = 24; shift >= 0; shift -= 8) {
        request[cursor++] =
            static_cast<std::uint8_t>((headBytes.size() >> shift) & 0xff);
    }
    for (int shift = 24; shift >= 0; shift -= 8) {
        request[cursor++] =
            static_cast<std::uint8_t>((chunk.size() >> shift) & 0xff);
    }
    std::copy(headBytes.begin(), headBytes.end(), request.begin() + cursor);
    cursor += headBytes.size();
    std::copy(chunk.begin(), chunk.end(), request.begin() + cursor);
    cursor += chunk.size();
    request[cursor] = 0x29;
    return request;
}

bool uploadPreparedImage(const PreparedImageUpload &prepared)
{
    if (prepared.ukey.empty()) return true;
    constexpr std::size_t chunkSize = 1024 * 1024;
    std::uint32_t sequence = 0;
    for (std::size_t offset = 0; offset < prepared.data.size();
         offset += chunkSize) {
        const auto started = std::chrono::steady_clock::now();
        const std::size_t length =
            std::min(chunkSize, prepared.data.size() - offset);
        const Bytes request = buildHighwayChunk(prepared, offset, length, ++sequence);
        const std::string path =
            "/cgi-bin/httpconn?htcmd=0x6FF0087&uin="
            + std::to_string(prepared.uin);
        const Bytes response = httpPostInsecure(
            prepared.endpoint.host, prepared.endpoint.port, path, request,
            nullptr);
        if (std::getenv("QQ_IMAGE_SEND_DEBUG")) {
            std::fprintf(stderr, "image chunk bytes=%zu elapsed_ms=%lld response_bytes=%zu\n",
                length,
                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count()),
                response.size());
        }
        if (response.size() < 10 || response.front() != 0x28
            || response.back() != 0x29) {
            return false;
        }
        const std::size_t headLength =
            (static_cast<std::size_t>(response[1]) << 24)
            | (static_cast<std::size_t>(response[2]) << 16)
            | (static_cast<std::size_t>(response[3]) << 8) | response[4];
        if (headLength == 0 || headLength + 10 > response.size()) return false;
        const Bytes responseHead(response.begin() + 9,
                                 response.begin() + 9 + headLength);
        const auto errorCode = readProtoUIntAt(responseHead, std::array{3});
        const auto segmentCode = readProtoUIntAt(responseHead, std::array{2, 5});
        if ((errorCode && *errorCode != 0) || (segmentCode && *segmentCode != 0)) {
            return false;
        }
    }
    return true;
}

BatchUploadData uploadPreparedBatch(std::vector<PreparedImageUpload> &prepared)
{
    BatchUploadData data;
    data.messageInfos.resize(prepared.size());
    data.compats.resize(prepared.size());
    std::atomic<std::size_t> next{0};
    const auto upload = [&] {
        for (;;) {
            const auto index = next.fetch_add(1);
            if (index >= prepared.size()) return;
            auto &image = prepared[index];
            if (!uploadPreparedImage(image)) {
                throw std::runtime_error("QQ image highway upload failed");
            }
            data.messageInfos[index] = std::move(image.uploaded.messageInfo);
            data.compats[index] = std::move(image.uploaded.compat);
        }
    };
    std::vector<std::future<void>> workers;
    const auto count = std::min<std::size_t>(3, prepared.size());
    for (std::size_t index = 0; index < count; ++index) {
        workers.push_back(std::async(std::launch::async, upload));
    }
    for (auto &worker : workers) worker.get();
    return data;
}

UploadedImage uploadImage(Session &session, std::uint64_t peerUin,
                          const std::string &peerUid, const Bytes &image,
                          int type, std::uint32_t width, std::uint32_t height,
                          std::uint32_t pictureFormat)
{
    std::optional<HighwayEndpoint> endpoint;
    PreparedImageUpload prepared = prepareImageUpload(
        session, peerUin, peerUid, image, type, width, height, pictureFormat, endpoint);
    if (!uploadPreparedImage(prepared)) {
        throw std::runtime_error("QQ image highway upload failed");
    }
    return std::move(prepared.uploaded);
}

Bytes buildSendImagePayload(std::uint64_t peerUin, const std::string &peerUid,
                            const UploadedImage &image,
                            std::uint64_t clientSequence,
                            std::uint32_t random, bool group)
{
    BinaryWriter richText;
    if (!image.compat.empty()) {
        BinaryWriter compat;
        writeProtoMessage(compat, group ? 8 : 4, image.compat);
        writeProtoMessage(richText, 2, compat.data());
    }
    BinaryWriter common;
    writeProtoUInt(common, 1, 48);
    writeProtoMessage(common, 2, image.messageInfo);
    writeProtoUInt(common, 3, group ? 20 : 10);
    BinaryWriter element;
    writeProtoMessage(element, 53, common.data());
    writeProtoMessage(richText, 2, element.data());
    BinaryWriter body;
    writeProtoMessage(body, 1, richText.data());

    BinaryWriter routing;
    if (group) {
        BinaryWriter groupRoute;
        writeProtoUInt(groupRoute, 1, peerUin);
        writeProtoMessage(routing, 2, groupRoute.data());
    } else {
        BinaryWriter c2c;
        writeProtoUInt(c2c, 1, peerUin);
        writeProtoString(c2c, 2, peerUid);
        writeProtoMessage(routing, 1, c2c.data());
    }
    BinaryWriter content;
    writeProtoUInt(content, 1, 1);
    writeProtoUInt(content, 2, 0);
    writeProtoUInt(content, 3, 0);
    writeProtoUInt(content, 4, 0);
    BinaryWriter request;
    writeProtoMessage(request, 1, routing.data());
    writeProtoMessage(request, 2, content.data());
    writeProtoMessage(request, 3, body.data());
    writeProtoUInt(request, 4, clientSequence);
    writeProtoUInt(request, 5, random);
    return request.take();
}

Bytes buildSendBatchPayload(std::uint64_t peerUin, const std::string &peerUid,
                            const std::string &text,
                            const std::vector<UploadedImage> &images,
                            std::uint64_t clientSequence,
                            std::uint32_t random, bool group,
                            const std::optional<ReplyQuote> &reply = std::nullopt,
                            const std::vector<MentionTarget> &mentions = {})
{
    BinaryWriter richText;
    appendReplyElement(richText, reply);
    appendTextWithMentions(richText, text, mentions);
    for (const auto &image : images) {
        if (!image.compat.empty()) {
            BinaryWriter compat;
            writeProtoMessage(compat, group ? 8 : 4, image.compat);
            writeProtoMessage(richText, 2, compat.data());
        }
        BinaryWriter common;
        writeProtoUInt(common, 1, 48);
        writeProtoMessage(common, 2, image.messageInfo);
        writeProtoUInt(common, 3, group ? 20 : 10);
        BinaryWriter element;
        writeProtoMessage(element, 53, common.data());
        writeProtoMessage(richText, 2, element.data());
    }
    BinaryWriter body;
    writeProtoMessage(body, 1, richText.data());
    BinaryWriter routing;
    if (group) {
        BinaryWriter groupRoute;
        writeProtoUInt(groupRoute, 1, peerUin);
        writeProtoMessage(routing, 2, groupRoute.data());
    } else {
        BinaryWriter c2c;
        writeProtoUInt(c2c, 1, peerUin);
        writeProtoString(c2c, 2, peerUid);
        writeProtoMessage(routing, 1, c2c.data());
    }
    BinaryWriter content;
    writeProtoUInt(content, 1, 1);
    writeProtoUInt(content, 2, 0);
    writeProtoUInt(content, 3, 0);
    writeProtoUInt(content, 4, 0);
    BinaryWriter request;
    writeProtoMessage(request, 1, routing.data());
    writeProtoMessage(request, 2, content.data());
    writeProtoMessage(request, 3, body.data());
    writeProtoUInt(request, 4, clientSequence);
    writeProtoUInt(request, 5, random);
    return request.take();
}

std::uint64_t sendImagePayload(Session &session, std::uint64_t peerUin,
                               const std::string &peerUid,
                               const Bytes &image, bool group,
                               std::uint32_t width, std::uint32_t height,
                               std::uint32_t pictureFormat)
{
    if (peerUin == 0 || image.empty() || width == 0 || height == 0
        || (!group && peerUid.empty())) {
        throw std::invalid_argument("invalid QQ image message");
    }
    const UploadedImage uploaded = uploadImage(
        session, peerUin, peerUid, image, group ? 82 : 166,
        width, height, pictureFormat);
    const Bytes randomBytes = crypto::randomBytes(4);
    const std::uint32_t random =
        (static_cast<std::uint32_t>(randomBytes[0]) << 24)
        | (static_cast<std::uint32_t>(randomBytes[1]) << 16)
        | (static_cast<std::uint32_t>(randomBytes[2]) << 8) | randomBytes[3];
    const std::uint64_t clientSequence =
        (static_cast<std::uint64_t>(unixTime()) << 20) | (random & 0xfffff);
    const Bytes payload = buildSendImagePayload(
        peerUin, peerUid, uploaded, clientSequence, random, group);
    const Bytes response = session.requestService("MessageSvc.PbSendMsg", payload);
    std::int32_t result = 0;
    std::string error;
    std::uint64_t sequence = clientSequence;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number == 1 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 2 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        } else if (field.number == 11 && field.wire == 0) {
            sequence = field.value;
        } else if (field.number == 14 && field.wire == 0 && field.value != 0) {
            sequence = field.value;
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ image send failed: "
                                           + std::to_string(result)
                                     : error);
    }
    return sequence;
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

void applyTickets(SessionState &state,
                  const std::map<std::uint16_t, Bytes> &tickets)
{
    std::string uid = state.uid;
    if (const auto info = tickets.find(0x543); info != tickets.end()) {
        const std::string account = parseProtoString(info->second, 9);
        const std::string user = parseProtoString(ascii(account), 11);
        const std::string value = parseProtoString(ascii(user), 1);
        if (!value.empty()) uid = value;
    }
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
    state.uid = std::move(uid);
}

} // namespace

Bytes buildSendTextRequest(std::uint64_t peerUin, const std::string &peerUid,
                           const std::string &text, std::uint64_t clientSequence,
                           std::uint32_t random, bool group,
                           const std::optional<ReplyQuote> &reply,
                           const std::vector<MentionTarget> &mentions,
                           const std::vector<FaceSpan> &faces)
{
    return buildSendTextPayload(peerUin, peerUid, text, clientSequence, random,
                                group, reply, mentions, faces);
}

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
    state_.deviceName = localDeviceName();
    state_.connectionSequence = unixTime();
}

bool Session::connect(const std::string &host, std::uint16_t port, int timeoutMs)
{
    if (kicked_) return false;
    pendingServices_.clear();
    const bool connected = socket_.connect(host, port, timeoutMs);
    if (connected) state_.connectionSequence = unixTime();
    return connected;
}

void Session::close()
{
    socket_.close();
}

bool Session::isOpen() const
{
    return !kicked_ && socket_.isOpen();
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
        close();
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
        buildServiceRequest(appInfo_, state_, "wtlogin.trans_emp",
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
    const Bytes frame = buildServiceRequest(appInfo_, state_,
                                    "wtlogin.trans_emp", payload, sequence_);
    if (!socket_.writeAll(frame)) throw std::runtime_error("failed to send QR request");

    const Bytes response = receiveServiceFrame();
    const Bytes wtPacket = parseServiceFrame(response);
    std::uint16_t wtCommand = 0;
    const Bytes plain = parseWtPacket(wtPacket, state_, wtCommand);
    const Bytes code2d = parseCode2dResponse(plain, 0x31, state_);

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
    const Bytes frame = buildServiceRequest(appInfo_, state_,
                                    "wtlogin.trans_emp", payload, sequence_);
    if (!socket_.writeAll(frame)) throw std::runtime_error("failed to poll QR state");
    const Bytes response = receiveServiceFrame();
    const Bytes wtPacket = parseServiceFrame(response);
    std::uint16_t wtCommand = 0;
    const Bytes plain = parseWtPacket(wtPacket, state_, wtCommand);
    const Bytes code2d = parseCode2dResponse(plain, 0x12, state_);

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
        const auto tlvs = parseTlvMap(reader.readBytes(reader.remaining()));
        if (const auto it = tlvs.find(0x1e); it != tlvs.end()) result.tgtgtKey = it->second;
        if (const auto it = tlvs.find(0x19); it != tlvs.end()) result.noPicSig = it->second;
        if (const auto it = tlvs.find(0x18); it != tlvs.end()) result.tempPassword = it->second;
    }
    return result;
}

LoginResult Session::finishLogin(const PollResult &pollResult)
{
    SessionState candidate = state_;
    candidate.uin = pollResult.uin;
    candidate.tgtgtKey = pollResult.tgtgtKey;
    candidate.a1 = pollResult.tempPassword;
    const Bytes wtPacket = buildLoginRequest(appInfo_, candidate, pollResult);
    sequence_ += 1;
    const Bytes frame = buildServiceRequest(appInfo_, candidate,
                                    "wtlogin.login", wtPacket, sequence_);
    if (!socket_.writeAll(frame)) throw std::runtime_error("failed to send login request");
    const Bytes response = receiveServiceFrame();
    const Bytes responsePacket = parseServiceFrame(response);
    std::uint16_t command = 0;
    const Bytes plain = parseWtPacket(responsePacket, candidate, command);
    if (command != 0x0810) throw std::runtime_error("login response command mismatch");
    LoginResult result = parseLoginResponse(plain, candidate);
    if (result.success) state_ = std::move(candidate);
    return result;
}

void Session::queuePush(const std::string &command, const Bytes &payload)
{
    if (command == "trpc.msg.olpush.OlPushService.MsgPush"
        || command ==
               "trpc.msg.register_proxy.RegisterProxy.InfoSyncPush") {
        pendingServices_.emplace_back(command, payload);
    }
}

Bytes buildFavoriteFacesRequest(std::uint64_t uin, const AppInfo &app)
{
    if (!uin) throw std::invalid_argument("missing favorite account");
    BinaryWriter platform, request;
    writeProtoUInt(platform, 1, 1);
    writeProtoString(platform, 2, app.os);
    writeProtoString(platform, 3, app.currentVersion);
    writeProtoMessage(request, 1, platform.data());
    writeProtoUInt(request, 2, uin);
    writeProtoUInt(request, 3, 1);
    writeProtoUInt(request, 6, 1);
    return request.take();
}

std::vector<std::string> parseFavoriteFaces(const Bytes &data, std::uint64_t uin)
{
    if (!uin || data.empty() || data.size() > 4 * 1024 * 1024)
        throw std::runtime_error("invalid favorite response");
    const auto code = readProtoUIntAt(data, std::array{1}).value_or(0);
    if (code || readProtoUIntAt(data, std::array{3}).value_or(1) != 1)
        throw std::runtime_error("favorite request rejected");
    const auto infos = readProtoMessages(data, 4);
    if (infos.size() != 1) throw std::runtime_error("favorite list missing");
    const auto &info = infos.front();
    auto bid = readProtoStringAt(info, std::array{3});
    if (bid.empty()) bid = "qq_expression";
    const auto files = readProtoMessages(info, 1);
    if (files.empty()) return {};
    if (files.size() > 10000 || bid.size() > 128 || bid == "." || bid == "..")
        throw std::runtime_error("invalid favorite list");
    // Treat server fields as path components, never as URLs or local paths.
    const auto prefix = "https://p.qpic.cn/" + percentEncodeFileName(bid) + "/" + std::to_string(uin) + "/";
    std::unordered_set<std::string> removed, seen;
    for (const auto &value : readProtoMessages(info, 2)) removed.emplace(value.begin(), value.end());
    std::vector<std::string> urls;
    // Faceroam lists oldest first. Deduplicate from the end so a re-added
    // sticker keeps its latest position, without changing server-side order.
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
        const std::string file(it->begin(), it->end());
        if (file.empty() || file.size() > 512 || file == "." || file == "..")
            throw std::runtime_error("invalid favorite identifier");
        if (!removed.contains(file) && seen.insert(file).second)
            urls.push_back(prefix + percentEncodeFileName(file) + "/0");
    }
    return urls;
}

std::vector<std::string> Session::fetchFavoriteFaces()
{
    const auto response = requestService("Faceroam.OpReq", buildFavoriteFacesRequest(state_.uin, appInfo_));
    return parseFavoriteFaces(response, state_.uin);
}

int Session::heartbeatSeconds()
{
    BinaryWriter request;
    writeProtoUInt(request, 1, 1);
    writeProtoMessage(request, 2, {});
    const auto response = requestService(
        "trpc.qq_new_tech.status_svc.StatusService.SsoHeartBeat", request.data());
    const auto seconds = readProtoUIntAt(response, std::array{3}).value_or(0);
    return seconds >= 10 && seconds <= 300 ? static_cast<int>(seconds) : 60;
}

bool Session::registerOnline(std::string &message)
{
    if (!isOpen()) {
        throw std::runtime_error("QQ transport is not connected");
    }
    sequence_ += 1;
    const Bytes request =
        buildInfoSyncRequest(appInfo_, state_);
    const Bytes frame = buildD2ServiceRequest(
        appInfo_, state_, "trpc.msg.register_proxy.RegisterProxy.SsoInfoSync",
        request, sequence_);
    if (!socket_.writeAll(frame)) {
        throw std::runtime_error("failed to register QQ online session");
    }
    constexpr std::string_view target =
        "trpc.msg.register_proxy.RegisterProxy.SsoInfoSync";
    ServiceMessage response;
    bool matched = false;
    for (int attempt = 0; attempt < 32; ++attempt) {
        response = parseD2ServiceFrame(receiveServiceFrame(), state_, kicked_);
        if (response.command == target) {
            matched = true;
            break;
        }
        queuePush(response.command, response.payload);
        if (response.sequence == static_cast<std::uint32_t>(sequence_)) {
            matched = true;
            break;
        }
        if (std::getenv("QQ_PROTOCOL_DEBUG")) {
            std::fprintf(stderr, "online push %s seq=%u\n",
                         response.command.c_str(), response.sequence);
            debugDump("online-push-payload", response.payload);
        }
    }
    if (!matched) throw std::runtime_error("QQ online response timed out");
    debugDump("online-response", response.payload);
    const Bytes registerResponse = ascii(parseProtoString(response.payload, 7));
    message = parseProtoString(registerResponse, 2);
    return message.starts_with("register success") || message == "success";
}

std::vector<ChatContact> Session::fetchChatContacts()
{
    if (!isOpen()) {
        throw std::runtime_error("QQ transport is not connected");
    }
    std::vector<ChatContact> contacts;
    Bytes cookie;
    for (int page = 0; page < 10; ++page) {
        sequence_ += 1;
        const Bytes frame = buildD2ServiceRequest(
            appInfo_, state_, "OidbSvcTrpcTcp.0xfd4_1",
            buildFriendListRequest(cookie), sequence_);
        if (!socket_.writeAll(frame)) {
            throw std::runtime_error("failed to request QQ chat contacts");
        }
        ServiceMessage response;
        constexpr std::string_view target = "OidbSvcTrpcTcp.0xfd4_1";
        bool matched = false;
        for (int attempt = 0; attempt < 32; ++attempt) {
            response = parseD2ServiceFrame(receiveServiceFrame(), state_, kicked_);
            if (response.command == target) {
                matched = true;
                break;
            }
            queuePush(response.command, response.payload);
            if (response.sequence == static_cast<std::uint32_t>(sequence_)) {
                matched = true;
                break;
            }
            if (std::getenv("QQ_PROTOCOL_DEBUG")) {
                std::fprintf(stderr, "skip service push %s seq=%u\n",
                             response.command.c_str(), response.sequence);
                debugDump("push-payload", response.payload);
            }
        }
        if (!matched) throw std::runtime_error("QQ contact response timed out");
        FriendListPage parsed = parseFriendListPayload(response.payload);
        contacts.insert(contacts.end(),
                        std::make_move_iterator(parsed.contacts.begin()),
                        std::make_move_iterator(parsed.contacts.end()));
        if (parsed.cookie.empty()) break;
        cookie = std::move(parsed.cookie);
    }
    return contacts;
}

std::vector<ChatGroup> Session::fetchChatGroups()
{
    if (!isOpen()) {
        throw std::runtime_error("QQ transport is not connected");
    }
    sequence_ += 1;
    constexpr std::string_view target = "OidbSvcTrpcTcp.0xfe5_2";
    const Bytes frame = buildD2ServiceRequest(
        appInfo_, state_, std::string(target), buildGroupListRequest(),
        sequence_);
    if (!socket_.writeAll(frame)) {
        throw std::runtime_error("failed to request QQ group list");
    }
    ServiceMessage response;
    bool matched = false;
    for (int attempt = 0; attempt < 32; ++attempt) {
        response = parseD2ServiceFrame(receiveServiceFrame(), state_, kicked_);
        if (response.command == target) {
            matched = true;
            break;
        }
        queuePush(response.command, response.payload);
        if (response.sequence == static_cast<std::uint32_t>(sequence_)) {
            matched = true;
            break;
        }
    }
    if (!matched) throw std::runtime_error("QQ group response timed out");
    return parseGroupListPayload(response.payload);
}

GroupStatus Session::parseGroupStatus(const Bytes &response, std::uint64_t group)
{
    if (readProtoUIntAt(response, std::array{3}).value_or(0) != 0) {
        throw std::runtime_error("group status request rejected");
    }
    for (const auto &body : readProtoMessages(response, 4)) {
        for (const auto &item : readProtoMessages(body, 1)) {
            if (readProtoUIntAt(item, std::array{1}) != group
                || readProtoUIntAt(item, std::array{2}).value_or(0) != 0) continue;
            for (const auto &info : readProtoMessages(item, 3)) {
                GroupStatus status;
                status.members = readProtoUIntAt(info, std::array{6}).value_or(0);
                status.owner = readProtoUIntAt(info, std::array{1}).value_or(0);
                const auto mute = readProtoUIntAt(info, std::array{45});
                if (!mute && !status.members && !status.owner) continue;
                status.allMuted = mute.value_or(0) != 0;
                return status;
            }
        }
    }
    throw std::runtime_error("missing group status");
}

std::string Session::fetchNickname(std::uint64_t uin)
{
    if (!uin) return {};
    BinaryWriter key, request;
    writeProtoUInt(key, 1, 20002); // nickname only
    writeProtoUInt(request, 1, uin);
    writeProtoMessage(request, 3, key.data());
    const auto response = requestService("OidbSvcTrpcTcp.0xfe1_2",
        buildOidbEnvelope(0xfe1, 2, request.data(), true));
    if (readProtoUIntAt(response, std::array{3}).value_or(0)) return {};
    for (const auto &body : readProtoMessages(response, 4)) {
        for (const auto &profile : readProtoMessages(body, 1)) {
            if (readProtoUIntAt(profile, std::array{3}).value_or(uin) != uin) continue;
            for (const auto &properties : readProtoMessages(profile, 2)) {
                for (const auto &entry : readProtoMessages(properties, 2)) {
                    if (readProtoUIntAt(entry, std::array{1}) != 20002) continue;
                    auto name = readProtoStringAt(entry, std::array{2});
                    if (name.empty() || name.size() > 512) continue;
                    int rank = 0;
                    return cleanChatName(std::move(name), uin, rank);
                }
            }
        }
    }
    return {};
}

GroupStatus Session::fetchGroupStatus(std::uint64_t group)
{
    BinaryWriter flags, item, body;
    for (int field : {1, 6, 45}) writeProtoUInt(flags, field, 1);
    writeProtoUInt(item, 1, group);
    writeProtoMessage(item, 2, flags.data());
    writeProtoUInt(body, 1, appInfo_.appId);
    writeProtoMessage(body, 2, item.data());
    return parseGroupStatus(requestService("OidbSvcTrpcTcp.0x88d_0",
                            buildOidbEnvelope(0x88d, 0, body.data())), group);
}

std::vector<GroupMemberRole> Session::fetchGroupMemberPage(
    std::uint64_t groupUin, Bytes &cookie)
{
    if (groupUin == 0) return {};
    std::vector<GroupMemberRole> result;
    BinaryWriter body;
    for (const int field : {10, 11, 17, 107}) {
        writeProtoUInt(body, field, 1);
    }
    BinaryWriter request;
    writeProtoUInt(request, 1, groupUin);
    writeProtoUInt(request, 2, 5);
    writeProtoUInt(request, 3, 2);
    writeProtoMessage(request, 4, body.data());
    if (!cookie.empty()) writeProtoMessage(request, 15, cookie);
    const Bytes response = requestService(
        "OidbSvcTrpcTcp.0xfe7_3",
        buildOidbEnvelope(0xfe7, 3, request.take()));
    std::int32_t code = 0;
    std::string error;
    Bytes responseBody;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number == 3 && field.wire == 0) {
            code = static_cast<std::int32_t>(field.value);
        } else if (field.number == 4 && field.wire == 2) {
            responseBody = field.data;
        } else if (field.number == 5 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        }
    }
    if (code != 0) {
        throw std::runtime_error(error.empty()
            ? "QQ group member request failed: " + std::to_string(code)
            : error);
    }
    if (responseBody.empty()
        || readProtoUIntAt(responseBody, std::array{1}).value_or(groupUin) != groupUin)
        throw std::runtime_error("unexpected QQ group member response");
    Bytes nextCookie;
    for (const auto &field : parseProtoFields(responseBody)) {
        if (field.number == 2 && field.wire == 2) {
            GroupMemberRole member;
            std::string card;
            for (const auto &entry : parseProtoFields(field.data)) {
                if (entry.number == 1 && entry.wire == 2) {
                    for (const auto &id : parseProtoFields(entry.data)) {
                        if (id.number == 2 && id.wire == 2) {
                            member.uid.assign(
                                id.data.begin(), id.data.end());
                        } else if (id.number == 4 && id.wire == 0) {
                            member.uin = id.value;
                        }
                    }
                } else if (entry.number == 10 && entry.wire == 2) {
                    member.name.assign(
                        entry.data.begin(), entry.data.end());
                } else if (entry.number == 11 && entry.wire == 2) {
                    card = readProtoStringAt(entry.data, std::array{2});
                } else if (entry.number == 17 && entry.wire == 2) {
                    member.title.assign(entry.data.begin(), entry.data.end());
                } else if (entry.number == 107 && entry.wire == 0) {
                    member.permission = static_cast<int>(entry.value);
                }
            }
            if (!card.empty()) member.name = std::move(card);
            if (member.uin != 0) result.push_back(std::move(member));
        } else if (field.number == 15 && field.wire == 2) {
            nextCookie = field.data;
        }
    }
    if (!nextCookie.empty() && nextCookie == cookie)
        throw std::runtime_error("repeated QQ group member cursor");
    cookie = std::move(nextCookie);
    return result;
}

Bytes Session::requestService(const std::string &command,
                              const Bytes &payload)
{
    if (!isOpen()) {
        throw std::runtime_error("QQ transport is not connected");
    }
    sequence_ += 1;
    const Bytes frame =
        buildD2ServiceRequest(appInfo_, state_, command, payload, sequence_);
    if (!socket_.writeAll(frame)) {
        throw std::runtime_error("failed to send QQ service request");
    }
    for (int attempt = 0; attempt < 32; ++attempt) {
        ServiceMessage response =
            parseD2ServiceFrame(receiveServiceFrame(), state_, kicked_);
        if (response.sequence == static_cast<std::uint32_t>(sequence_)
            || response.command == command) {
            return response.payload;
        }
        queuePush(response.command, response.payload);
    }
    throw std::runtime_error("QQ service response timed out");
}

std::uint64_t Session::sendTextMessage(std::uint64_t peerUin,
                                       const std::string &peerUid,
                                       const std::string &text,
                                       const std::optional<ReplyQuote> &reply,
                                       const std::vector<MentionTarget> &mentions,
                                       const std::vector<FaceSpan> &faces)
{
    if (peerUin == 0 || peerUid.empty() || text.empty()) {
        throw std::invalid_argument("invalid QQ text message");
    }
    const Bytes randomBytes = crypto::randomBytes(4);
    const std::uint32_t random =
        (static_cast<std::uint32_t>(randomBytes[0]) << 24)
        | (static_cast<std::uint32_t>(randomBytes[1]) << 16)
        | (static_cast<std::uint32_t>(randomBytes[2]) << 8) | randomBytes[3];
    const std::uint64_t clientSequence =
        (static_cast<std::uint64_t>(unixTime()) << 20) | (random & 0xfffff);
    const Bytes payload =
        buildSendTextPayload(peerUin, peerUid, text, clientSequence, random,
                             false, reply, mentions, faces);
    const Bytes response =
        requestService("MessageSvc.PbSendMsg", payload);
    const auto fields = parseProtoFields(response);
    std::int32_t result = 0;
    std::string error;
    std::uint64_t sequence = clientSequence;
    for (const auto &field : fields) {
        if (field.number == 1 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 2 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        } else if (field.number == 11 && field.wire == 0) {
            sequence = field.value;
        } else if (field.number == 14 && field.wire == 0 && field.value != 0) {
            sequence = field.value;
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ message send failed: "
                                           + std::to_string(result)
                                     : error);
    }
    return sequence;
}

std::uint64_t Session::sendGroupTextMessage(std::uint64_t groupUin,
                                            const std::string &text,
                                            const std::optional<ReplyQuote> &reply,
                                            const std::vector<MentionTarget> &mentions,
                                            const std::vector<FaceSpan> &faces)
{
    if (groupUin == 0 || text.empty()) {
        throw std::invalid_argument("invalid QQ group text message");
    }
    const Bytes randomBytes = crypto::randomBytes(4);
    const std::uint32_t random =
        (static_cast<std::uint32_t>(randomBytes[0]) << 24)
        | (static_cast<std::uint32_t>(randomBytes[1]) << 16)
        | (static_cast<std::uint32_t>(randomBytes[2]) << 8) | randomBytes[3];
    const std::uint64_t clientSequence =
        (static_cast<std::uint64_t>(unixTime()) << 20) | (random & 0xfffff);
    const Bytes payload =
        buildSendTextPayload(groupUin, "", text, clientSequence, random, true,
                             reply, mentions, faces);
    const Bytes response = requestService("MessageSvc.PbSendMsg", payload);
    const auto fields = parseProtoFields(response);
    std::int32_t result = 0;
    std::string error;
    std::uint64_t sequence = clientSequence;
    for (const auto &field : fields) {
        if (field.number == 1 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 2 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        } else if (field.number == 11 && field.wire == 0) {
            sequence = field.value;
        } else if (field.number == 14 && field.wire == 0 && field.value != 0) {
            sequence = field.value;
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ group message send failed: "
                                           + std::to_string(result)
                                     : error);
    }
    return sequence;
}

void Session::recallMessage(std::uint64_t chatUin, const std::string &peerUid,
                            int type, std::uint64_t sequence,
                            std::uint32_t random, std::int64_t time,
                            std::uint64_t clientSequence)
{
    if (chatUin == 0 || sequence == 0) {
        throw std::invalid_argument("invalid QQ recall target");
    }
    BinaryWriter request;
    writeProtoUInt(request, 1, 1);
    if (type == 82) {
        writeProtoUInt(request, 2, chatUin);
        BinaryWriter detail;
        writeProtoUInt(detail, 1, sequence);
        writeProtoUInt(detail, 2, random);
        writeProtoUInt(detail, 3, 0);
        writeProtoMessage(request, 3, detail.data());
        BinaryWriter settings;
        writeProtoUInt(settings, 1, 0);
        writeProtoMessage(request, 4, settings.data());
        requestService("trpc.msg.msg_svc.MsgService.SsoGroupRecallMsg",
                       request.take());
        return;
    }
    if (peerUid.empty()) {
        throw std::invalid_argument("QQ direct recall target UID is missing");
    }
    writeProtoString(request, 3, peerUid);
    BinaryWriter info;
    writeProtoUInt(info, 1, sequence);
    writeProtoUInt(info, 2, random);
    writeProtoUInt(info, 3, (0x01000000ULL << 32) | random);
    writeProtoUInt(info, 4, static_cast<std::uint32_t>(
        time > 0 ? time : unixTime()));
    writeProtoUInt(info, 5, 0);
    writeProtoUInt(info, 6, clientSequence);
    writeProtoMessage(request, 4, info.data());
    BinaryWriter settings;
    writeProtoUInt(settings, 1, 0);
    writeProtoUInt(settings, 2, 0);
    writeProtoMessage(request, 5, settings.data());
    requestService("trpc.msg.msg_svc.MsgService.SsoC2CRecallMsg",
                   request.take());
}

std::uint64_t Session::sendImageMessage(std::uint64_t peerUin,
                                        const std::string &peerUid,
                                        const std::vector<std::uint8_t> &image,
                                        std::uint32_t width,
                                        std::uint32_t height,
                                        std::uint32_t pictureFormat)
{
    return sendImagePayload(*this, peerUin, peerUid, image, false,
                            width, height, pictureFormat);
}

std::uint64_t Session::sendGroupImageMessage(
    std::uint64_t groupUin, const std::vector<std::uint8_t> &image,
    std::uint32_t width, std::uint32_t height,
    std::uint32_t pictureFormat)
{
    return sendImagePayload(*this, groupUin, "", image, true,
                            width, height, pictureFormat);
}

std::uint64_t Session::sendBatchMessage(
    std::uint64_t peerUin, const std::string &peerUid,
    const std::string &text, const std::vector<ImageAttachment> &images,
    int type, const std::vector<MentionTarget> &mentions)
{
    const bool group = type == 82;
    if (peerUin == 0 || images.empty() || (!group && peerUid.empty())) {
        throw std::invalid_argument("invalid QQ batch message");
    }
    std::vector<UploadedImage> uploaded;
    uploaded.reserve(images.size());
    for (const auto &image : images) {
        uploaded.push_back(uploadImage(
            *this, peerUin, peerUid, image.bytes, type,
            image.width, image.height, image.pictureFormat));
    }
    const Bytes randomBytes = crypto::randomBytes(4);
    const std::uint32_t random =
        (static_cast<std::uint32_t>(randomBytes[0]) << 24)
        | (static_cast<std::uint32_t>(randomBytes[1]) << 16)
        | (static_cast<std::uint32_t>(randomBytes[2]) << 8) | randomBytes[3];
    const std::uint64_t clientSequence =
        (static_cast<std::uint64_t>(unixTime()) << 20) | (random & 0xfffff);
    const Bytes payload = buildSendBatchPayload(
        peerUin, peerUid, text, uploaded, clientSequence, random, group,
        std::nullopt, mentions);
    const Bytes response =
        requestService("MessageSvc.PbSendMsg", payload);
    std::int32_t result = 0;
    std::string error;
    std::uint64_t sequence = clientSequence;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number == 1 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 2 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        } else if (field.number == 11 && field.wire == 0) {
            sequence = field.value;
        } else if (field.number == 14 && field.wire == 0 && field.value != 0) {
            sequence = field.value;
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ batch send failed: "
                                           + std::to_string(result)
                                     : error);
    }
    return sequence;
}

std::future<BatchUploadData> Session::beginBatchImageUpload(
    std::uint64_t peerUin, const std::string &peerUid,
    std::vector<ImageAttachment> images, int type, std::function<void()> onComplete)
{
    std::vector<PreparedImageUpload> prepared;
    prepared.reserve(images.size());
    std::optional<HighwayEndpoint> endpoint;
    for (auto &image : images) {
        const auto started = std::chrono::steady_clock::now();
        const auto bytes = image.bytes.size();
        prepared.push_back(prepareImageUpload(
            *this, peerUin, peerUid, std::move(image.bytes), type,
            image.width, image.height, image.pictureFormat, endpoint));
        if (std::getenv("QQ_IMAGE_SEND_DEBUG")) {
            std::fprintf(stderr, "image prepare bytes=%zu instant=%d elapsed_ms=%lld\n",
                bytes, prepared.back().ukey.empty(),
                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count()));
        }
    }
    return std::async(
        std::launch::async,
        [prepared = std::move(prepared), onComplete = std::move(onComplete)]() mutable {
            struct Notify
            {
                std::function<void()> &callback;
                ~Notify() { if (callback) callback(); }
            } notify{onComplete};
            return uploadPreparedBatch(prepared);
        });
}

ImageReceipt Session::sendPreparedBatchMessage(
    std::uint32_t random,
    std::uint64_t peerUin, const std::string &peerUid,
    const std::string &text, const BatchUploadData &uploaded, int type,
    const std::optional<ReplyQuote> &reply,
    const std::vector<MentionTarget> &mentions)
{
    const bool group = type == 82;
    if (peerUin == 0 || uploaded.messageInfos.empty()
        || (!group && peerUid.empty())) {
        throw std::invalid_argument("invalid QQ prepared batch message");
    }
    std::vector<UploadedImage> images;
    images.reserve(uploaded.messageInfos.size());
    for (std::size_t index = 0; index < uploaded.messageInfos.size(); ++index) {
        images.push_back({
            uploaded.messageInfos[index],
            index < uploaded.compats.size()
                ? uploaded.compats[index] : Bytes{},
        });
    }
    const std::uint64_t clientSequence =
        (static_cast<std::uint64_t>(unixTime()) << 20) | (random & 0xfffff);
    const Bytes payload = buildSendBatchPayload(
        peerUin, peerUid, text, images, clientSequence, random, group, reply,
        mentions);
    const Bytes response =
        requestService("MessageSvc.PbSendMsg", payload);
    std::int32_t result = 0;
    std::string error;
    std::uint64_t seq11 = 0, seq14 = 0;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number == 1 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 2 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        } else if (field.number == 11 && field.wire == 0) {
            seq11 = field.value;
        } else if (field.number == 14 && field.wire == 0 && field.value != 0) {
            seq14 = field.value;
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ prepared batch send failed: "
                                           + std::to_string(result)
                                     : error);
    }
    return {seq14 ? seq14 : (seq11 ? seq11 : clientSequence), seq14 ? seq11 : 0};
}

Bytes buildDirectHistoryRequest(const std::string &peerUid, HistoryCursor cursor,
                                std::uint32_t count)
{
    if (peerUid.empty() || cursor.position == 0 || count == 0) {
        throw std::invalid_argument("invalid QQ direct message history request");
    }
    BinaryWriter request;
    writeProtoString(request, 1, peerUid);
    writeProtoUInt(request, 2, cursor.position);
    writeProtoUInt(request, 3, cursor.random);
    writeProtoUInt(request, 4, std::min<std::uint32_t>(count, 30));
    writeProtoUInt(request, 5, 1);
    return request.take();
}

HistoryPage parseDirectHistoryResponse(const Bytes &response, std::uint64_t selfUin,
                                       HistoryCursor cursor, std::uint64_t peerUin)
{
    const auto fields = parseProtoFields(response);
    std::int32_t result = 0;
    std::string error;
    HistoryPage page;
    bool hasRecords = false;
    for (const auto &field : fields) {
        if (field.number == 1 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 2 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        } else if (field.number == 5 && field.wire == 0) {
            page.next.position = field.value;
        } else if (field.number == 6 && field.wire == 0) {
            page.next.random = static_cast<std::uint32_t>(field.value);
        } else if (field.number == 7 && field.wire == 2) {
            hasRecords = true;
            BinaryWriter wrapper;
            writeProtoMessage(wrapper, 1, field.data);
            auto message = Session::parseMessagePush(wrapper.data(), selfUin);
            // Roaming history for a known peer can omit the receiver on an
            // outgoing record. Do not discard that record or reassign a
            // message that already identifies a different conversation.
            if (message.type == 166 && message.outgoing && message.chatUin == 0) {
                message.chatUin = peerUin;
            }
            if (std::getenv("QQ_HISTORY_DEBUG")) {
                std::fprintf(
                    stderr,
                    "direct-record chat=%llu type=%d kind=%d text=%s\n",
                    static_cast<unsigned long long>(message.chatUin),
                    message.type, static_cast<int>(message.mediaKind),
                    message.text.empty() ? "-" : message.text.c_str());
            }
            if (message.chatUin != 0) page.messages.push_back(std::move(message));
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ direct message history failed: "
                                           + std::to_string(result)
                                     : error);
    }
    if (!hasRecords || page.next.position == 0
        || page.next.position > cursor.position || page.next == cursor) page.next = {};
    std::stable_sort(page.messages.begin(), page.messages.end(),
                     [](const IncomingMessage &left,
                        const IncomingMessage &right) {
                         return left.time < right.time;
                     });
    return page;
}

HistoryPage Session::fetchDirectMessages(const std::string &peerUid,
                                         HistoryCursor cursor, std::uint32_t count,
                                         std::uint64_t peerUin)
{
    if (cursor.position == 0) cursor = {unixTime(), 0};
    const Bytes request = buildDirectHistoryRequest(peerUid, cursor, count);
    return parseDirectHistoryResponse(
        requestService("trpc.msg.register_proxy.RegisterProxy.SsoGetRoamMsg", request),
        state_.uin, cursor, peerUin);
}

std::string Session::recoverDirectVoiceUrl(std::uint64_t chatUin, const std::string &peerUid,
                                          const VoiceMessageKey &key)
{
    if (peerUid.empty() || chatUin == 0 || key.time <= 0
        || key.time >= std::numeric_limits<std::uint32_t>::max()) return {};
    const auto findUrl = [&](const auto &messages) -> std::string {
        for (auto message : messages) {
            if (message.type != 166 || message.chatUin != chatUin
                || message.mediaKind != MediaKind::Voice
                || !sameVoiceMessage(key, {message.fromUin, message.time, message.sequence,
                                           message.messageId, message.random,
                                           message.clientSequence})) continue;
            if (!message.mediaNode.empty()) {
                auto &target = message.outgoing ? message.toUid : message.fromUid;
                if (target.empty()) target = peerUid;
                try {
                    const auto url = refreshMediaUrl(message);
                    if (!url.empty()) return url;
                } catch (const std::exception &) {}
            }
            if (!message.mediaUrl.empty()) return message.mediaUrl;
        }
        return {};
    };
    try {
        const auto page = fetchDirectMessages(
            peerUid, {static_cast<std::uint64_t>(key.time) + 1, 0}, 12, chatUin);
        if (auto url = findUrl(page.messages); !url.empty()) return url;
    } catch (const std::exception &) {}
    // Field 5 is sender-local, not a valid SsoGetC2cMsg sequence.
    if (key.ntSequence == 0) return {};
    BinaryWriter request;
    writeProtoString(request, 2, peerUid);
    writeProtoUInt(request, 3, key.ntSequence);
    writeProtoUInt(request, 4, key.ntSequence);
    const auto response = requestService(
        "trpc.msg.register_proxy.RegisterProxy.SsoGetC2cMsg", request.take());
    return findUrl(parseDirectHistoryResponse(
        response, state_.uin, {static_cast<std::uint64_t>(key.time) + 1, 0}, chatUin).messages);
}

static std::uint64_t groupHistoryStart(std::uint64_t endSequence, std::uint32_t count)
{
    const auto pageSize = std::min<std::uint64_t>({count, endSequence, 30});
    return pageSize ? endSequence - pageSize + 1 : 0;
}

Bytes buildGroupHistoryRequest(
    std::uint64_t groupUin, std::uint64_t endSequence, std::uint32_t count)
{
    if (groupUin == 0 || endSequence == 0 || count == 0) return {};
    // Both endpoints are inclusive; keep each request to one 30-sequence page.
    const auto startSequence = groupHistoryStart(endSequence, count);
    BinaryWriter info;
    writeProtoUInt(info, 1, groupUin);
    writeProtoUInt(info, 2, startSequence);
    writeProtoUInt(info, 3, endSequence);
    BinaryWriter request;
    writeProtoMessage(request, 1, info.data());
    writeProtoUInt(request, 2, 1);
    return request.take();
}

HistoryPage parseGroupHistoryResponse(
    const Bytes &response, std::uint64_t selfUin,
    std::uint64_t endSequence, std::uint32_t count)
{
    std::optional<Bytes> body;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number == 3 && field.wire == 2) body = field.data;
    }
    if (!body) throw std::runtime_error("QQ group history response is missing");

    std::int32_t result = 0;
    std::string error;
    HistoryPage page;
    const auto requestedStart = groupHistoryStart(endSequence, count);
    std::uint64_t responseStart = 0;
    std::uint64_t responseEnd = 0;
    std::uint64_t firstSequence = 0;
    bool hasRecords = false;
    for (const auto &field : parseProtoFields(*body)) {
        if (field.number == 1 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 2 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        } else if (field.number == 4 && field.wire == 0) {
            responseStart = field.value;
        } else if (field.number == 5 && field.wire == 0) {
            responseEnd = field.value;
        } else if (field.number == 6 && field.wire == 2) {
            hasRecords = true;
            BinaryWriter wrapper;
            writeProtoMessage(wrapper, 1, field.data);
            auto message = Session::parseMessagePush(wrapper.data(), selfUin);
            if (message.sequence >= requestedStart && message.sequence <= endSequence
                && (firstSequence == 0 || message.sequence < firstSequence)) {
                firstSequence = message.sequence;
            }
            if (message.chatUin != 0) page.messages.push_back(std::move(message));
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ group message history failed: "
                                           + std::to_string(result)
                                     : error);
    }
    // The server may return fewer sequences than requested. Continue just
    // before the earliest actual record, including records hidden by the UI.
    // An empty but acknowledged sequence range can be a gap in history.
    const bool acknowledgedRange = responseStart == requestedStart
        && responseEnd == endSequence;
    if ((hasRecords || acknowledgedRange) && requestedStart != 0) {
        page.next.position = (firstSequence ? firstSequence : requestedStart) - 1;
    }
    std::stable_sort(page.messages.begin(), page.messages.end(),
                     [](const IncomingMessage &left,
                        const IncomingMessage &right) {
                         return left.time < right.time;
                     });
    return page;
}

HistoryPage Session::fetchGroupMessages(
    std::uint64_t groupUin, std::uint64_t endSequence, std::uint32_t count)
{
    const Bytes request = buildGroupHistoryRequest(groupUin, endSequence, count);
    if (request.empty()) return {};
    const Bytes response = requestService(
        "trpc.msg.register_proxy.RegisterProxy.SsoGetGroupMsg", request);
    return parseGroupHistoryResponse(response, state_.uin, endSequence, count);
}

IncomingMessage withForwardMediaContext(IncomingMessage message,
                                       std::uint64_t chatUin, int chatType,
                                       const std::string &peerUid)
{
    if (message.type == 208 || message.type == 528 || message.type == 529) {
        message.type = 166;
    }
    else if (message.type != 82 && message.type != 166) message.type = chatType;
    if (message.mediaKind == MediaKind::Image
        && message.mediaUrl.starts_with("https://multimedia.nt.qq.com.cn/")) {
        const auto appId = qq::http::queryValue(message.mediaUrl, "appid");
        if (appId == "1406") message.type = 166;
        else if (appId == "1407") message.type = 82;
    }
    if (message.chatUin == 0) message.chatUin = chatUin;
    if (message.type == 166 && !peerUid.empty()) {
        auto &targetUid = message.outgoing ? message.toUid : message.fromUid;
        if (targetUid.empty()) targetUid = peerUid;
    }
    return message;
}

std::string Session::refreshMediaUrl(const IncomingMessage &message)
{
    if (message.mediaNode.empty()) return {};
    const bool group = message.type == 82;
    const bool video = message.mediaKind == MediaKind::Video;
    const bool voice = message.mediaKind == MediaKind::Voice;
    const std::uint32_t command = voice
        ? (group ? 0x126e : 0x126d)
        : group
            ? (video ? 0x11ea : 0x11c4)
            : (video ? 0x11e9 : 0x11c5);
    const std::string service =
        "OidbSvcTrpcTcp.0x" + [&] {
            static constexpr char hex[] = "0123456789abcdef";
            std::string value;
            for (int shift = 12; shift >= 0; shift -= 4) {
                value.push_back(hex[(command >> shift) & 0xf]);
            }
            return value;
        }() + "_200";

    BinaryWriter common;
    writeProtoUInt(common, 1, 1);
    writeProtoUInt(common, 2, 200);

    BinaryWriter scene;
    writeProtoUInt(scene, 101, 2);
    writeProtoUInt(scene, 102, voice ? 3 : video ? 2 : 1);
    if (group) {
        BinaryWriter groupInfo;
        writeProtoUInt(groupInfo, 1, message.chatUin);
        writeProtoUInt(scene, 200, 2);
        writeProtoMessage(scene, 202, groupInfo.data());
    } else {
        const std::string targetUid =
            message.outgoing ? message.toUid : message.fromUid;
        if (targetUid.empty()) return {};
        BinaryWriter c2c;
        writeProtoUInt(c2c, 1, 2);
        writeProtoString(c2c, 2, targetUid);
        writeProtoUInt(scene, 200, 1);
        writeProtoMessage(scene, 201, c2c.data());
    }

    BinaryWriter client;
    writeProtoUInt(client, 1, 2);

    BinaryWriter requestHead;
    writeProtoMessage(requestHead, 1, common.data());
    writeProtoMessage(requestHead, 2, scene.data());
    writeProtoMessage(requestHead, 3, client.data());

    BinaryWriter download;
    writeProtoMessage(download, 1, message.mediaNode);
    writeProtoMessage(download, 2, {});

    BinaryWriter mediaRequest;
    writeProtoMessage(mediaRequest, 1, requestHead.data());
    writeProtoMessage(mediaRequest, 3, download.data());

    BinaryWriter oidb;
    writeProtoUInt(oidb, 1, command);
    writeProtoUInt(oidb, 2, 200);
    writeProtoUInt(oidb, 3, 0);
    writeProtoMessage(oidb, 4, mediaRequest.data());
    writeProtoString(oidb, 5, "");
    writeProtoUInt(oidb, 12, 0);
    const Bytes response = requestService(service, oidb.take());

    std::int32_t result = 0;
    std::string error;
    Bytes mediaResponse;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number == 3 && field.wire == 0) {
            result = static_cast<std::int32_t>(field.value);
        } else if (field.number == 4 && field.wire == 2) {
            mediaResponse = field.data;
        } else if (field.number == 5 && field.wire == 2) {
            error.assign(field.data.begin(), field.data.end());
        }
    }
    if (result != 0) {
        throw std::runtime_error(error.empty()
                                     ? "QQ media URL refresh failed: "
                                           + std::to_string(result)
                                     : error);
    }

    Bytes downloadResponse;
    for (const auto &field : parseProtoFields(mediaResponse)) {
        if (field.number == 1 && field.wire == 2) {
            for (const auto &head : parseProtoFields(field.data)) {
                if (head.number == 2 && head.wire == 0 && head.value != 0) {
                    throw std::runtime_error(
                        "QQ media URL refresh was rejected");
                } else if (head.number == 3 && head.wire == 2) {
                    error.assign(head.data.begin(), head.data.end());
                }
            }
        } else if (field.number == 3 && field.wire == 2) {
            downloadResponse = field.data;
        }
    }
    if (downloadResponse.empty()) return {};

    std::string rkey;
    std::string domain;
    std::string path;
    std::string thumbnailParameter;
    for (const auto &field : parseProtoFields(downloadResponse)) {
        if (field.number == 1 && field.wire == 2) {
            rkey.assign(field.data.begin(), field.data.end());
        } else if (field.number == 3 && field.wire == 2) {
            for (const auto &info : parseProtoFields(field.data)) {
                if (info.number == 1 && info.wire == 2) {
                    domain.assign(info.data.begin(), info.data.end());
                } else if (info.number == 2 && info.wire == 2) {
                    path.assign(info.data.begin(), info.data.end());
                } else if (info.number == 6 && info.wire == 2) {
                    for (const auto &ext :
                         parseProtoFields(info.data)) {
                        if (ext.number == 3 && ext.wire == 2) {
                            thumbnailParameter.assign(
                                ext.data.begin(), ext.data.end());
                        }
                    }
                }
            }
        }
    }
    if (domain.empty() || path.empty()) return {};
    std::string url = "https://" + domain + path;
    if (!thumbnailParameter.empty()) {
        url = qq::http::replaceQueryParameter(std::move(url), "spec", thumbnailParameter);
    }
    if (!rkey.empty()) {
        url = qq::http::replaceQueryParameter(std::move(url), "rkey", rkey);
    }
    if (std::getenv("QQ_MEDIA_DEBUG")) {
        const auto ttl = readProtoUIntAt(downloadResponse, std::array{2});
        const auto created = readProtoUIntAt(downloadResponse, std::array{4});
        std::fprintf(stderr, "media refresh has_key=%d ttl=%llu created=%llu now=%llu\n",
                     !rkey.empty(), static_cast<unsigned long long>(ttl.value_or(0)),
                     static_cast<unsigned long long>(created.value_or(0)),
                     static_cast<unsigned long long>(std::time(nullptr)));
    }
    return url;
}

FileUploadData hashUploadFile(
    const std::string &path, const std::function<bool()> &cancelled)
{
    std::ifstream input(path, std::ios::binary);
    struct stat info{};
    if (!input || ::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        throw std::runtime_error("无法读取待发送文件");
    }
    FileUploadData file;
    file.path = path;
    file.name = std::filesystem::path(path).filename().string();
    file.size = static_cast<std::uint64_t>(info.st_size);
    file.modified = info.st_mtim.tv_sec * 1000000000LL + info.st_mtim.tv_nsec;
    file.device = info.st_dev;
    file.inode = info.st_ino;
    using Digest = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    Digest md5(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    Digest sha1(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    Digest first(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!md5 || !sha1 || !first
        || EVP_DigestInit_ex(md5.get(), EVP_md5(), nullptr) != 1
        || EVP_DigestInit_ex(sha1.get(), EVP_sha1(), nullptr) != 1
        || EVP_DigestInit_ex(first.get(), EVP_md5(), nullptr) != 1) {
        throw std::runtime_error("文件校验初始化失败");
    }
    std::array<char, 256 * 1024> buffer{};
    std::uint64_t bytes = 0;
    constexpr std::uint64_t prefixLimit = 10 * 1024 * 1024;
    while (input) {
        if (cancelled && cancelled()) throw std::runtime_error("已取消发送");
        input.read(buffer.data(), buffer.size());
        const auto count = static_cast<std::size_t>(input.gcount());
        if (EVP_DigestUpdate(md5.get(), buffer.data(), count) != 1
            || EVP_DigestUpdate(sha1.get(), buffer.data(), count) != 1) {
            throw std::runtime_error("文件校验失败");
        }
        const auto prefix = bytes >= prefixLimit ? 0
            : std::min<std::uint64_t>(count, prefixLimit - bytes);
        if (EVP_DigestUpdate(first.get(), buffer.data(), prefix) != 1) {
            throw std::runtime_error("文件校验失败");
        }
        bytes += count;
    }
    if (!input.eof() || bytes != file.size) {
        throw std::runtime_error("文件读取失败或文件已变化");
    }
    const auto finish = [](EVP_MD_CTX *context) {
        Bytes value(EVP_MAX_MD_SIZE);
        unsigned length = 0;
        if (EVP_DigestFinal_ex(context, value.data(), &length) != 1) {
            throw std::runtime_error("文件校验失败");
        }
        value.resize(length);
        return value;
    };
    file.md5 = finish(md5.get());
    file.sha1 = finish(sha1.get());
    file.md5First10MiB = finish(first.get());
    return file;
}

namespace {

void requireFileResponseSuccess(const Bytes &body, int codeField,
                                int detailField, std::string_view stage)
{
    const auto status = readProtoUIntAt(body, std::array{codeField});
    if (!status || *status == 0) return;
    const auto code = static_cast<std::int32_t>(*status);
    std::string message = std::string(stage) + "失败（" + std::to_string(code) + "）";
    if (detailField != 0) {
        auto detail = readProtoStringAt(body, std::array{detailField});
        if (!detail.empty()) {
            message += "：" + detail.substr(0, 256);
        }
    }
    throw std::runtime_error(message);
}

Bytes readFileResponseBody(const Bytes &response, std::string_view stage)
{
    requireFileResponseSuccess(response, 3, 5, stage);
    const auto body = readProtoStringAt(response, std::array{4});
    if (body.empty()) throw std::runtime_error(std::string(stage) + "未返回结果");
    return {body.begin(), body.end()};
}

void checkGroupFileFeedResponse(const Bytes &response)
{
    const auto body = readFileResponseBody(response, "发布群文件");
    const auto feed = readProtoStringAt(body, std::array{5});
    const Bytes result(feed.begin(), feed.end());
    requireFileResponseSuccess(result, 1, 2, "发布群文件");
    const auto entries = readProtoMessages(result, 4);
    if (entries.empty()) throw std::runtime_error("发布群文件未返回文件结果");
    requireFileResponseSuccess(entries.front(), 1, 2, "发布群文件");
}

void checkFileChunkResponse(const Bytes &response)
{
    if (response.size() < 10 || response.front() != 0x28
        || response.back() != 0x29) {
        throw std::runtime_error("上传文件数据未收到有效回执");
    }
    BinaryReader reader(response);
    reader.skip(1);
    const auto headerLength = reader.readU32();
    const auto bodyLength = reader.readU32();
    if (headerLength == 0
        || std::uint64_t{headerLength} + bodyLength + 1 != reader.remaining()) {
        throw std::runtime_error("文件上传回执长度无效");
    }
    const auto header = reader.readBytes(headerLength);
    if (const auto status = readProtoUIntAt(header, std::array{3});
        status && *status != 0) {
        std::string message = "上传文件数据失败（" + std::to_string(*status) + "）";
        const auto detail = readProtoStringAt(header, std::array{5});
        if (!detail.empty()) message += "：" + detail.substr(0, 128);
        if (const auto sub = readProtoUIntAt(header, std::array{6})) {
            message += " 子码 " + std::to_string(*sub);
        }
        const auto extra = readProtoStringAt(header, std::array{7});
        if (!extra.empty()) {
            message += " 附加 ";
            for (const auto byte : extra) {
                char buffer[3];
                std::snprintf(buffer, sizeof buffer, "%02x", byte);
                message += buffer;
            }
        }
        throw std::runtime_error(message);
    }
    const auto segment = readProtoStringAt(header, std::array{2});
    if (segment.empty() && !readProtoUIntAt(header, std::array{3})) {
        throw std::runtime_error("文件上传回执缺少分块结果");
    }
    requireFileResponseSuccess(Bytes(segment.begin(), segment.end()),
                               5, 0, "上传文件分块");
}

} // namespace

FileUploadData Session::prepareFileUpload(
    std::uint64_t peerUin, const std::string &peerUid,
    FileUploadData file, int type)
{
    if (peerUin == 0 || (type != 82 && peerUid.empty())
        || file.md5.size() != 16 || file.sha1.size() != 20) {
        throw std::invalid_argument("invalid QQ file upload");
    }
    file.group = type == 82;
    file.selfUin = state_.uin;
    file.a2 = state_.a2;
    file.appId = appInfo_.appId;
    BinaryWriter apply;
    BinaryWriter request;
    if (file.group) {
        writeProtoUInt(apply, 1, peerUin);
        writeProtoUInt(apply, 2, 4);
        writeProtoUInt(apply, 3, 102);
        writeProtoUInt(apply, 4, 6);
        writeProtoString(apply, 5, "/");
        writeProtoString(apply, 6, file.name);
        writeProtoString(apply, 7, file.name);
        writeProtoUInt(apply, 8, file.size);
        writeProtoMessage(apply, 9, file.sha1);
        writeProtoMessage(apply, 10, file.md5);
        writeProtoMessage(apply, 11, file.md5First10MiB);
        writeProtoUInt(apply, 15, 1);
        writeProtoMessage(request, 1, apply.data());
    } else {
        writeProtoString(apply, 10, state_.uid);
        writeProtoString(apply, 20, peerUid);
        writeProtoUInt(apply, 30, file.size);
        writeProtoString(apply, 40, file.name);
        writeProtoMessage(apply, 50, file.md5First10MiB);
        writeProtoMessage(apply, 60, file.sha1);
        writeProtoString(apply, 70, file.name);
        writeProtoMessage(apply, 110, file.md5);
        writeProtoMessage(apply, 120, file.md5First10MiB);
        writeProtoUInt(apply, 140, 1);
        writeProtoUInt(request, 1, 1700);
        writeProtoUInt(request, 2, 1);
        writeProtoMessage(request, 19, apply.data());
        writeProtoUInt(request, 101, 3);
        writeProtoUInt(request, 102, 1);
        writeProtoUInt(request, 200, 1);
    }
    const auto response = requestService(
        file.group ? "OidbSvcTrpcTcp.0x6d6_0" : "OidbSvcTrpcTcp.0xe37_1700",
        buildOidbEnvelope(file.group ? 0x6d6 : 0xe37,
                          file.group ? 0 : 1700, request.data()));
    debugDump("file-upload-response", response);
    const auto body = readFileResponseBody(response, "申请上传");
    const auto resultString = readProtoStringAt(
        body, std::array{file.group ? 1 : 19});
    const Bytes result(resultString.begin(), resultString.end());
    if (result.empty()) throw std::runtime_error("文件上传申请缺少响应");
    requireFileResponseSuccess(result, file.group ? 1 : 10,
                               file.group ? 2 : 20, "申请上传");
    file.fileId = readProtoStringAt(result, std::array{file.group ? 7 : 90});
    file.fileHash = readProtoStringAt(result, std::array{200});
    file.busId = static_cast<std::uint32_t>(
        readProtoUIntAt(result, std::array{file.group ? 6 : 100}).value_or(102));
    file.exists = readProtoUIntAt(
        result, std::array{file.group ? 10 : 110}).value_or(0) != 0;
    if (file.fileId.empty()) throw std::runtime_error("文件上传未返回文件标识");
    const auto key = readProtoStringAt(
        result, std::array{file.group ? 9 : 220});
    file.uploadKey.assign(key.begin(), key.end());
    if (file.group) {
        const auto serverSha1 = readProtoStringAt(result, std::array{8});
        file.serverSha1.assign(serverSha1.begin(), serverSha1.end());
        file.applyIp = readProtoStringAt(result, std::array{4});
        file.applyPort = static_cast<std::uint16_t>(
            readProtoUIntAt(result, std::array{14}).value_or(80));
        file.peerUin = peerUin;
    } else {
        const auto serverHash = readProtoStringAt(result, std::array{220, 102, 2});
        if (serverHash.size() == 20) {
            file.serverSha1.assign(serverHash.begin(), serverHash.end());
        }
        const auto dotted = [](std::uint64_t value) {
            return std::to_string(value & 0xff) + "."
                + std::to_string((value >> 8) & 0xff) + "."
                + std::to_string((value >> 16) & 0xff) + "."
                + std::to_string((value >> 24) & 0xff);
        };
        for (const auto &address : readProtoMessages(result, 210)) {
            auto ip = readProtoUIntAt(address, std::array{3}).value_or(0);
            auto port = readProtoUIntAt(address, std::array{4}).value_or(0);
            if ((ip == 0 || port == 0)) {
                ip = readProtoUIntAt(address, std::array{1}).value_or(0);
                port = readProtoUIntAt(address, std::array{2}).value_or(0);
            }
            if (ip == 0 || port == 0) continue;
            file.downloadHosts.push_back(dotted(ip));
            file.downloadPorts.push_back(static_cast<std::uint16_t>(port));
        }
    }

    if (!file.exists) {
        const auto endpoints = fetchHighwayEndpoints(*this);
        const auto &endpoint = endpoints.front();
        file.host = endpoint.host;
        file.port = endpoint.port;
        file.ticket = endpoint.ticket;
        for (const auto &candidate : endpoints) {
            file.hosts.push_back(candidate.host);
            file.ports.push_back(candidate.port);
        }
        if (file.group && !file.applyIp.empty()) {
            // The FTN upload session lives on the node returned by the apply
            // response; chunks posted anywhere else are accepted but never mark
            // the file entry complete.
            file.hosts.insert(file.hosts.begin(), file.applyIp);
            file.ports.insert(file.ports.begin(),
                              file.applyPort ? file.applyPort : 80);
        }
        if (file.uploadKey.empty()) {
            throw std::runtime_error("文件上传未返回上传凭证");
        }
        if (file.group) {
            BinaryWriter client;
            writeProtoUInt(client, 100, state_.uin);
            writeProtoUInt(client, 200, peerUin);
            writeProtoUInt(client, 400, peerUin);
            BinaryWriter entry;
            writeProtoUInt(entry, 100, file.size);
            writeProtoMessage(entry, 200, file.md5);
            writeProtoMessage(entry, 300, file.sha1);
            writeProtoMessage(entry, 400, file.md5);
            writeProtoMessage(entry, 500,
                              file.serverSha1.empty() ? file.sha1 : file.serverSha1);
            writeProtoString(entry, 600, file.fileId);
            writeProtoMessage(entry, 700, file.uploadKey);
            writeProtoUInt(entry, 800, 5 * 1024 * 1024);
            BinaryWriter firstHash;
            writeProtoMessage(firstHash, 1, file.sha1);
            writeProtoMessage(entry, 801, firstHash.take());
            BinaryWriter scheme;
            writeProtoUInt(scheme, 100, 3);
            writeProtoString(scheme, 200, "100");
            writeProtoUInt(scheme, 300, 3);
            writeProtoString(scheme, 400, "1.1.1");
            writeProtoUInt(scheme, 600, 4);
            BinaryWriter fileInfo;
            writeProtoString(fileInfo, 100, file.name);
            BinaryWriter endpoint;
            writeProtoUInt(endpoint, 1, 1);
            writeProtoString(endpoint, 2, file.applyIp);
            BinaryWriter address;
            writeProtoMessage(address, 1, endpoint.take());
            writeProtoUInt(address, 2, file.applyPort ? file.applyPort : 80);
            BinaryWriter addressOuter;
            writeProtoMessage(addressOuter, 200, address.take());
            BinaryWriter data;
            writeProtoMessage(data, 100, client.take());
            writeProtoMessage(data, 200, entry.take());
            writeProtoMessage(data, 300, scheme.take());
            writeProtoMessage(data, 400, fileInfo.take());
            writeProtoMessage(data, 500, addressOuter.take());
            BinaryWriter extension;
            writeProtoUInt(extension, 1, 100);
            writeProtoUInt(extension, 2, 1);
            writeProtoMessage(extension, 100, data.take());
            writeProtoUInt(extension, 200, 1);
            file.extension = extension.take();
        } else {
            // Private-chat DataUp: the file entry uses the 1640 field set and the
            // base tag carries the transfer parameters inline (captured from the
            // official client, 2026-12-03).
            BinaryWriter client;
            writeProtoUInt(client, 100, state_.uin);
            writeProtoUInt(client, 200, 0);
            writeProtoUInt(client, 400, 0);
            BinaryWriter entry;
            writeProtoUInt(entry, 100, file.size);
            writeProtoMessage(entry, 200, file.md5);
            writeProtoMessage(entry, 300, file.sha1);
            writeProtoMessage(entry, 400, file.md5);
            writeProtoMessage(entry, 500,
                              file.serverSha1.empty() ? file.sha1 : file.serverSha1);
            writeProtoString(entry, 600, file.fileId);
            writeProtoMessage(entry, 700, file.uploadKey);
            BinaryWriter scheme;
            writeProtoUInt(scheme, 100, 3);
            writeProtoString(scheme, 200, "100");
            writeProtoUInt(scheme, 300, 3);
            writeProtoString(scheme, 400, "1.1.1");
            writeProtoUInt(scheme, 600, 4);
            BinaryWriter fileInfo;
            writeProtoString(fileInfo, 100, file.name);
            const auto &addressHosts =
                file.downloadHosts.empty() ? file.hosts : file.downloadHosts;
            const auto &addressPorts =
                file.downloadHosts.empty() ? file.ports : file.downloadPorts;
            BinaryWriter addresses;
            for (std::size_t i = 0; i < addressHosts.size(); ++i) {
                BinaryWriter endpoint;
                writeProtoUInt(endpoint, 1, 1);
                writeProtoString(endpoint, 2, addressHosts[i]);
                BinaryWriter address;
                writeProtoMessage(address, 1, endpoint.take());
                writeProtoUInt(address, 2,
                               i < addressPorts.size() && addressPorts[i]
                                   ? addressPorts[i] : 80);
                writeProtoMessage(addresses, 200, address.take());
            }
            BinaryWriter data;
            writeProtoMessage(data, 100, client.take());
            writeProtoMessage(data, 200, entry.take());
            writeProtoMessage(data, 300, scheme.take());
            writeProtoMessage(data, 400, fileInfo.take());
            if (!addresses.data().empty()) writeProtoMessage(data, 500, addresses.take());
            BinaryWriter extension;
            writeProtoUInt(extension, 1, 100);
            writeProtoUInt(extension, 2, 1);
            writeProtoMessage(extension, 100, data.take());
            writeProtoUInt(extension, 200, 1);
            file.extension = extension.take();
        }
    }
    return file;
}

void uploadFileData(
    const FileUploadData &file,
    const std::function<void(std::uint64_t)> &progress,
    const std::function<bool()> &cancelled)
{
    struct stat info{};
    if (::stat(file.path.c_str(), &info) != 0
        || static_cast<std::uint64_t>(info.st_size) != file.size
        || static_cast<std::uint64_t>(info.st_dev) != file.device
        || static_cast<std::uint64_t>(info.st_ino) != file.inode
        || info.st_mtim.tv_sec * 1000000000LL + info.st_mtim.tv_nsec
            != file.modified) {
        throw std::runtime_error("待发送文件已被修改，请重新选择");
    }
    if (cancelled && cancelled()) throw std::runtime_error("已取消发送");
    if (file.exists) {
        if (progress) progress(file.size);
        return;
    }
    // Independent HTTP streams share only the read-only file and accounting.
    const std::uint64_t chunkSize = file.group ? 1024 * 1024 : 32 * 1024;
    const std::uint64_t chunks = file.size ? 1 + (file.size - 1) / chunkSize : 1;
    struct Lane {
        TcpSocket socket;
        std::size_t endpoint = 0;
    };
    std::array<Lane, 4> lanes;
    std::atomic_bool stopped{false};
    const auto path = "/cgi-bin/httpconn?htcmd=0x6FF0087&uin=" + std::to_string(file.selfUin);
    std::ifstream input(file.path, std::ios::binary);
    if (!input) throw std::runtime_error("无法读取待发送文件");
    std::mutex inputMutex;
    const auto post = [&](Lane &lane, std::uint64_t index) {
        const auto offset = index * chunkSize;
        const auto length = static_cast<std::size_t>(std::min(chunkSize, file.size - offset));
        Bytes chunk(length);
        {
            const std::lock_guard lock(inputMutex);
            if (!input.seekg(offset)
                || (length && !input.read(reinterpret_cast<char *>(chunk.data()), length)))
                throw std::runtime_error("文件读取失败");
        }
        BinaryWriter base;
        writeProtoUInt(base, 1, 1);
        writeProtoString(base, 2, std::to_string(file.selfUin));
        writeProtoString(base, 3, "PicUp.DataUp");
        writeProtoUInt(base, 4, index + 1);
        writeProtoUInt(base, 5, 0);
        writeProtoUInt(base, 6, file.appId);
        writeProtoUInt(base, 7, 16);
        writeProtoUInt(base, 8, file.group ? 102 : 95);
        BinaryWriter segment;
        writeProtoUInt(segment, 1, 0);
        writeProtoUInt(segment, 2, file.size);
        writeProtoUInt(segment, 3, offset);
        writeProtoUInt(segment, 4, length);
        writeProtoMessage(segment, 6, file.ticket);
        writeProtoMessage(segment, 8, digest(chunk, EVP_md5()));
        writeProtoMessage(segment, 9, file.md5);
        writeProtoUInt(segment, 10, 0);
        writeProtoUInt(segment, 13, 0);
        BinaryWriter signature;
        writeProtoUInt(signature, 1, 8);
        writeProtoMessage(signature, 2, file.a2);
        writeProtoUInt(signature, 3, file.appId);
        BinaryWriter head;
        writeProtoMessage(head, 1, base.data());
        writeProtoMessage(head, 2, segment.data());
        writeProtoMessage(head, 3, file.extension);
        writeProtoUInt(head, 4, 0);
        writeProtoMessage(head, 5, signature.data());
        BinaryWriter frame;
        frame.writeU8(0x28);
        frame.writeU32(static_cast<std::uint32_t>(head.data().size()));
        frame.writeU32(static_cast<std::uint32_t>(length));
        frame.writeBytes(head.data());
        frame.writeBytes(chunk);
        frame.writeU8(0x29);
        const auto candidates = file.hosts.empty() ? 1 : file.hosts.size();
        const auto attempts = std::min<std::size_t>(candidates, 4);
        Bytes response;
        for (std::size_t attempt = 0; attempt < attempts; ++attempt) {
            const auto &host = file.hosts.empty()
                ? file.host : file.hosts[lane.endpoint % file.hosts.size()];
            const auto port = file.ports.empty()
                ? file.port : file.ports[lane.endpoint % file.ports.size()];
            const bool reused = lane.socket.isOpen();
            response = httpPostInsecure(host, port, path, frame.data(), nullptr,
                                        file.group ? nullptr : &lane.socket);
            if (!response.empty()) break;
            lane.socket.close();
            // A peer may silently expire an idle keep-alive connection.
            if (reused && !stopped) {
                response = httpPostInsecure(host, port, path, frame.data(), nullptr, &lane.socket);
                if (!response.empty()) break;
                lane.socket.close();
            }
            ++lane.endpoint;
        }
        checkFileChunkResponse(response);
    };

    std::uint64_t confirmed = 0;
    const auto acknowledge = [&](std::uint64_t index) {
        confirmed += std::min<std::uint64_t>(chunkSize, file.size - index * chunkSize);
        if (progress) progress(confirmed);
    };
    const auto serial = [&](std::uint64_t index) {
        if (cancelled && cancelled()) throw std::runtime_error("已取消发送");
        post(lanes[0], index);
        acknowledge(index);
    };
    // Establish the upload on the first chunk. The last chunk can trigger
    // finalization, so it must never overtake any unacknowledged data.
    serial(0);
    if (chunks > 3 && !file.group) {
        std::mutex guard;
        std::uint64_t next = 1;
        std::vector<std::uint64_t> retry;
        const auto worker = [&](Lane &lane) {
            for (;;) {
                std::uint64_t index;
                {
                    std::lock_guard lock(guard);
                    if (stopped || next >= chunks - 1) return;
                    if (cancelled && cancelled()) {
                        stopped = true;
                        throw std::runtime_error("已取消发送");
                    }
                    index = next++;
                }
                try {
                    post(lane, index);
                } catch (const std::exception &) {
                    // Stop scheduling new work. Drain other in-flight requests,
                    // then retry only unconfirmed chunks serially and in order.
                    std::lock_guard lock(guard);
                    stopped = true;
                    retry.push_back(index);
                    return;
                }
                std::lock_guard lock(guard);
                acknowledge(index);
            }
        };
        std::vector<std::future<void>> workers;
        for (std::size_t i = 1; i < std::min<std::uint64_t>(chunks - 2, lanes.size()); ++i)
            workers.push_back(std::async(std::launch::async, worker, std::ref(lanes[i])));
        worker(lanes[0]);
        for (auto &task : workers) task.get();
        for (std::size_t i = 1; i < lanes.size(); ++i) lanes[i].socket.close();
        if (!retry.empty()) {
            lanes[0].socket.close();
            stopped = false;
            std::sort(retry.begin(), retry.end());
            for (const auto index : retry) serial(index);
            for (; next < chunks - 1; ++next) serial(next);
        }
    } else {
        for (std::uint64_t i = 1; i + 1 < chunks; ++i) serial(i);
    }
    if (chunks > 1) serial(chunks - 1);
    if (::stat(file.path.c_str(), &info) != 0
        || static_cast<std::uint64_t>(info.st_size) != file.size
        || static_cast<std::uint64_t>(info.st_dev) != file.device
        || static_cast<std::uint64_t>(info.st_ino) != file.inode
        || info.st_mtim.tv_sec * 1000000000LL + info.st_mtim.tv_nsec
            != file.modified) {
        throw std::runtime_error("上传期间文件已被修改，请重新选择");
    }
}

IncomingMessage Session::finishFileUpload(
    std::uint64_t peerUin, const std::string &peerUid,
    const FileUploadData &file)
{
    IncomingMessage sent;
    sent.chatUin = peerUin;
    sent.type = file.group ? 82 : 166;
    sent.fromUin = state_.uin;
    sent.fromUid = state_.uid;
    sent.toUid = peerUid;
    sent.time = unixTime();
    sent.outgoing = true;
    sent.mediaKind = MediaKind::File;
    sent.mediaOnly = true;
    sent.fileName = file.name;
    sent.fileSize = file.size;
    sent.fileMd5 = hexDigest(file.md5);
    sent.fileHash = file.fileHash;
    sent.text = "[文件] " + file.name;
    BinaryWriter request;
    if (file.group) {
        BinaryWriter entry;
        writeProtoUInt(entry, 1, file.busId);
        writeProtoString(entry, 2, file.fileId);
        writeProtoUInt(entry, 5, 1);
        BinaryWriter feed;
        writeProtoUInt(feed, 1, peerUin);
        writeProtoUInt(feed, 2, 4);
        writeProtoMessage(feed, 3, entry.data());
        writeProtoMessage(request, 5, feed.data());
        for (int attempt = 1; ; ++attempt) {
            if (std::getenv("QQ_PROTOCOL_DEBUG")) {
                std::fprintf(stderr, "[file] group feed attempt %d\n", attempt);
                std::fflush(stderr);
            }
            const auto response = requestService(
                "OidbSvcTrpcTcp.0x6d9_4",
                buildOidbEnvelope(0x6d9, 4, request.data()));
            debugDump("file-send-response", response);
            try {
                checkGroupFileFeedResponse(response);
                break;
            } catch (const std::exception &) {
                if (attempt >= 5) throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        }
        sent.fileId = file.fileId;
    } else {
        BinaryWriter completed;
        writeProtoString(completed, 10, state_.uid);
        writeProtoString(completed, 20, peerUid);
        writeProtoString(completed, 30, file.fileId);
        writeProtoUInt(completed, 40, 0);
        writeProtoUInt(request, 1, 800);
        writeProtoUInt(request, 2, 1);
        writeProtoMessage(request, 10, completed.data());
        writeProtoUInt(request, 101, 3);
        writeProtoUInt(request, 102, 1);
        if (std::getenv("QQ_PROTOCOL_DEBUG")) {
            std::fprintf(stderr, "[file] c2c complete request\n");
            std::fflush(stderr);
        }
        const auto response = requestService(
            "OidbSvcTrpcTcp.0xe37_800",
            buildOidbEnvelope(0xe37, 800, request.data()));
        debugDump("file-completed-response", response);
        const auto code = readProtoUIntAt(response, std::array{3}).value_or(0);
        if (code != 0) throw std::runtime_error("确认文件上传失败，错误码 " + std::to_string(code));
        BinaryWriter offline;
        writeProtoUInt(offline, 1, 0);
        writeProtoString(offline, 3, file.fileId);
        writeProtoMessage(offline, 4, file.md5);
        writeProtoString(offline, 5, file.name);
        writeProtoUInt(offline, 6, file.size);
        writeProtoUInt(offline, 9, 1);
        writeProtoUInt(offline, 10, 0);
        writeProtoString(offline, 57, file.fileHash);
        BinaryWriter rich;
        writeProtoMessage(rich, 3, offline.data());
        BinaryWriter body;
        writeProtoMessage(body, 1, rich.data());
        BinaryWriter c2c;
        writeProtoUInt(c2c, 1, peerUin);
        writeProtoString(c2c, 2, peerUid);
        BinaryWriter routing;
        writeProtoMessage(routing, 1, c2c.data());
        const auto random = crypto::randomBytes(4);
        const auto value = (static_cast<std::uint32_t>(random[0]) << 24)
            | (static_cast<std::uint32_t>(random[1]) << 16)
            | (static_cast<std::uint32_t>(random[2]) << 8) | random[3];
        BinaryWriter content;
        writeProtoUInt(content, 1, 1);
        writeProtoUInt(content, 2, 0);
        writeProtoUInt(content, 3, 0);
        BinaryWriter message;
        writeProtoMessage(message, 1, routing.data());
        writeProtoMessage(message, 2, content.data());
        writeProtoMessage(message, 3, body.data());
        writeProtoUInt(message, 4, (static_cast<std::uint64_t>(unixTime()) << 20) | (value & 0xfffff));
        writeProtoUInt(message, 5, value);
        const auto result = requestService("MessageSvc.PbSendMsg", message.data());
        const auto resultCode = readProtoUIntAt(result, std::array{1}).value_or(0);
        if (resultCode != 0) throw std::runtime_error("发送私聊文件失败，错误码 " + std::to_string(resultCode));
        sent.sequence = readProtoUIntAt(result, std::array{14}).value_or(0);
        sent.fileUuid = file.fileId;
    }
    return sent;
}

std::string Session::resolveFileUrl(const IncomingMessage &message,
                                    const std::string &peerUid)
{
    if (!message.mediaDownloadUrl.empty()) return message.mediaDownloadUrl;
    if (message.type == 82) {
        if (message.chatUin == 0 || message.fileId.empty()) return {};
        BinaryWriter download;
        writeProtoUInt(download, 1, message.chatUin);
        writeProtoUInt(download, 2, 7);
        writeProtoUInt(download, 3, 102);
        writeProtoString(download, 4, message.fileId);
        writeProtoUInt(download, 5, 0);
        writeProtoUInt(download, 6, 0);
        writeProtoUInt(download, 7, 0);
        writeProtoUInt(download, 8, 0);

        BinaryWriter request;
        writeProtoMessage(request, 3, download.data());
        const Bytes response = requestService(
            "OidbSvcTrpcTcp.0x6d6_2",
            buildOidbEnvelope(0x6d6, 2, request.take()));
        std::int32_t result = 0;
        std::string error;
        Bytes body;
        for (const auto &field : parseProtoFields(response)) {
            if (field.number == 3 && field.wire == 0) {
                result = static_cast<std::int32_t>(field.value);
            } else if (field.number == 4 && field.wire == 2) {
                body = field.data;
            } else if (field.number == 5 && field.wire == 2) {
                error.assign(field.data.begin(), field.data.end());
            }
        }
        if (result != 0) {
            throw std::runtime_error(error.empty()
                ? "QQ group file URL request failed: " + std::to_string(result)
                : error);
        }

        Bytes downloadResponse;
        for (const auto &field : parseProtoFields(body)) {
            if (field.number == 3 && field.wire == 2) {
                downloadResponse = field.data;
            }
        }
        if (downloadResponse.empty()) return {};
        std::int32_t downloadResult = 0;
        std::string downloadError;
        std::string domain;
        Bytes encodedPath;
        for (const auto &field : parseProtoFields(downloadResponse)) {
            if (field.number == 1 && field.wire == 0) {
                downloadResult = static_cast<std::int32_t>(field.value);
            } else if (field.number == 2 && field.wire == 2) {
                downloadError.assign(field.data.begin(), field.data.end());
            } else if (field.number == 5 && field.wire == 2) {
                domain.assign(field.data.begin(), field.data.end());
            } else if (field.number == 6 && field.wire == 2) {
                encodedPath = field.data;
            } else if ((field.number == 13 || field.number == 4)
                       && field.wire == 2 && domain.empty()) {
                domain.assign(field.data.begin(), field.data.end());
            }
        }
        if (downloadResult != 0) {
            throw std::runtime_error(downloadError.empty()
                ? "QQ group file URL rejected: "
                    + std::to_string(downloadResult)
                : downloadError);
        }
        if (auto direct = urlFromBytes(encodedPath); !direct.empty()) {
            return direct;
        }
        if (domain.empty() || encodedPath.empty()) {
            return urlFromProto(downloadResponse);
        }
        if (domain.rfind("https://", 0) == 0) domain.erase(0, 8);
        else if (domain.rfind("http://", 0) == 0) domain.erase(0, 7);
        const auto encoded = hexLower(encodedPath);
        return "https://" + domain + "/ftn_handler/"
            + std::string(encoded.begin(), encoded.end())
            + "/?fname=" + percentEncodeFileName(message.fileName);
    }

    if (message.fileUuid.empty()) return {};
    BinaryWriter apply;
    writeProtoString(apply, 10, peerUid);
    writeProtoString(apply, 20, message.fileUuid);
    writeProtoUInt(apply, 30, 2);
    const std::string &fileIdCrc =
        message.fileHash.empty() ? message.fileMd5 : message.fileHash;
    writeProtoString(apply, 60, fileIdCrc);
    writeProtoUInt(apply, 601, 0);

    BinaryWriter request;
    writeProtoUInt(request, 1, 1200);
    writeProtoUInt(request, 2, 1);
    writeProtoMessage(request, 14, apply.data());
    writeProtoUInt(request, 101, 3);
    writeProtoUInt(request, 102, 1);
    writeProtoUInt(request, 200, 1);
    const Bytes response = requestService(
        "OidbSvcTrpcTcp.0xe37_1200",
        buildOidbEnvelope(0xe37, 1200, request.take()));
    debugDump("file-url-response", response);
    Bytes oidbBody;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number == 4 && field.wire == 2) oidbBody = field.data;
    }
    Bytes applyResponse;
    for (const auto &field : parseProtoFields(oidbBody)) {
        if (field.number == 14 && field.wire == 2) applyResponse = field.data;
    }
    std::string downloadUrl;
    std::string domain;
    std::string fileDomain;
    std::string cookie;
    Bytes downloadKey;
    for (const auto &field : parseProtoFields(applyResponse)) {
        if (field.number != 30 || field.wire != 2) continue;
        for (const auto &info : parseProtoFields(field.data)) {
            if (info.number == 50 && info.wire == 2) {
                downloadUrl.assign(info.data.begin(), info.data.end());
            } else if (info.number == 90 && info.wire == 2) {
                domain.assign(info.data.begin(), info.data.end());
            } else if (info.number == 120 && info.wire == 2) {
                for (const auto &cookieField : parseProtoFields(info.data)) {
                    if (cookieField.number != 102
                        || cookieField.wire != 2) continue;
                    for (const auto &entry :
                         parseProtoFields(cookieField.data)) {
                        if (entry.number == 9 && entry.wire == 2) {
                            cookie.assign(
                                entry.data.begin(), entry.data.end());
                        } else if (entry.number == 8 && entry.wire == 2) {
                            downloadKey = entry.data;
                        } else if (entry.number == 11 && entry.wire == 2) {
                            fileDomain.assign(
                                entry.data.begin(), entry.data.end());
                        }
                    }
                }
            }
        }
    }
    if (!downloadKey.empty() && !fileDomain.empty()) {
        const auto encodedKey = hexLower(downloadKey);
        std::string url = "https://" + fileDomain + "/ftn_handler/"
            + std::string(encodedKey.begin(), encodedKey.end())
            + "/?fname=" + percentEncodeFileName(message.fileName);
        return appendInternalCookie(std::move(url), cookie);
    }
    if (!downloadUrl.empty()) {
        const auto replaceSchemeSpace = [&](std::string_view prefix) {
            const std::string spaced(prefix);
            const std::size_t position = downloadUrl.find(spaced);
            if (position != std::string::npos) {
                downloadUrl.replace(position, spaced.size(),
                                    prefix.substr(0, prefix.size() - 1));
            }
        };
        replaceSchemeSpace("http:// ");
        replaceSchemeSpace("https:// ");
        if (!domain.empty()) {
            const std::size_t scheme = downloadUrl.find("://");
            const std::size_t path = scheme == std::string::npos
                ? std::string::npos
                : downloadUrl.find('/', scheme + 3);
            if (path != std::string::npos) {
                if (domain.rfind("https://", 0) == 0) {
                    downloadUrl = domain + downloadUrl.substr(path);
                } else if (domain.rfind("http://", 0) == 0) {
                    downloadUrl =
                        "https://" + domain.substr(7) + downloadUrl.substr(path);
                } else {
                    downloadUrl = "https://" + domain + downloadUrl.substr(path);
                }
            }
        }
        return appendInternalCookie(std::move(downloadUrl), cookie);
    }
    const std::string fallback = urlFromProto(response);
    if (!fallback.empty()) return appendInternalCookie(fallback, cookie);
    throw std::runtime_error("QQ file download URL is unavailable");
}

std::vector<IncomingMessage> Session::fetchForwardedMessages(
    const std::string &resId, bool group)
{
    if (resId.empty()) return {};
    const auto separator = resId.find('\n');
    const std::string resource = resId.substr(0, separator);
    const std::string itemName = separator == std::string::npos
        ? "MultiMsg" : resId.substr(separator + 1);
    BinaryWriter peerInfo;
    writeProtoString(peerInfo, 2, state_.uid);
    BinaryWriter receive;
    writeProtoMessage(receive, 1, peerInfo.data());
    writeProtoString(receive, 2, resource);
    writeProtoUInt(receive, 3, group ? 1 : 3);

    BinaryWriter attr;
    writeProtoUInt(attr, 1, 2);
    writeProtoUInt(attr, 2, 1);
    writeProtoUInt(attr, 3, 6);
    writeProtoUInt(attr, 4, 0);

    BinaryWriter request;
    writeProtoMessage(request, 1, receive.data());
    writeProtoMessage(request, 15, attr.data());
    const Bytes response = requestService(
        "trpc.group.long_msg_interface.MsgService.SsoRecvLongMsg",
        request.take());
    debugDump("forward-response", response);

    Bytes payload;
    for (const auto &field : parseProtoFields(response)) {
        if (field.number != 1 || field.wire != 2) continue;
        for (const auto &entry : parseProtoFields(field.data)) {
            if (entry.number == 4 && entry.wire == 2) payload = entry.data;
        }
    }
    const Bytes decoded = inflateGzip(payload);
    if (decoded.empty()) {
        throw std::runtime_error("QQ forwarded chat record payload is invalid");
    }

    std::vector<IncomingMessage> messages;
    bool foundItem = false;
    for (const auto &item : parseProtoFields(decoded)) {
        if (item.number != 2 || item.wire != 2) continue;
        std::string fileName;
        Bytes buffer;
        for (const auto &entry : parseProtoFields(item.data)) {
            if (entry.number == 1 && entry.wire == 2) {
                fileName.assign(entry.data.begin(), entry.data.end());
            } else if (entry.number == 2 && entry.wire == 2) {
                buffer = entry.data;
            }
        }
        if (fileName != itemName && !(fileName.empty() && itemName == "MultiMsg")) continue;
        foundItem = true;
        for (const auto &entry : parseProtoFields(buffer)) {
            if (entry.number != 1 || entry.wire != 2) continue;
            BinaryWriter wrapped;
            writeProtoMessage(wrapped, 1, entry.data);
            try {
                auto message = parseMessagePush(wrapped.data(), state_.uin);
                if (message.forwardResId.empty() && !message.forwardFileName.empty()) {
                    message.forwardResId = resource + "\n" + message.forwardFileName;
                }
                messages.push_back(std::move(message));
            } catch (const std::exception &) {
            }
        }
        break;
    }
    if (!foundItem) throw std::runtime_error("QQ forwarded chat record item is unavailable");
    return messages;
}

bool Session::pollService(int timeoutMs, std::string &command, Bytes &payload,
                          int wakeFd)
{
    if (!isOpen()) throw std::runtime_error("QQ transport is not connected");
    if (!pendingServices_.empty()) {
        command = std::move(pendingServices_.front().first);
        payload = std::move(pendingServices_.front().second);
        pendingServices_.erase(pendingServices_.begin());
        return true;
    }
    pollfd descriptors[] = {{socket_.nativeHandle(), POLLIN, 0}, {wakeFd, POLLIN, 0}};
    int ready;
    do {
        ready = ::poll(descriptors, std::size(descriptors), timeoutMs);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0 || (descriptors[0].revents & POLLNVAL)) {
        close();
        throw std::runtime_error("QQ transport poll failed");
    }
    if (ready == 0 || !(descriptors[0].revents & (POLLIN | POLLHUP | POLLERR))) {
        return false;
    }
    ServiceMessage response =
        parseD2ServiceFrame(receiveServiceFrame(), state_, kicked_);
    command = std::move(response.command);
    payload = std::move(response.payload);
    return true;
}

void Session::setIncomingHandler(
    std::function<bool(const std::string &, const Bytes &)> handler)
{
    incomingHandler_ = std::move(handler);
}

void Session::pumpIncoming(int timeoutMs)
{
    if (!isOpen() || !socket_.waitReadable(timeoutMs)) return;
    ServiceMessage response =
        parseD2ServiceFrame(receiveServiceFrame(), state_, kicked_);
    if (incomingHandler_
        && incomingHandler_(response.command, response.payload)) {
        return;
    }
    queuePush(response.command, response.payload);
}

IncomingMessage Session::parseMessagePush(const Bytes &payload,
                                          std::uint64_t selfUin)
{
    IncomingMessage result;
    Bytes common;
    for (const auto &field : parseProtoFields(payload)) {
        if (field.number == 1 && field.wire == 2) common = field.data;
    }
    if (common.empty()) return result;

    Bytes routing;
    Bytes content;
    Bytes body;
    for (const auto &field : parseProtoFields(common)) {
        if (field.number == 1 && field.wire == 2) routing = field.data;
        if (field.number == 2 && field.wire == 2) content = field.data;
        if (field.number == 3 && field.wire == 2) body = field.data;
    }

    std::uint64_t fromUin = 0;
    std::uint64_t toUin = 0;
    std::uint64_t groupUin = 0;
    std::uint64_t subType = 0;
    std::string groupName;
    for (const auto &field : parseProtoFields(routing)) {
        if (field.number == 1 && field.wire == 0) fromUin = field.value;
        if (field.number == 2 && field.wire == 2) {
            result.fromUid.assign(field.data.begin(), field.data.end());
        }
        if (field.number == 5 && field.wire == 0) toUin = field.value;
        if (field.number == 6 && field.wire == 2) {
            result.toUid.assign(field.data.begin(), field.data.end());
        }
        if (field.number == 7 && field.wire == 2) {
            for (const auto &c2c : parseProtoFields(field.data)) {
                if (c2c.number == 6 && c2c.wire == 2) {
                    result.senderName.assign(c2c.data.begin(), c2c.data.end());
                }
            }
        }
        if (field.number == 8 && field.wire == 2) {
            for (const auto &group : parseProtoFields(field.data)) {
                if (group.number == 1 && group.wire == 0) groupUin = group.value;
                if (group.number == 4 && group.wire == 2) {
                    result.senderName.assign(group.data.begin(), group.data.end());
                }
                if (group.number == 7 && group.wire == 2) {
                    groupName.assign(group.data.begin(), group.data.end());
                }
            }
        }
        if (field.number == 15 && field.wire == 2) {
            for (const auto &transfer : parseProtoFields(field.data)) {
                if (transfer.number == 1 && transfer.wire == 0
                    && transfer.value != 0) {
                    toUin = transfer.value;
                } else if (transfer.number == 8 && transfer.wire == 2) {
                    result.toUid.assign(
                        transfer.data.begin(), transfer.data.end());
                }
            }
        }
    }
    for (const auto &field : parseProtoFields(content)) {
        if (field.number == 1 && field.wire == 0) {
            result.type = static_cast<int>(field.value);
        } else if (field.number == 2 && field.wire == 0) {
            subType = field.value;
        } else if (field.number == 4 && field.wire == 0) {
            result.random = field.value;
        } else if (field.number == 5 && field.wire == 0) {
            result.sequence = field.value;
        } else if (field.number == 6 && field.wire == 0) {
            result.time = static_cast<std::int64_t>(field.value);
        } else if (field.number == 11 && field.wire == 0) {
            result.clientSequence = field.value;
        } else if (field.number == 12 && field.wire == 0) {
            result.messageId = field.value;
        }
    }
    Bytes richText;
    Bytes msgContent;
    for (const auto &field : parseProtoFields(body)) {
        if (field.number == 1 && field.wire == 2) richText = field.data;
        if (field.number == 2 && field.wire == 2) msgContent = field.data;
    }
    if (!richText.empty()) parseRichText(richText, result);
    if (!msgContent.empty()) {
        debugDump("message-content", msgContent);
        parseFileExtra(msgContent, result);
        if (result.mediaKind != MediaKind::NoMedia && result.text.empty()) {
            result.mediaOnly = true;
            result.text = result.mediaKind == MediaKind::File
                ? "[文件] " + result.fileName
                : result.mediaKind == MediaKind::Video ? "[视频]" : "[图片]";
        }
    }
    // This compact C2C record identifies the message without carrying audio.
    // Other empty 528 notifications must not appear as voice messages.
    if (result.type == 528 && subType == 199 && result.mediaKind == MediaKind::NoMedia
        && result.text.empty() && !result.reply) {
        result.mediaKind = MediaKind::Voice;
        result.mediaOnly = true;
        result.text = "[语音]";
    }
    result.fromUin = fromUin;
    result.temporary = result.type == 140 || result.type == 141;
    const bool direct = result.temporary || result.type == 166 || result.type == 208
        || result.type == 528 || result.type == 529;
    result.outgoing = (direct || result.type == 82) && selfUin && fromUin == selfUin;
    if (result.type == 82 && groupUin != 0) {
        result.chatUin = groupUin;
        result.chatName = groupName;
    } else if (direct) {
        // Temporary messages are peer conversations even when the routing
        // header also identifies the group from which the session originated.
        result.chatUin = result.outgoing ? toUin : fromUin;
        if (!result.chatUin && !result.temporary) result.chatUin = toUin;
        if (result.temporary && !result.outgoing) result.chatName = result.senderName;
        result.type = 166;
    }
    if (!msgContent.empty() && std::getenv("QQ_PROTOCOL_DEBUG")) {
        std::fprintf(
            stderr,
            "file-content parsed type=%d from=%llu to=%llu chat=%llu "
            "kind=%d file=%s size=%llu text=%s\n",
            result.type,
            static_cast<unsigned long long>(fromUin),
            static_cast<unsigned long long>(toUin),
            static_cast<unsigned long long>(result.chatUin),
            static_cast<int>(result.mediaKind),
            result.fileName.empty() ? "-" : result.fileName.c_str(),
            static_cast<unsigned long long>(result.fileSize),
            result.text.empty() ? "-" : result.text.c_str());
    }
    return result;
}

std::vector<RecentChat> Session::parseInfoSyncPush(const Bytes &payload,
                                                   std::uint64_t selfUin)
{
    std::map<std::pair<int, std::uint64_t>, RecentChat> merged;
    auto merge = [&](RecentChat chat) {
        if (chat.uin == 0) return;
        auto &current = merged[{chat.type, chat.uin}];
        if (current.uin == 0) {
            current = std::move(chat);
            return;
        }
        current.lastSequence = std::max(current.lastSequence, chat.lastSequence);
        if (chat.unreadCount >= current.unreadCount) {
            current.unreadCount = chat.unreadCount;
        }
        if (chat.muteKnown) {
            current.muted = chat.muted;
            current.muteKnown = true;
        }
        if (chat.lastActivity >= current.lastActivity) {
            current.lastActivity = chat.lastActivity;
            if (!chat.lastText.empty()) current.lastText = std::move(chat.lastText);
        }
        current.syncedMessages.insert(current.syncedMessages.end(),
            std::make_move_iterator(chat.syncedMessages.begin()),
            std::make_move_iterator(chat.syncedMessages.end()));
        if (current.name.empty() && !chat.name.empty()) current.name = chat.name;
    };

    for (const auto &field : parseProtoFields(payload)) {
        if (field.number == 6 && field.wire == 2) {
            RecentChat chat;
            chat.type = 82;
            std::uint64_t groupSequence = 0;
            std::uint64_t readSequence = 0;
            std::uint64_t messageMask = 0;
            for (const auto &entry : parseProtoFields(field.data)) {
                if (entry.number == 1 && entry.wire == 0) chat.uin = entry.value;
                if (entry.number == 2 && entry.wire == 0) groupSequence = entry.value;
                if (entry.number == 3 && entry.wire == 0) readSequence = entry.value;
                if (entry.number == 4 && entry.wire == 0) messageMask = entry.value;
                if (entry.number == 5 && entry.wire == 0) {
                    chat.lastActivity = static_cast<std::int64_t>(entry.value);
                }
                if (entry.number == 8 && entry.wire == 0) {
                    chat.lastActivity = static_cast<std::int64_t>(entry.value);
                }
                if (entry.number == 9 && entry.wire == 2) {
                    chat.name.assign(entry.data.begin(), entry.data.end());
                }
            }
            chat.lastSequence = std::max(groupSequence, readSequence);
            chat.unreadCount = groupSequence > readSequence
                ? static_cast<int>(std::min<std::uint64_t>(
                      groupSequence - readSequence,
                      std::numeric_limits<int>::max()))
                : 0;
            chat.muted = (messageMask & 4U) != 0;
            chat.muteKnown = true;
            merge(std::move(chat));
        } else if (field.number == 7 && field.wire == 2) {
            for (const auto &notification : parseProtoFields(field.data)) {
                if (notification.number != 3 || notification.wire != 2) continue;
                RecentChat chat;
                chat.type = 82;
                for (const auto &entry : parseProtoFields(notification.data)) {
                    if (entry.number == 3 && entry.wire == 0) chat.uin = entry.value;
                    if (entry.number == 5 && entry.wire == 0) {
                        chat.lastSequence =
                            std::max(chat.lastSequence, entry.value);
                    }
                    if (entry.number == 8 && entry.wire == 0) {
                        chat.lastActivity = static_cast<std::int64_t>(entry.value);
                    }
                    if (entry.number == 6 && entry.wire == 2) {
                        BinaryWriter wrapper;
                        writeProtoMessage(wrapper, 1, entry.data);
                        const IncomingMessage message =
                            parseMessagePush(wrapper.data(), selfUin);
                        if (!message.text.empty()) chat.lastText = message.text;
                        else if (message.reply) chat.lastText = "[回复消息]";
                        if (!message.chatName.empty()) chat.name = message.chatName;
                        chat.lastSequence =
                            std::max(chat.lastSequence, message.sequence);
                        if (message.time > chat.lastActivity) {
                            chat.lastActivity = message.time;
                        }
                    }
                }
                merge(std::move(chat));
            }
        } else if (field.number == 8 && field.wire == 2) {
            for (const auto &notification : parseProtoFields(field.data)) {
                if (notification.number != 4 || notification.wire != 2) continue;
                RecentChat chat;
                chat.type = 166;
                chat.uin = readProtoUIntAt(notification.data, std::array{1}).value_or(0);
                auto peerUid = readProtoStringAt(notification.data, std::array{2});
                if (peerUid == std::to_string(chat.uin)) peerUid.clear();
                std::int64_t latestMessageTime = 0;
                for (const auto &entry : parseProtoFields(notification.data)) {
                    if (entry.number == 5 && entry.wire == 0) {
                        chat.lastActivity = static_cast<std::int64_t>(entry.value);
                    }
                    if (entry.number == 8 && entry.wire == 2) {
                        BinaryWriter wrapper;
                        writeProtoMessage(wrapper, 1, entry.data);
                        auto message = parseMessagePush(wrapper.data(), selfUin);
                        if ((message.text.empty() && !message.reply) || message.text == "[已删除]") continue;
                        if (message.temporary) {
                            if (!chat.uin) chat.uin = message.chatUin;
                            if (message.chatUin && message.chatUin != chat.uin
                                && !(message.outgoing && message.chatUin == selfUin)) continue;
                            if (!message.chatName.empty()) chat.name = message.chatName;
                            if (peerUid.empty() && message.chatUin == chat.uin)
                                peerUid = message.outgoing ? message.toUid : message.fromUid;
                        }
                        chat.lastActivity = std::max(chat.lastActivity, message.time);
                        if (message.time >= latestMessageTime) {
                            latestMessageTime = message.time;
                            chat.lastText.clear();
                            if (!message.text.empty()) chat.lastText = message.text;
                            else if (message.reply) chat.lastText = "[回复消息]";
                            chat.lastSequence = message.sequence;
                        }
                        if (message.type == 166 && message.fromUin != 0
                            && (message.temporary || message.mediaKind == MediaKind::Voice)) {
                            chat.syncedMessages.push_back(std::move(message));
                        }
                    }
                }
                for (auto &message : chat.syncedMessages) {
                    message.chatUin = chat.uin;
                    if (!peerUid.empty()) {
                        if (message.outgoing) message.toUid = peerUid;
                        else message.fromUid = peerUid;
                    }
                }
                merge(std::move(chat));
            }
        }
    }

    std::vector<RecentChat> result;
    result.reserve(merged.size());
    for (auto &[key, chat] : merged) {
        (void)key;
        if (chat.uin != 0) result.push_back(std::move(chat));
    }
    std::stable_sort(result.begin(), result.end(),
                     [](const RecentChat &left, const RecentChat &right) {
                         return left.lastActivity > right.lastActivity;
                     });
    return result;
}

std::vector<PinnedChat> Session::parseInfoSyncPinned(const Bytes &payload)
{
    std::vector<PinnedChat> result;
    for (const auto &field : parseProtoFields(payload)) {
        if (field.number != 12 || field.wire != 2) continue;
        for (const auto &entry : parseProtoFields(field.data)) {
            PinnedChat chat;
            if ((entry.number == 1 || entry.number == 2)
                && entry.wire == 2) {
                chat.type = 166;
                for (const auto &value : parseProtoFields(entry.data)) {
                    if (value.number == 1 && value.wire == 2) {
                        chat.uid.assign(value.data.begin(), value.data.end());
                    } else if (value.number == 2 && value.wire == 0) {
                        chat.timestamp =
                            static_cast<std::int64_t>(value.value);
                    }
                }
            } else if (entry.number == 3 && entry.wire == 2) {
                chat.type = 82;
                for (const auto &value : parseProtoFields(entry.data)) {
                    if (value.number == 1 && value.wire == 0) {
                        chat.uin = value.value;
                    } else if (value.number == 2 && value.wire == 0) {
                        chat.timestamp =
                            static_cast<std::int64_t>(value.value);
                    }
                }
            }
            if ((chat.uin != 0 || !chat.uid.empty()) && chat.type != 0) {
                result.push_back(std::move(chat));
            }
        }
    }
    return result;
}

LoginResult parseLoginResponse(const Bytes &plain, SessionState &session)
{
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
            crypto::teaDecrypt(tgtgt->second, session.tgtgtKey);
        const auto innerTickets = parseTlvMap(decrypted);
        tickets.erase(tgtgt);
        for (const auto &[tag, value] : innerTickets) {
            tickets.insert_or_assign(tag, value);
        }
    }
    result.tickets = tickets;
    result.success = state == 0;
    if (result.success) {
        applyTickets(session, tickets);
        if (result.message.empty()) result.message = "登录成功";
    } else {
        if (result.message.empty()) {
            result.message = "QQ 登录失败，状态码 " + std::to_string(state);
        } else {
            result.message += "（状态码 " + std::to_string(state) + "）";
        }
    }
    return result;
}

Bytes parseCode2dResponse(const Bytes &plain, std::uint16_t expectedCommand,
                         const SessionState &state)
{
    BinaryReader envelope(plain);
    const auto returnCode = envelope.readU8();
    const auto encryptType = envelope.readU8();
    const auto length = envelope.readU16();
    const auto reservedLength = envelope.readU8();
    if (returnCode != 0) {
        throw std::runtime_error("code2d transport error " + std::to_string(returnCode));
    }
    if (length != envelope.remaining() || reservedLength > length) {
        throw std::runtime_error("invalid code2d transport length");
    }
    Bytes data = envelope.readBytes(length - reservedLength);
    if (encryptType == 1) {
        data = crypto::teaDecrypt(data, state.stKey);
    } else if (encryptType != 0) {
        throw std::runtime_error("unsupported code2d transport encryption");
    }

    BinaryReader reader(data);
    if (reader.readU8() != 2) throw std::runtime_error("invalid code2d header");
    if (reader.readU16() != data.size()) {
        throw std::runtime_error("invalid code2d packet length");
    }
    if (reader.readU16() != expectedCommand) {
        throw std::runtime_error("code2d response command mismatch");
    }
    reader.skip(21);
    (void)reader.readU8();
    (void)reader.readU16();
    (void)reader.readU16();
    (void)reader.readU32();
    (void)reader.readU64();
    Bytes payload = reader.readBytes(reader.remaining());
    if (payload.empty() || payload.back() != 3) {
        throw std::runtime_error("invalid code2d trailer");
    }
    payload.pop_back();
    return payload;
}

Bytes buildLoginRequest(const AppInfo &appInfo, const SessionState &state,
                        const PollResult &pollResult)
{
    if (pollResult.state != PollState::Confirmed || pollResult.uin == 0
        || pollResult.tgtgtKey.size() != 16 || pollResult.tempPassword.empty()
        || pollResult.noPicSig.empty()) {
        throw std::invalid_argument("incomplete confirmed QR login credentials");
    }
    if (state.uin != pollResult.uin || state.tgtgtKey != pollResult.tgtgtKey
        || state.a1 != pollResult.tempPassword) {
        throw std::invalid_argument("QR login credentials do not match session");
    }
    return buildWtPacket(appInfo, state, 0x0810,
                         buildLoginTlvs(appInfo, state, pollResult), kTeaMethodEcdhSt);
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
