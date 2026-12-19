#include "qqcrypto.h"
#include "qqhttp.h"
#include "qqpacket.h"
#include "qqqrcode.h"
#include "qqsign.h"
#include "qqwtlogin.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <zlib.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using Bytes = std::vector<std::uint8_t>;
using TlvMap = std::map<std::uint16_t, Bytes>;

void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

template <typename Action>
void requireThrows(Action action, const char *message)
{
    try {
        action();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error(message);
}

TlvMap readTlvs(qq::BinaryReader &reader)
{
    TlvMap result;
    const auto count = reader.readU16();
    for (unsigned i = 0; i < count; ++i) {
        const auto tag = reader.readU16();
        result.emplace(tag, reader.readLengthPrefixedU16());
    }
    return result;
}

Bytes writeTlvs(const TlvMap &tlvs)
{
    qq::BinaryWriter writer;
    writer.writeU16(static_cast<std::uint16_t>(tlvs.size()));
    for (const auto &[tag, value] : tlvs) {
        writer.writeU16(tag);
        writer.writeLengthPrefixedU16(value);
    }
    return writer.take();
}

void writeVarint(qq::BinaryWriter &writer, std::uint64_t value)
{
    while (value >= 0x80) {
        writer.writeU8(static_cast<std::uint8_t>(value | 0x80));
        value >>= 7;
    }
    writer.writeU8(static_cast<std::uint8_t>(value));
}

void writeProtoUInt(qq::BinaryWriter &writer, int field, std::uint64_t value)
{
    writeVarint(writer, static_cast<std::uint64_t>(field << 3));
    writeVarint(writer, value);
}

void writeProtoString(qq::BinaryWriter &writer, int field,
                      const std::string &value)
{
    writeVarint(writer, static_cast<std::uint64_t>((field << 3) | 2));
    writeVarint(writer, value.size());
    writer.writeString(value);
}

void writeProtoMessage(qq::BinaryWriter &writer, int field, const Bytes &value)
{
    writeVarint(writer, static_cast<std::uint64_t>((field << 3) | 2));
    writeVarint(writer, value.size());
    writer.writeBytes(value);
}

struct TestProtoField
{
    int number = 0;
    int wire = 0;
    std::uint64_t value = 0;
    Bytes data;
};

std::vector<TestProtoField> parseProto(const Bytes &data)
{
    std::vector<TestProtoField> result;
    std::size_t offset = 0;
    auto readVarint = [&]() {
        std::uint64_t value = 0;
        unsigned shift = 0;
        while (offset < data.size() && shift < 64) {
            const std::uint8_t byte = data[offset++];
            value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) return value;
            shift += 7;
        }
        throw std::runtime_error("truncated test protobuf");
    };
    while (offset < data.size()) {
        const std::uint64_t key = readVarint();
        TestProtoField field;
        field.number = static_cast<int>(key >> 3);
        field.wire = static_cast<int>(key & 7);
        if (field.wire == 0) {
            field.value = readVarint();
        } else if (field.wire == 2) {
            const std::uint64_t length = readVarint();
            require(length <= data.size() - offset,
                    "invalid test protobuf length");
            field.data.assign(data.begin() + offset,
                              data.begin() + offset + length);
            offset += static_cast<std::size_t>(length);
        } else {
            throw std::runtime_error(
                "unsupported test protobuf wire type " +
                std::to_string(field.wire) + " for field " +
                std::to_string(field.number));
        }
        result.push_back(std::move(field));
    }
    return result;
}

const TestProtoField &protoField(const std::vector<TestProtoField> &fields,
                                 int number, int wire)
{
    const auto iterator = std::find_if(
        fields.begin(), fields.end(), [number, wire](const TestProtoField &field) {
            return field.number == number && field.wire == wire;
        });
    if (iterator == fields.end()) {
        throw std::runtime_error("missing test protobuf field");
    }
    return *iterator;
}

Bytes messageCommon(std::uint64_t fromUin, std::uint64_t toUin,
                    std::uint64_t groupUin, int type,
                    const std::string &text, std::uint64_t time,
                    std::uint64_t sequence = 0)
{
    qq::BinaryWriter routing;
    writeProtoUInt(routing, 1, fromUin);
    if (groupUin != 0) {
        qq::BinaryWriter group;
        writeProtoUInt(group, 1, groupUin);
        writeProtoString(group, 7, "protocol group");
        writeProtoMessage(routing, 8, group.data());
    } else {
        writeProtoUInt(routing, 5, toUin);
    }

    qq::BinaryWriter content;
    writeProtoUInt(content, 1, static_cast<std::uint64_t>(type));
    if (sequence != 0) writeProtoUInt(content, 5, sequence);
    writeProtoUInt(content, 6, time);

    qq::BinaryWriter textMessage;
    writeProtoString(textMessage, 1, text);
    qq::BinaryWriter element;
    writeProtoMessage(element, 1, textMessage.data());
    qq::BinaryWriter richText;
    writeProtoMessage(richText, 2, element.data());
    qq::BinaryWriter body;
    writeProtoMessage(body, 1, richText.data());

    qq::BinaryWriter common;
    writeProtoMessage(common, 1, routing.data());
    writeProtoMessage(common, 2, content.data());
    writeProtoMessage(common, 3, body.data());
    return common.take();
}

Bytes messagePush(const Bytes &common)
{
    qq::BinaryWriter push;
    writeProtoMessage(push, 1, common);
    return push.take();
}

Bytes zlibCompressed(const std::string &text)
{
    uLongf size = compressBound(static_cast<uLong>(text.size()));
    Bytes result(size);
    require(compress2(result.data(), &size,
                      reinterpret_cast<const Bytef *>(text.data()),
                      static_cast<uLong>(text.size()), Z_BEST_SPEED) == Z_OK,
            "failed to compress test rich message");
    result.resize(size);
    return result;
}

Bytes richGroupMessage(std::uint64_t sender, std::uint64_t group,
                       std::uint64_t sequence, const Bytes &rich)
{
    const auto base = parseProto(messageCommon(sender, 0, group, 82, "",
                                               sequence, sequence));
    qq::BinaryWriter body;
    writeProtoMessage(body, 1, rich);
    qq::BinaryWriter common;
    writeProtoMessage(common, 1, protoField(base, 1, 2).data);
    writeProtoMessage(common, 2, protoField(base, 2, 2).data);
    writeProtoMessage(common, 3, body.data());
    return common.take();
}

void addRichElement(qq::BinaryWriter &rich, int type, const Bytes &payload)
{
    qq::BinaryWriter elem;
    writeProtoMessage(elem, type, payload);
    writeProtoMessage(rich, 2, elem.data());
}

void addCommonElement(qq::BinaryWriter &rich, int service, int business,
                      const Bytes &payload)
{
    qq::BinaryWriter common;
    writeProtoUInt(common, 1, service);
    writeProtoMessage(common, 2, payload);
    writeProtoUInt(common, 3, business);
    addRichElement(rich, 53, common.data());
}

Bytes decryptRequest(const Bytes &request, const qq::wtlogin::SessionState &state,
                     std::uint16_t command)
{
    qq::BinaryReader reader(request);
    require(reader.readU8() == 2, "WTLogin packet header mismatch");
    require(reader.readU16() == request.size(), "WTLogin packet length mismatch");
    require(reader.readU16() == 8001, "WTLogin packet version mismatch");
    require(reader.readU16() == command, "WTLogin command mismatch");
    reader.skip(2 + 4 + 1 + 1 + 4);
    require(reader.readU8() == 19, "WTLogin SSO version mismatch");
    reader.skip(2);
    require(reader.readU16() == 13172, "WTLogin client protocol version mismatch");
    reader.skip(4 + 1 + 1 + 16 + 2);
    require(reader.readLengthPrefixedU16() == state.keyPair.compressedPublicKey,
            "WTLogin ECDH public key mismatch");
    auto encrypted = reader.readBytes(reader.remaining() - 1);
    require(reader.readU8() == 3, "WTLogin packet trailer mismatch");
    return qq::crypto::teaDecrypt(encrypted, state.shareKey);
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
    require(app.appClientVersion == 13172, "app client version mismatch");
    require(app.platformAppId == 537404088, "Linux platform app id mismatch");
    require(app.subAppId == app.platformAppId, "login application IDs differ");
    qq::wtlogin::SessionState state;
    state.guid = qq::crypto::randomBytes(16);
    state.randomKey = qq::crypto::randomBytes(16);
    state.keyPair = qq::crypto::generateSecp192K1();
    state.shareKey = qq::crypto::randomBytes(16);
    state.deviceName = "linux";

    const auto request = qq::wtlogin::buildQrRequest(app, state);
    const auto inner = decryptRequest(request, state, 0x0812);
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
    const auto fields = readTlvs(tlvReader);
    require(fields.size() == 7, "QR TLV count mismatch");
    require(tlvReader.readU8() == 3 && tlvReader.remaining() == 0,
            "QR body trailer mismatch");
    require(hex(fields.at(0x1d)) == "0000007ffc0000000000",
            "QR capability field layout mismatch");
    qq::BinaryReader appInfo(fields.at(0x16));
    require(appInfo.readU32() == 0 && appInfo.readU32() == 1600001615
                && appInfo.readU32() == 537404088,
            "QR application identity mismatch");
    require(fields.at(0x33) == state.guid, "QR device GUID mismatch");
    require(hex(fields.at(0x35)) == "00000013"
                && fields.at(0x35) == fields.at(0x66),
            "QR protocol metadata mismatch");
    require(fields.at(0xd1)
                == std::vector<std::uint8_t>({
                    0x0a, 0x0e, 0x0a, 0x05, 'L', 'i', 'n', 'u', 'x',
                    0x12, 0x05, 'l', 'i', 'n', 'u', 'x',
                    0x22, 0x02, 0x30, 0x01,
                }),
            "QR extension metadata mismatch");
}

void testLoginRequest()
{
    qq::wtlogin::Session session;
    const auto &app = session.appInfo();
    auto state = session.state();
    qq::wtlogin::PollResult poll;
    poll.state = qq::wtlogin::PollState::Confirmed;
    poll.uin = 123456789;
    poll.tgtgtKey.assign(16, 0x12);
    poll.tempPassword.assign(32, 0x34);
    poll.noPicSig.assign(24, 0x56);
    state.uin = poll.uin;
    state.tgtgtKey = poll.tgtgtKey;
    state.a1 = poll.tempPassword;

    const auto request = qq::wtlogin::buildLoginRequest(app, state, poll);
    const auto plain = decryptRequest(request, state, 0x0810);
    qq::BinaryReader reader(plain);
    require(reader.readU16() == 9, "QR login subcommand mismatch");
    const auto fields = readTlvs(reader);
    require(fields.size() == 15 && reader.remaining() == 0,
            "QR login TLV count mismatch");
    require(fields.at(0x106) == poll.tempPassword, "QR A1 ticket mismatch");
    require(fields.at(0x16a) == poll.noPicSig, "QR authorization ticket mismatch");
    require(hex(fields.at(0x116)) == "0000b7fffc0000000000",
            "login capability bitmap mismatch");
    qq::BinaryReader application(fields.at(0x100));
    require(application.readU16() == 0 && application.readU32() == 5
                && application.readU32() == 1600001615
                && application.readU32() == 537404088
                && application.readU32() == 13172
                && application.readU32() == 169742560
                && application.remaining() == 0,
            "login application fields mismatch");
    const auto device = qq::crypto::teaDecrypt(fields.at(0x144), poll.tgtgtKey);
    qq::BinaryReader deviceReader(device);
    const auto deviceFields = readTlvs(deviceReader);
    require(deviceFields.size() == 4 && deviceReader.remaining() == 0,
            "encrypted device TLVs mismatch");
    require(deviceFields.at(0x16e) == Bytes(state.deviceName.begin(), state.deviceName.end()),
            "encrypted device name mismatch");

    poll.state = qq::wtlogin::PollState::WaitingForConfirm;
    requireThrows([&] { session.finishLogin(poll); },
                  "unconfirmed QR login was accepted");
    require(session.state().uin == 0 && session.state().a1.empty(),
            "rejected QR login changed the session");
    poll.state = qq::wtlogin::PollState::Confirmed;
    poll.tgtgtKey.clear();
    requireThrows([&] { qq::wtlogin::buildLoginRequest(app, state, poll); },
                  "missing QR key was accepted");
    poll.tgtgtKey = state.tgtgtKey;
    poll.tempPassword.clear();
    requireThrows([&] { qq::wtlogin::buildLoginRequest(app, state, poll); },
                  "missing QR A1 ticket was accepted");
    poll.tempPassword = state.a1;
    poll.noPicSig.clear();
    requireThrows([&] { qq::wtlogin::buildLoginRequest(app, state, poll); },
                  "missing QR authorization ticket was accepted");
}

void testFavoriteFaces()
{
    using namespace qq::wtlogin;
    const auto request = parseProto(buildFavoriteFacesRequest(12345, AppInfo{}));
    require(protoField(request, 2, 0).value == 12345 && protoField(request, 3, 0).value == 1
                && protoField(request, 6, 0).value == 1, "favorite list request mismatch");
    auto platform = parseProto(protoField(request, 1, 2).data);
    require(protoField(platform, 1, 0).value == 1 && !protoField(platform, 3, 2).data.empty(),
            "desktop platform missing");
    requireThrows([] { buildFavoriteFacesRequest(0, AppInfo{}); }, "anonymous favorites allowed");
    qq::BinaryWriter info, response;
    writeProtoString(info, 1, "two/three");
    writeProtoString(info, 1, "removed");
    writeProtoString(info, 1, "one");
    writeProtoString(info, 1, "two/three");
    writeProtoString(info, 1, "newest");
    writeProtoString(info, 2, "removed");
    writeProtoString(info, 3, "qq_expression");
    writeProtoUInt(response, 1, 0);
    writeProtoUInt(response, 3, 1);
    writeProtoMessage(response, 4, info.data());
    const auto files = parseFavoriteFaces(response.data(), 12345);
    require(files == std::vector<std::string>{"https://p.qpic.cn/qq_expression/12345/newest/0",
        "https://p.qpic.cn/qq_expression/12345/two%2Fthree/0",
        "https://p.qpic.cn/qq_expression/12345/one/0"}, "favorite CDN or ordering mismatch");
    require(parseFavoriteFaces({34,0},12345).empty(), "empty favorites treated as failure");
    requireThrows([] { parseFavoriteFaces({8,1,34,0},12345); }, "server error treated as empty");
    requireThrows([] { parseFavoriteFaces({8,0},12345); }, "missing favorites treated as empty");
    requireThrows([] { parseFavoriteFaces({34,2,10},12345); }, "truncated favorites accepted");
}

void testGroupStatus()
{
    using qq::wtlogin::Session;
    auto response = [](std::uint64_t mute, int result = 0) {
        qq::BinaryWriter info, item, body, envelope;
        writeProtoUInt(info, 1, 99);
        writeProtoUInt(info, 6, 345);
        writeProtoUInt(info, 45, mute);
        writeProtoUInt(info, 46, 123); // Individual restrictions are not a group-wide mute.
        writeProtoUInt(item, 1, 1234);
        writeProtoUInt(item, 2, result);
        writeProtoMessage(item, 3, info.data());
        writeProtoMessage(body, 1, item.data());
        writeProtoMessage(envelope, 4, body.data());
        return envelope.take();
    };
    const auto muted = Session::parseGroupStatus(response(0xffffffff), 1234);
    require(muted.allMuted && muted.members == 345 && muted.readOnly(100, 0), "missing group mute");
    require(!muted.readOnly(99, 0) && !muted.readOnly(100, 1) && !muted.readOnly(101, 2),
            "group manager blocked");
    require(!Session::parseGroupStatus(response(0), 1234).readOnly(100, 0), "unmute ignored");
    requireThrows([&] { Session::parseGroupStatus(response(1), 999); }, "wrong group accepted");
    requireThrows([&] { Session::parseGroupStatus(response(0, 1), 1234); }, "error accepted as unmute");
}

void testConnectionLifecycle()
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    require(listener >= 0 && ::bind(listener, reinterpret_cast<sockaddr *>(&address), size) == 0
                && ::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size) == 0
                && ::listen(listener, 1) == 0, "local test listener failed");
    const auto port = ntohs(address.sin_port);
    const Bytes key(16, 42);
    auto connectLocal = [&](qq::wtlogin::Session &session) {
        session.state().uin = 123;
        session.state().d2 = {1};
        session.state().d2Key = key;
        require(session.connect("127.0.0.1", port, 500), "local connect failed");
        const int peer = ::accept(listener, nullptr, nullptr);
        require(peer >= 0, "local accept failed");
        return peer;
    };
    auto push = [&](int peer, const std::string &command, const Bytes &payload) {
        qq::BinaryWriter body;
        body.writeU32(32 + command.size());
        body.writeU32(999);
        body.writeU32(0);
        body.writeU32(4);
        body.writeU32(4 + command.size());
        body.writeString(command);
        body.writeU32(4);
        body.writeU32(0);
        body.writeU32(4);
        body.writeU32(4 + payload.size());
        body.writeBytes(payload);
        qq::BinaryWriter frame;
        frame.writeU32(0);
        frame.writeU32(12);
        frame.writeU8(1);
        frame.writeU8(0);
        frame.writeU32(4);
        frame.writeBytes(qq::crypto::teaEncrypt(body.data(), key));
        frame.patchU32(0, frame.data().size());
        require(::send(peer, frame.data().data(), frame.data().size(), MSG_NOSIGNAL)
                    == static_cast<ssize_t>(frame.data().size()), "local send failed");
    };
    qq::wtlogin::Session session;
    int peer = connectLocal(session);
    std::string command;
    Bytes data;
    auto poll = [&] { return session.pollService(500, command, data, -1); };
    require(!session.pollService(0, command, data, -1) && session.isOpen(), "idle disconnect");
    ::close(peer);
    requireThrows(poll, "EOF ignored");
    require(!session.isOpen() && !session.kicked(), "EOF must allow reconnect");
    peer = connectLocal(session);
    push(peer, "trpc.msg.olpush.OlPushService.MsgPush", {42});
    push(peer, "trpc.qq_new_tech.status_svc.StatusService.SsoHeartBeat", {24, 45});
    require(session.heartbeatSeconds() == 45, "heartbeat interval ignored");
    require(poll() && data == Bytes{42}, "heartbeat swallowed incoming message");
    push(peer, "Faceroam.OpReq", {34, 5, 10, 3, 'a', 'b', 'c'});
    require(session.fetchFavoriteFaces() == std::vector<std::string>{"https://p.qpic.cn/qq_expression/123/abc/0"},
            "favorite service did not use current authenticated session");
    auto nicknameResponse = [](std::uint64_t uin, int result) {
        qq::BinaryWriter entry, properties, profile, body, envelope;
        writeProtoUInt(entry, 1, 20002);
        writeProtoString(entry, 2, "  小夏  ");
        writeProtoMessage(properties, 2, entry.data());
        writeProtoMessage(profile, 2, properties.data());
        writeProtoUInt(profile, 3, uin);
        writeProtoMessage(body, 1, profile.data());
        writeProtoUInt(envelope, 3, result);
        writeProtoMessage(envelope, 4, body.data());
        return envelope.take();
    };
    push(peer, "OidbSvcTrpcTcp.0xfe1_2", nicknameResponse(333, 0));
    require(session.fetchNickname(333) == "小夏", "missing temporary nickname");
    push(peer, "OidbSvcTrpcTcp.0xfe1_2", nicknameResponse(444, 0));
    require(session.fetchNickname(333).empty(), "wrong account nickname accepted");
    push(peer, "OidbSvcTrpcTcp.0xfe1_2", nicknameResponse(333, 1));
    require(session.fetchNickname(333).empty(), "rejected nickname applied");
    auto memberPage = [](std::uint64_t group, int role, const Bytes &next) {
        qq::BinaryWriter identity, card, member, body, response;
        writeProtoUInt(identity, 4, 456);
        writeProtoMessage(member, 1, identity.data());
        writeProtoString(member, 10, "昵称");
        writeProtoString(card, 2, "群名片");
        writeProtoMessage(member, 11, card.data());
        writeProtoString(member, 17, "专属头衔");
        writeProtoUInt(member, 107, role);
        writeProtoUInt(body, 1, group);
        writeProtoMessage(body, 2, member.data());
        if (!next.empty()) writeProtoMessage(body, 15, next);
        writeProtoMessage(response, 4, body.data());
        return response.take();
    };
    Bytes cursor;
    const std::string members = "OidbSvcTrpcTcp.0xfe7_3";
    push(peer, members, memberPage(999, 2, {3, 4}));
    auto page = session.fetchGroupMemberPage(999, cursor);
    require(page.size() == 1 && page.front().uin == 456 && page.front().permission == 2
                && page.front().name == "群名片" && page.front().title == "专属头衔"
                && cursor == Bytes({3, 4}), "group title, card, permission or cursor missing");
    push(peer, members, memberPage(999, 1, {}));
    page = session.fetchGroupMemberPage(999, cursor);
    require(page.front().permission == 1 && cursor.empty(), "owner or final page missing");
    push(peer, members, memberPage(123, 2, {}));
    requireThrows([&] { session.fetchGroupMemberPage(999, cursor); }, "foreign group accepted");
    const std::string kick = "trpc.qq_new_tech.status_svc.StatusService.KickNT";
    push(peer, kick, {});
    requireThrows([&] { session.heartbeatSeconds(); }, "synchronous kick ignored");
    require(session.kicked() && !session.isOpen() && !session.connect("127.0.0.1", port, 500),
            "kicked connection was reused");
    ::close(peer);
    qq::wtlogin::Session idle;
    peer = connectLocal(idle);
    push(peer, kick, {});
    requireThrows([&] { idle.pollService(500, command, data, -1); }, "idle kick ignored");
    require(idle.kicked() && !idle.isOpen(), "idle kick not terminal");
    ::close(peer);
    ::close(listener);
}

void testServiceRequest()
{
    qq::wtlogin::Session session;
    auto state = session.state();
    state.guid.assign(16, 0x12);
    state.connectionSequence = 1796106582;
    const Bytes payload{1, 2, 3};
    for (const auto &uid : {std::string(), std::string("u_test1234")}) {
        state.uid = uid;
        const auto frame = qq::wtlogin::buildServiceRequest(
            session.appInfo(), state, "wtlogin.trans_emp", payload, 12345);
        qq::BinaryReader reader(frame);
        require(reader.readU32() == frame.size() && reader.readU32() == 12
                    && reader.readU8() == 2 && reader.readU32() == 4
                    && reader.readU8() == 0,
                "service request envelope mismatch");
        const auto uinLength = reader.readU32();
        require(reader.readString(uinLength - 4) == "0",
                "service request UIN mismatch");
        const auto plain = qq::crypto::teaDecrypt(
            reader.readBytes(reader.remaining()), Bytes(16, 0));
        qq::BinaryReader sso(plain);
        const auto headLength = sso.readU32();
        const auto head = sso.readBytes(headLength - 4);
        qq::BinaryReader header(head);
        require(header.readU32() == 12345 && header.readU32() == 537404088
                    && header.readU32() == 2052,
                "SSO request identifiers mismatch");
        require(hex(header.readBytes(12)) == "000000000000000000000300",
                "SSO fixed metadata mismatch");
        require(header.readU32() == 4, "SSO empty A2 ticket mismatch");
        const auto commandLength = header.readU32();
        require(header.readString(commandLength - 4) == "wtlogin.trans_emp",
                "SSO command mismatch");
        require(header.readU32() == 4, "SSO empty cookie mismatch");
        const auto deviceLength = header.readU32();
        const auto machineId = header.readString(deviceLength - 4);
        require(machineId == hex(state.guid), "SSO device identifier mismatch");
        require(header.readU32() == 4 && header.readU16() == 2,
                "SSO fixed fields mismatch");
        const auto reservedLength = header.readU32();
        const auto reserved = header.readBytes(reservedLength - 4);
        require(header.remaining() == 0, "SSO header has trailing data");
        qq::BinaryReader extension(reserved);
        require(extension.readU8() == 0x62
                    && extension.readLengthPrefixedU8() == Bytes(machineId.begin(), machineId.end()),
                "SSO QIMEI differs from device identifier");
        require(extension.readU8() == 0x6a
                    && extension.readLengthPrefixedU8() == Bytes{0},
                "SSO environment metadata mismatch");
        require(extension.readU8() == 0x7a, "SSO trace field is missing");
        const auto trace = extension.readLengthPrefixedU8();
        require(std::string(trace.begin(), trace.end())
                    == "00-00000000000000000000000000000000-0000000000000000-00",
                "SSO prelogin trace metadata mismatch");
        if (!uid.empty()) {
            require(extension.readU8() == 0x82 && extension.readU8() == 1
                        && extension.readLengthPrefixedU8() == Bytes(uid.begin(), uid.end()),
                    "SSO UID metadata mismatch");
        }
        require(extension.readU8() == 0xba && extension.readU8() == 1,
                "SSO connection metadata is missing");
        const auto connection = extension.readLengthPrefixedU8();
        qq::BinaryReader connectionInfo(connection);
        require(connectionInfo.readU8() == 0x0a, "connection sequence key is missing");
        const auto key = connectionInfo.readLengthPrefixedU8();
        require(std::string(key.begin(), key.end()) == "client_conn_seq",
                "connection sequence key mismatch");
        require(connectionInfo.readU8() == 0x12, "connection sequence value is missing");
        const auto value = connectionInfo.readLengthPrefixedU8();
        require(std::string(value.begin(), value.end()) == "1796106582"
                    && connectionInfo.remaining() == 0,
                "connection sequence value mismatch");
        if (qq::security::signingAvailable()) {
            require(extension.readU8() == 0xc2 && extension.readU8() == 1,
                    "SSO security signature is missing");
            const auto secure = extension.readLengthPrefixedU8();
            qq::BinaryReader secureInfo(secure);
            require(secureInfo.readU8() == 0x0a, "SSO security signature tag mismatch");
            const auto sign = secureInfo.readLengthPrefixedU8();
            require(sign.size() == 48, "SSO security signature length mismatch");
            while (secureInfo.remaining() > 0) {
                const auto tag = secureInfo.readU8();
                require(tag == 0x12 || tag == 0x1a, "unknown SSO security signature field");
                secureInfo.readLengthPrefixedU8();
            }
        }
        require(extension.readU8() == 0xd0 && extension.readU8() == 1
                    && extension.readU8() == 101 && extension.remaining() == 0,
                "SSO NT core version mismatch");
        const auto payloadLength = sso.readU32();
        require(sso.readBytes(payloadLength - 4) == payload && sso.remaining() == 0,
                "SSO payload mismatch");
    }
}

void testSendMessagePayload()
{
    const auto mixed=qq::wtlogin::buildSendTextRequest(123456789,"u_peer","好[表情]",1,2,false,{}, {},{{3,14}});
    const auto packet=parseProto(mixed);
    const auto content=parseProto(protoField(packet,3,2).data);
    const auto elements=parseProto(protoField(content,1,2).data);
    require(elements.size()==2 && protoField(parseProto(protoField(parseProto(elements[1].data),2,2).data),1,0).value==14,"QQ face encoded as placeholder");
    requireThrows([]{qq::wtlogin::buildSendTextRequest(1,"u_peer","test",1,2,false,{}, {},{{1,14}});},"invalid face offset accepted");
    const auto direct = qq::wtlogin::buildSendTextRequest(
        123456789, "u_peer", "hello QQ", 9876543210ULL, 0x12345678U);
    const auto directFields = parseProto(direct);
    const auto &directRouting = protoField(directFields, 1, 2);
    const auto directRoutingFields = parseProto(directRouting.data);
    const auto &c2c = protoField(directRoutingFields, 1, 2);
    const auto c2cFields = parseProto(c2c.data);
    require(protoField(c2cFields, 1, 0).value == 123456789,
            "direct message peer UIN mismatch");
    require(protoField(c2cFields, 2, 2).data
                == Bytes({'u', '_', 'p', 'e', 'e', 'r'}),
            "direct message peer UID mismatch");
    require(protoField(directFields, 4, 0).value == 9876543210ULL,
            "direct message client sequence mismatch");
    require(protoField(directFields, 5, 0).value == 0x12345678U,
            "direct message random mismatch");

    const auto &body = protoField(directFields, 3, 2);
    const auto bodyFields = parseProto(body.data);
    const auto &richText = protoField(bodyFields, 1, 2);
    const auto richTextFields = parseProto(richText.data);
    const auto &element = protoField(richTextFields, 2, 2);
    const auto elementFields = parseProto(element.data);
    const auto &textMessage = protoField(elementFields, 1, 2);
    const auto textMessageFields = parseProto(textMessage.data);
    require(protoField(textMessageFields, 1, 2).data
                == Bytes({'h', 'e', 'l', 'l', 'o', ' ', 'Q', 'Q'}),
            "direct message text mismatch");

    const qq::ReplyQuote quote{55, 66, 77, "u_source", "source text"};
    const auto replied = qq::wtlogin::buildSendTextRequest(
        123456789, "u_peer", "reply text", 8, 9, false, quote);
    const auto repliedBody = parseProto(protoField(parseProto(replied), 3, 2).data);
    const auto repliedRich =
        parseProto(protoField(repliedBody, 1, 2).data);
    const auto replyElements = [&] {
        std::vector<Bytes> values;
        for (const auto &field : repliedRich) {
            if (field.number == 2 && field.wire == 2) values.push_back(field.data);
        }
        return values;
    }();
    require(replyElements.size() == 2, "reply message elements are missing");
    const auto source = parseProto(protoField(parseProto(replyElements.front()), 45, 2).data);
    require(protoField(source, 1, 0).value == 55
                && protoField(source, 2, 0).value == 66,
            "reply source sequence or sender mismatch");
    const auto replyReserve = parseProto(protoField(source, 8, 2).data);
    require(protoField(replyReserve, 3, 0).value == 77
                && protoField(replyReserve, 6, 2).data
                    == Bytes({'u', '_', 's', 'o', 'u', 'r', 'c', 'e'}),
            "reply source ID or UID mismatch");

    const auto group = qq::wtlogin::buildSendTextRequest(
        987654321, "", "group text", 111, 222, true);
    const auto groupFields = parseProto(group);
    const auto &groupRouting = protoField(groupFields, 1, 2);
    const auto groupRoutingFields = parseProto(groupRouting.data);
    const auto &groupRoute = protoField(groupRoutingFields, 2, 2);
    const auto groupRouteFields = parseProto(groupRoute.data);
    require(protoField(groupRouteFields, 1, 0).value == 987654321,
            "group message UIN mismatch");
    const auto mentioned = qq::wtlogin::buildSendTextRequest(
        987654321, "", "@小明 你好", 112, 223, true, std::nullopt,
        {qq::MentionTarget{123456, "u_xiaoming", "小明"}});
    const auto mentionBody =
        parseProto(protoField(parseProto(mentioned), 3, 2).data);
    const auto mentionRich =
        parseProto(protoField(mentionBody, 1, 2).data);
    std::vector<Bytes> mentionElements;
    for (const auto &field : mentionRich) {
        if (field.number == 2 && field.wire == 2) {
            mentionElements.push_back(field.data);
        }
    }
    require(mentionElements.size() == 2,
            "mention message did not split into At and text elements");
    const auto atElement = parseProto(mentionElements.front());
    require(atElement.size() == 1 && atElement.front().number == 1,
            "mention must be wrapped in Elem.Text");
    const auto at = parseProto(protoField(atElement, 1, 2).data);
    require(protoField(at, 1, 2).data
                == Bytes({'@', 0xe5, 0xb0, 0x8f, 0xe6, 0x98, 0x8e}),
            "mention display text mismatch");
    const auto attributes = protoField(at, 3, 2).data;
    require(attributes.size() == 13
                && attributes[1] == 1 && attributes[5] == 3
                && attributes[7] == 0 && attributes[8] == 0x01
                && attributes[9] == 0xe2 && attributes[10] == 0x40,
            "legacy mention target UIN mismatch");
    const auto atInfo = parseProto(protoField(at, 12, 2).data);
    require(protoField(atInfo, 3, 0).value == 2
                && protoField(atInfo, 4, 0).value == 0
                && protoField(atInfo, 9, 2).data
                    == Bytes({'u', '_', 'x', 'i', 'a', 'o', 'm', 'i', 'n', 'g'}),
            "NT mention target mismatch");
    const auto everyone = qq::wtlogin::buildSendTextRequest(
        987654321, "", "@全体成员 集合", 113, 224, true, std::nullopt,
        {qq::MentionTarget{0, "", "全体成员"}});
    const auto everyoneBody =
        parseProto(protoField(parseProto(everyone), 3, 2).data);
    const auto everyoneRich =
        parseProto(protoField(everyoneBody, 1, 2).data);
    const auto everyoneElement = parseProto(
        protoField(everyoneRich, 2, 2).data);
    require(everyoneElement.size() == 1 && everyoneElement.front().number == 1,
            "@all must be wrapped in Elem.Text");
    const auto everyoneText =
        parseProto(protoField(everyoneElement, 1, 2).data);
    const auto everyoneAt =
        parseProto(protoField(everyoneText, 12, 2).data);
    require(protoField(everyoneAt, 3, 0).value == 1
                && protoField(everyoneAt, 4, 0).value == 0
                && protoField(everyoneText, 3, 2).data[6] == 1,
            "@all mention type mismatch");
    std::string assembled;
    for (const auto &element : mentionElements) {
        const auto fields = parseProto(element);
        require(fields.size() == 1 && fields.front().number == 1,
                "text and mentions must use the same Elem.Text wrapper");
        const auto textMessage = parseProto(protoField(fields, 1, 2).data);
        const auto &text = protoField(textMessage, 1, 2).data;
        assembled.append(text.begin(), text.end());
    }
    require(assembled == "@小明 你好", "text around mention mismatch");

    const std::vector<qq::MentionTarget> targets{
        {123456, "u_xiaoming", "小明"},
        {654321, "u_emoji", "猫🍨"},
        {0, "", "全体成员"},
    };
    for (const auto &text : {
             std::string("@小明"),
             std::string("你好 @小明，\n@猫🍨 你好 @小明"),
             std::string("@全体成员 集合"),
             std::string("hello @someone@example.test"),
         }) {
        for (const auto &reply : {
                 std::optional<qq::ReplyQuote>{},
                 std::optional<qq::ReplyQuote>{quote},
             }) {
            const auto request = qq::wtlogin::buildSendTextRequest(
                987654321, "", text, 114, 225, true, reply, targets);
            const auto requestBody =
                parseProto(protoField(parseProto(request), 3, 2).data);
            const auto &rich = protoField(requestBody, 1, 2).data;
            const auto decoded = qq::wtlogin::Session::parseMessagePush(
                messagePush(richGroupMessage(100, 987654321, 114, rich)),
                200);
            require(decoded.text == text,
                    "sent mentions must round trip through the message parser");
            require(decoded.reply.has_value() == reply.has_value(),
                    "mention encoding must preserve reply elements");
            for (const auto &field : parseProto(rich)) {
                if (field.number != 2 || field.wire != 2) continue;
                const auto outer = parseProto(field.data);
                if (outer.front().number != 1) continue;
                const auto inner = parseProto(outer.front().data);
                const auto &label = protoField(inner, 1, 2).data;
                if (std::string(label.begin(), label.end()) != "@猫🍨") continue;
                const auto &attr = protoField(inner, 3, 2).data;
                require(attr[4] == 0 && attr[5] == 4,
                        "mention length must count UTF-16 units for emoji");
            }
        }
    }
    requireThrows(
        [] {
            qq::wtlogin::buildSendTextRequest(0, "u_peer", "x", 1, 2);
        },
        "empty direct message peer was accepted");
}

void testMessagePushParsing()
{
    constexpr std::uint64_t selfUin = 1178878128;
    constexpr std::uint64_t friendUin = 876115377;
    constexpr std::uint64_t groupUin = 710443830;
    constexpr std::uint64_t time = 1796114200;

    const auto incoming = qq::wtlogin::Session::parseMessagePush(
        messagePush(messageCommon(friendUin, selfUin, 0, 166,
                                  "incoming text", time, 700)),
        selfUin);
    require(incoming.type == 166 && incoming.chatUin == friendUin
                && incoming.fromUin == friendUin && incoming.time == time
                && incoming.sequence == 700
                && incoming.text == "incoming text" && !incoming.outgoing,
            "incoming direct message push was parsed incorrectly");

    const auto outgoing = qq::wtlogin::Session::parseMessagePush(
        messagePush(messageCommon(selfUin, friendUin, 0, 166,
                                  "outgoing text", time, 701)),
        selfUin);
    require(outgoing.chatUin == friendUin && outgoing.outgoing
                && outgoing.sequence == 701,
            "outgoing direct message push was parsed incorrectly");

    const auto group = qq::wtlogin::Session::parseMessagePush(
        messagePush(messageCommon(friendUin, 0, groupUin, 82,
                                  "group text", time, 702)),
        selfUin);
    require(group.type == 82 && group.chatUin == groupUin
                && group.chatName == "protocol group"
                && group.sequence == 702
                && group.text == "group text" && !group.outgoing,
            "group message push was parsed incorrectly");

    const auto ownGroup = qq::wtlogin::Session::parseMessagePush(
        messagePush(messageCommon(selfUin, 0, groupUin, 82,
                                  "own group text", time, 703)),
        selfUin);
    require(ownGroup.chatUin == groupUin && ownGroup.outgoing
                && ownGroup.text == "own group text",
            "own group message was not marked outgoing");
}

void testTemporaryChat()
{
    using qq::wtlogin::Session;
    constexpr std::uint64_t self = 123, peer = 456;
    auto record = [](int type, bool outgoing, bool missingTo) {
        qq::BinaryWriter routing, common, source;
        writeProtoUInt(routing, 1, outgoing ? self : peer);
        writeProtoString(routing, 2, outgoing ? "u_self" : "u_peer");
        if (!missingTo) {
            writeProtoUInt(routing, 5, outgoing ? peer : self);
            writeProtoString(routing, 6, outgoing ? "u_peer" : "u_self");
        }
        writeProtoUInt(source, 1, 2);
        writeProtoUInt(source, 4, 9999);
        writeProtoString(source, 6, outgoing ? "我的昵称" : "临时联系人");
        writeProtoMessage(routing, 7, source.data());
        writeProtoMessage(common, 1, routing.data());
        const auto base = parseProto(messageCommon(peer, self, 0, type,
            outgoing ? "sent" : "received", outgoing ? 601 : 600, outgoing ? 42 : 41));
        for (int field : {2, 3}) writeProtoMessage(common, field, protoField(base, field, 2).data);
        return common.take();
    };
    for (int type : {140, 141}) {
        auto incoming = Session::parseMessagePush(messagePush(record(type, false, false)), self);
        require(incoming.temporary && incoming.type == 166 && incoming.chatUin == peer
                    && incoming.fromUid == "u_peer" && incoming.chatName == "临时联系人"
                    && incoming.text == "received" && !incoming.outgoing, "incoming temporary chat lost");
        auto outgoing = Session::parseMessagePush(messagePush(record(type, true, false)), self);
        require(outgoing.temporary && outgoing.outgoing && outgoing.chatUin == peer
                    && outgoing.toUid == "u_peer" && outgoing.chatName.empty(), "temporary echo misrouted");
    }
    qq::BinaryWriter batch, notifications, sync, history;
    writeProtoUInt(batch, 1, peer);
    writeProtoString(batch, 2, "u_peer");
    writeProtoMessage(batch, 8, record(141, false, false));
    writeProtoMessage(batch, 8, record(141, true, true));
    writeProtoMessage(notifications, 4, batch.data());
    writeProtoMessage(sync, 8, notifications.data());
    const auto chats = Session::parseInfoSyncPush(sync.data(), self);
    require(chats.size() == 1 && chats[0].uin == peer && chats[0].lastText == "sent"
                && chats[0].syncedMessages.size() == 2 && chats[0].syncedMessages[1].chatUin == peer
                && chats[0].syncedMessages[1].toUid == "u_peer", "temporary history sync lost");
    writeProtoMessage(history, 7, record(141, true, true));
    const auto page = qq::wtlogin::parseDirectHistoryResponse(history.data(), self, {800, 0}, peer);
    require(page.messages.size() == 1 && page.messages[0].chatUin == peer
                && page.messages[0].temporary, "temporary history not assigned to requested peer");
}

void testMixedRichText()
{
    qq::BinaryWriter rich;
    qq::BinaryWriter mention;
    writeProtoString(mention, 1, "@某人");
    writeProtoMessage(mention, 12, {0x18, 0x02});
    addRichElement(rich, 1, mention.data());
    qq::BinaryWriter body;
    writeProtoString(body, 1, " 你好\n请看");
    addRichElement(rich, 1, body.data());
    addRichElement(rich, 2, {}); // Face index zero is valid.
    qq::BinaryWriter modernFace;
    writeProtoUInt(modernFace, 1, 297);
    addCommonElement(rich, 33, 1, modernFace.data());
    qq::BinaryWriter bigFace;
    writeProtoUInt(bigFace, 3, 178);
    addCommonElement(rich, 37, 1, bigFace.data());
    qq::BinaryWriter tail;
    writeProtoString(tail, 1, "正文");
    addRichElement(rich, 1, tail.data());
    const auto message = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(100, 200, 42, rich.data())), 0);
    const std::string prefix = "@某人 你好\n请看";
    const auto faceSize = qq::facePlaceholder.size();
    require(message.text == prefix + "[表情][表情][表情]正文",
            "mention, text after it, and faces must preserve their wire order");
    require(message.faces == std::vector<qq::FaceSpan>{
                {prefix.size(), 0}, {prefix.size() + faceSize, 297},
                {prefix.size() + 2 * faceSize, 178}},
            "classic and NT face IDs must remain attached to their text positions");

    qq::BinaryWriter marketRich;
    qq::BinaryWriter market;
    writeProtoString(market, 1, "开心");
    writeProtoString(market, 4, std::string("\x12\x34", 2));
    addRichElement(marketRich, 6, market.data());
    const auto marketFace = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(100, 200, 43, marketRich.data())), 0);
    require(marketFace.mediaKind == qq::MediaKind::Sticker
                && marketFace.mediaOnly && marketFace.mediaAnimated
                && marketFace.text == "开心"
                && marketFace.mediaUrl ==
                    "https://gxh.vip.qq.com/club/item/parcel/item/12/1234/raw300.gif",
            "animated market face URL was not parsed");
}

void testReplyQuote()
{
    constexpr std::uint64_t author = 1234;
    constexpr std::uint64_t quoteSequence = 99;
    auto appendText = [](qq::BinaryWriter &rich, const std::string &text) {
        qq::BinaryWriter elem;
        writeProtoString(elem, 1, text);
        addRichElement(rich, 1, elem.data());
    };
    auto appendMention = [](qq::BinaryWriter &rich, const std::string &text,
                            std::uint32_t legacy, std::uint32_t target) {
        qq::BinaryWriter wire;
        writeProtoUInt(wire, 3, 2);
        if (target) writeProtoUInt(wire, 4, target);
        Bytes attr(13);
        for (int i = 0; i != 4; ++i) attr[7 + i] = (legacy >> (24 - 8 * i)) & 255;
        qq::BinaryWriter elem;
        writeProtoString(elem, 1, text);
        writeProtoMessage(elem, 3, attr);
        writeProtoMessage(elem, 12, wire.data());
        addRichElement(rich, 1, elem.data());
    };
    auto appendQuote = [&](qq::BinaryWriter &rich, bool includeContent) {
        qq::BinaryWriter quote;
        writeProtoUInt(quote, 1, quoteSequence);
        writeProtoUInt(quote, 2, author);
        qq::BinaryWriter reserve;
        writeProtoUInt(reserve, 2, 2);
        writeProtoUInt(reserve, 3, 777);
        writeProtoString(reserve, 6, "u_author");
        writeProtoMessage(quote, 8, reserve.data());
        if (includeContent) {
            qq::BinaryWriter text;
            writeProtoString(text, 1, "原消息\n第二行");
            qq::BinaryWriter elem;
            writeProtoMessage(elem, 1, text.data());
            writeProtoMessage(quote, 5, elem.data());
        }
        addRichElement(rich, 45, quote.data());
    };
    auto parse = [](const qq::BinaryWriter &rich) {
        return qq::wtlogin::Session::parseMessagePush(
            messagePush(richGroupMessage(200, 300, 100, rich.data())), 0);
    };
    for (const auto duplicateTarget : {std::uint32_t{0}, std::uint32_t{author}}) {
        qq::BinaryWriter rich;
        appendQuote(rich, true);
        addRichElement(rich, 37, {});
        addRichElement(rich, 9, {});
        appendMention(rich, "@被回复人", author, 0);
        appendText(rich, " ");
        appendMention(rich, "@被回复人", author, duplicateTarget);
        appendText(rich, " ");
        appendMention(rich, "@另一个人", 5678, 5678);
        appendText(rich, " 回复正文");
        const auto reply = parse(rich);
        require(reply.reply == qq::ReplyQuote{
                    quoteSequence, author, 777, "u_author", "原消息 第二行"},
                "quoted sender, sequence or preview was lost");
        require(reply.text == "@另一个人 回复正文",
                "reply compatibility mentions leaked, or an explicit mention was discarded");
    }

    qq::BinaryWriter onlyQuote;
    appendQuote(onlyQuote, false);
    appendMention(onlyQuote, "@被回复人", author, 0);
    appendText(onlyQuote, " \t");
    require(parse(onlyQuote).reply == qq::ReplyQuote{
                quoteSequence, author, 777, "u_author", ""}
                && parse(onlyQuote).text.empty(),
            "reply without a body should keep a quote instead of a phantom mention");
    appendMention(onlyQuote, "@被回复人", author, author);
    appendText(onlyQuote, " ");
    appendMention(onlyQuote, "@被回复人", author, author);
    appendText(onlyQuote, " 我另外提到你");
    require(parse(onlyQuote).text == "@被回复人 我另外提到你",
            "only the first repeated addressee belongs to the reply prefix");

    qq::BinaryWriter explicitOnly;
    appendQuote(explicitOnly, true);
    appendMention(explicitOnly, "@被回复人", author, author);
    appendText(explicitOnly, " 看这里");
    require(parse(explicitOnly).text == "@被回复人 看这里",
            "an ordinary mention must not be discarded without the auto-mention prefix");
}

void testGenericFiles()
{
    constexpr std::uint64_t selfUin = 100;
    constexpr std::uint64_t peerUin = 200;
    constexpr std::uint64_t groupUin = 300;
    constexpr std::uint64_t sequence = 321;
    const auto base = parseProto(messageCommon(
        peerUin, selfUin, 0, 166, "", sequence, sequence));

    qq::BinaryWriter file;
    writeProtoString(file, 3, "file-uuid");
    writeProtoMessage(file, 4, Bytes{0xde, 0xad, 0xbe, 0xef});
    writeProtoString(file, 5, "archive.7z");
    writeProtoUInt(file, 6, 123456789);
    writeProtoString(file, 11, "https://file.example.test/download/archive.7z?rkey=x");
    writeProtoString(file, 57, "file-id-crc");
    qq::BinaryWriter fileExtra;
    writeProtoMessage(fileExtra, 1, file.data());

    qq::BinaryWriter body;
    writeProtoMessage(body, 1, protoField(
        parseProto(protoField(base, 3, 2).data), 1, 2).data);
    writeProtoMessage(body, 2, fileExtra.data());
    qq::BinaryWriter common;
    writeProtoMessage(common, 1, protoField(base, 1, 2).data);
    writeProtoMessage(common, 2, protoField(base, 2, 2).data);
    writeProtoMessage(common, 3, body.data());
    const auto parsed = qq::wtlogin::Session::parseMessagePush(
        messagePush(common.take()), selfUin);
    require(parsed.mediaKind == qq::MediaKind::File && parsed.mediaOnly,
            "generic file content was not classified as a file");
    require(parsed.fileName == "archive.7z"
                && parsed.fileSize == 123456789
                && parsed.fileUuid == "file-uuid"
                && parsed.fileHash == "file-id-crc"
                && parsed.fileMd5 == "deadbeef"
                && parsed.mediaDownloadUrl
                    == "https://file.example.test/download/archive.7z?rkey=x",
            "generic file metadata or URL was lost");
    require(parsed.text == "[文件] archive.7z",
            "generic file fallback text is incorrect");

    qq::BinaryWriter transfer;
    writeProtoUInt(transfer, 1, peerUin);
    writeProtoString(transfer, 8, "u_peer");
    qq::BinaryWriter transferredRouting;
    writeProtoUInt(transferredRouting, 1, selfUin);
    writeProtoMessage(transferredRouting, 15, transfer.data());
    qq::BinaryWriter transferredContent;
    writeProtoUInt(transferredContent, 1, 529);
    writeProtoUInt(transferredContent, 5, sequence);
    writeProtoUInt(transferredContent, 6, sequence);
    qq::BinaryWriter transferredBody;
    writeProtoMessage(transferredBody, 2, fileExtra.data());
    qq::BinaryWriter transferredCommon;
    writeProtoMessage(transferredCommon, 1, transferredRouting.data());
    writeProtoMessage(transferredCommon, 2, transferredContent.data());
    writeProtoMessage(transferredCommon, 3, transferredBody.data());
    const auto transferred = qq::wtlogin::Session::parseMessagePush(
        messagePush(transferredCommon.take()), selfUin);
    require(transferred.type == 166 && transferred.chatUin == peerUin
                && transferred.outgoing
                && transferred.mediaKind == qq::MediaKind::File
                && transferred.fileName == "archive.7z",
            "type 529 C2C file routing was not normalized to private chat");

    qq::BinaryWriter imageFile;
    writeProtoString(imageFile, 3, "image-uuid");
    writeProtoString(imageFile, 5, "PHOTO.JPG");
    writeProtoUInt(imageFile, 6, 4096);
    writeProtoString(imageFile, 11, "https://file.example.test/photo.jpg");
    qq::BinaryWriter imageExtra;
    writeProtoMessage(imageExtra, 1, imageFile.data());
    qq::BinaryWriter imageBody;
    writeProtoMessage(imageBody, 2, imageExtra.data());
    qq::BinaryWriter imageCommon;
    writeProtoMessage(imageCommon, 1, protoField(base, 1, 2).data);
    writeProtoMessage(imageCommon, 2, protoField(base, 2, 2).data);
    writeProtoMessage(imageCommon, 3, imageBody.data());
    const auto image = qq::wtlogin::Session::parseMessagePush(
        messagePush(imageCommon.take()), selfUin);
    require(image.mediaKind == qq::MediaKind::Image
                && image.mediaUrl == "https://file.example.test/photo.jpg"
                && image.mediaDownloadUrl.empty(),
            "image file message did not use the image flow");

    qq::BinaryWriter groupInfo;
    writeProtoString(groupInfo, 2, "group-file-id");
    writeProtoUInt(groupInfo, 3, 987654321);
    writeProtoString(groupInfo, 4, "release.zip");
    writeProtoString(groupInfo, 8, "00112233445566778899aabbccddeeff");
    qq::BinaryWriter groupInner;
    writeProtoMessage(groupInner, 2, groupInfo.data());
    qq::BinaryWriter groupExtra;
    writeProtoString(groupExtra, 2, "release.zip");
    writeProtoMessage(groupExtra, 7, groupInner.data());
    Bytes transValue{0x01};
    transValue.push_back(static_cast<std::uint8_t>(
        (groupExtra.data().size() >> 8) & 0xff));
    transValue.push_back(static_cast<std::uint8_t>(
        groupExtra.data().size() & 0xff));
    transValue.insert(transValue.end(), groupExtra.data().begin(),
                      groupExtra.data().end());
    qq::BinaryWriter trans;
    writeProtoUInt(trans, 1, 24);
    writeProtoMessage(trans, 2, transValue);
    qq::BinaryWriter groupRich;
    addRichElement(groupRich, 5, trans.data());
    const auto groupFile = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(
            peerUin, groupUin, sequence, groupRich.data())), selfUin);
    require(groupFile.mediaKind == qq::MediaKind::File
                && groupFile.fileId == "group-file-id"
                && groupFile.fileName == "release.zip"
                && groupFile.fileSize == 987654321
                && groupFile.fileMd5
                    == "00112233445566778899aabbccddeeff",
            "group file element metadata was not parsed");
}

void testForwardedChatRecord()
{
    require(qq::http::headerValue(
                "HTTP/1.1 302 Found\r\nLoCaTiOn: https://cdn.test/MixedCase?sig=AbC123\r\n",
                "location") == "https://cdn.test/MixedCase?sig=AbC123",
            "image redirect changed the signed URL's case");
    require(qq::http::headerValue("HTTP/1.1 200 OK\r\nX-Location: wrong\r\n",
                                  "Location").empty(),
            "image redirect accepted an unrelated header");
    require(qq::http::replaceQueryParameter(
                "https://cdn.test/download?fileid=AbC&rkey=old&spec=198#part",
                "rkey", "&rkey=NeW")
                == "https://cdn.test/download?fileid=AbC&spec=198&rkey=NeW#part",
            "media refresh must replace an expired key");
    qq::wtlogin::IncomingMessage missingContext;
    missingContext.mediaKind = qq::MediaKind::Image;
    const auto groupContext = qq::wtlogin::withForwardMediaContext(
        missingContext, 1234, 82, {});
    require(groupContext.type == 82 && groupContext.chatUin == 1234,
            "forwarded image lost its group media context");
    const auto friendContext = qq::wtlogin::withForwardMediaContext(
        missingContext, 5678, 166, "peer");
    require(friendContext.type == 166 && friendContext.chatUin == 5678
                && friendContext.fromUid == "peer",
            "forwarded image lost its friend media context");
    missingContext.outgoing = true;
    const auto outgoingContext = qq::wtlogin::withForwardMediaContext(
        missingContext, 5678, 166, "peer");
    require(outgoingContext.toUid == "peer",
            "forwarded outgoing image lost its recipient UID");
    missingContext.type = 82;
    missingContext.chatUin = 9999;
    const auto originalContext = qq::wtlogin::withForwardMediaContext(
        missingContext, 1234, 82, {});
    require(originalContext.chatUin == 9999,
            "forwarded image original group was overwritten");
    missingContext.mediaUrl =
        "https://multimedia.nt.qq.com.cn/download?appid=1406&fileid=AbC";
    missingContext.fromUid = "source-uid";
    missingContext.outgoing = false;
    const auto forwardedPrivateImage = qq::wtlogin::withForwardMediaContext(
        missingContext, 1234, 82, {});
    require(forwardedPrivateImage.type == 166
                && forwardedPrivateImage.fromUid == "source-uid",
            "private-origin forwarded image used the group media key");
    missingContext.type = 166;
    missingContext.mediaUrl =
        "https://multimedia.nt.qq.com.cn/download?appid=1407&fileid=AbC";
    const auto forwardedGroupImage = qq::wtlogin::withForwardMediaContext(
        missingContext, 1234, 82, {});
    require(forwardedGroupImage.type == 82,
            "group-origin forwarded image used the private media key");
    missingContext.mediaUrl.clear();
    missingContext.type = 529;
    missingContext.fromUid = "original";
    missingContext.outgoing = false;
    const auto transferredContext = qq::wtlogin::withForwardMediaContext(
        missingContext, 1234, 82, "peer");
    require(transferredContext.type == 166 && transferredContext.fromUid == "original",
            "forwarded private transfer lost its original media route");

    const std::string xml =
        "<?xml version='1.0' encoding='UTF-8' standalone=\"yes\"?> "
        "<msg serviceID=\"35\" templateID=\"1\" action=\"viewMultiMsg\" "
        "brief=\"[聊天记录]\" m_resid=\"forward-token\" tSum=\"3\"><item layout=\"1\">"
        "<title color=\"#000000\" size=\"34\">群聊的聊天记录</title>"
        "<title color=\"#777777\" size=\"26\">成员: [图片]</title>"
        "<summary>查看3条转发消息</summary></item>"
        "<source name=\"群聊的聊天记录\"></source></msg>";
    Bytes compressed{0x01};
    const auto raw = zlibCompressed(xml);
    compressed.insert(compressed.end(), raw.begin(), raw.end());
    qq::BinaryWriter richMsg;
    writeProtoMessage(richMsg, 1, compressed);
    qq::BinaryWriter rich;
    addRichElement(rich, 12, richMsg.data());
    const auto message = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(200, 300, 400, rich.data())), 0);
    require(message.mediaKind == qq::MediaKind::NoMedia && !message.mediaOnly,
            "forwarded chat record was mistaken for an attachment");
    require(message.text == "[聊天记录] 群聊的聊天记录",
            "forwarded chat record label was not decoded");
    require(message.forwardResId == "forward-token",
            "forwarded chat record resource id was not retained");

    const std::string json =
        R"({"app":"com.tencent.multimsg","meta":{"detail":{"resid":"nested-token","source":"群聊的聊天记录"}}})";
    Bytes lightCompressed{0x01};
    const auto lightData = zlibCompressed(json);
    lightCompressed.insert(lightCompressed.end(), lightData.begin(), lightData.end());
    qq::BinaryWriter light;
    writeProtoMessage(light, 1, lightCompressed);
    qq::BinaryWriter lightRich;
    addRichElement(lightRich, 51, light.data());
    const auto modern = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(200, 300, 400, lightRich.data())), 0);
    require(modern.forwardResId == "nested-token"
                && modern.text == "[聊天记录] 群聊的聊天记录",
            "JSON forwarded chat record was not decoded");
    qq::BinaryWriter other;
    writeProtoString(other, 1, R"({"app":"other","meta":{"detail":{"resid":"wrong"}}})");
    qq::BinaryWriter otherRich;
    addRichElement(otherRich, 51, other.data());
    const auto unrelated = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(200, 300, 400, otherRich.data())), 0);
    require(unrelated.forwardResId.empty() && unrelated.text == "[链接]",
            "unrelated light app was treated as a chat record");
    const std::string nestedXml =
        R"(<msg action="viewMultiMsg" brief="[聊天记录]" m_resid="" m_fileName="nested-part"><item><title>聊天记录</title></item></msg>)";
    qq::BinaryWriter nestedTemplate;
    writeProtoString(nestedTemplate, 1, nestedXml);
    qq::BinaryWriter nestedRich;
    addRichElement(nestedRich, 12, nestedTemplate.data());
    const auto nested = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(200, 300, 400, nestedRich.data())), 0);
    require(nested.forwardResId.empty() && nested.forwardFileName == "nested-part",
            "nested chat record filename was not retained");
    const std::string nestedJson =
        R"({"app":"com.tencent.multimsg","meta":{"detail":{"uniseq":"embedded","source":"聊天记录"}}})";
    qq::BinaryWriter nestedLight;
    writeProtoString(nestedLight, 1, nestedJson);
    qq::BinaryWriter nestedLightRich;
    addRichElement(nestedLightRich, 51, nestedLight.data());
    const auto nestedModern = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(200, 300, 400, nestedLightRich.data())), 0);
    require(nestedModern.forwardFileName == "embedded",
            "nested JSON chat record filename was not retained");
}

void testGroupHistory()
{
    using qq::wtlogin::buildGroupHistoryRequest;
    using qq::wtlogin::parseGroupHistoryResponse;
    constexpr std::uint64_t groupUin = 123456789;
    constexpr std::uint64_t selfUin = 223344556;
    constexpr std::uint64_t senderUin = 334455667;
    auto checkRange = [&](std::uint64_t end, std::uint32_t count,
                          std::uint64_t expectedStart) {
        const auto request = parseProto(buildGroupHistoryRequest(groupUin, end, count));
        const auto range = parseProto(protoField(request, 1, 2).data);
        require(protoField(range, 1, 0).value == groupUin
                    && protoField(range, 2, 0).value == expectedStart
                    && protoField(range, 3, 0).value == end
                    && protoField(request, 2, 0).value == 1,
                "group history request has an incorrect inclusive range");
    };
    checkRange(1000, 30, 971);
    checkRange(1000, 100, 971);
    checkRange(1000, 1, 1000);
    checkRange(8, 30, 1);
    require(buildGroupHistoryRequest(groupUin, 0, 30).empty()
                && buildGroupHistoryRequest(groupUin, 1000, 0).empty(),
            "invalid group history page should not issue a request");

    qq::BinaryWriter body;
    writeProtoUInt(body, 3, groupUin);
    writeProtoUInt(body, 4, 971);
    writeProtoUInt(body, 5, 1000);
    auto parseBody = [&] {
        qq::BinaryWriter response;
        writeProtoMessage(response, 3, body.data());
        return parseGroupHistoryResponse(response.data(), selfUin, 1000, 30);
    };
    const auto empty = parseBody();
    require(empty.messages.empty() && empty.next.position == 970,
            "an acknowledged empty group range should not stop pagination");
    qq::BinaryWriter emptyResponse;
    writeProtoMessage(emptyResponse, 3, {});
    require(parseGroupHistoryResponse(emptyResponse.data(), selfUin, 1000, 30).next.position == 0,
            "an empty response without a sequence range should end pagination");

    writeProtoMessage(body, 6, messageCommon(selfUin, 0, groupUin, 82,
                                              "newer", 200, 1000));
    writeProtoMessage(body, 6, messageCommon(senderUin, 0, groupUin, 82,
                                              "older", 100, 999));
    const auto page = parseBody();
    const auto &messages = page.messages;
    require(messages.size() == 2 && messages[0].chatUin == groupUin
                && messages[0].text == "older" && messages[0].sequence == 999
                && messages[1].sequence == 1000 && messages[1].outgoing,
            "group history responses should be decoded in chronological order");
    require(page.next.position == 998, "short group page must not skip older sequences");
    const auto next = parseProto(buildGroupHistoryRequest(groupUin, page.next.position, 30));
    const auto range = parseProto(protoField(next, 1, 2).data);
    require(protoField(range, 2, 0).value == 969 && protoField(range, 3, 0).value == 998,
            "rolling up must request the next older group page without overlap");

    auto mediaMessage = [&](const Bytes &media, std::uint64_t sequence, int business) {
        qq::BinaryWriter richText;
        addCommonElement(richText, 48, business, media);
        return richGroupMessage(senderUin, groupUin, sequence, richText.data());
    };
    qq::BinaryWriter download;
    writeProtoString(download, 1, "/preview");
    writeProtoMessage(download, 2, {0xff, 0x00}); // Opaque data, not a protobuf.
    writeProtoString(download, 3, "example.test");
    qq::BinaryWriter index;
    writeProtoMessage(index, 2, download.data());
    qq::BinaryWriter downloadKey;
    writeProtoString(downloadKey, 30, "&rkey=test");
    qq::BinaryWriter downloadMeta;
    writeProtoMessage(downloadMeta, 12, downloadKey.data());
    qq::BinaryWriter extension;
    writeProtoMessage(extension, 1, downloadMeta.data());
    qq::BinaryWriter media;
    writeProtoMessage(media, 1, index.data());
    writeProtoMessage(media, 2, extension.data());
    const auto video = qq::wtlogin::Session::parseMessagePush(
        messagePush(mediaMessage(media.data(), 998, 21)), selfUin);
    require(video.mediaKind == qq::MediaKind::Video && video.mediaOnly
                && video.text == "[视频]"
                && video.mediaUrl == "https://example.test/preview?spec=198&rkey=test",
            "only the video business type should render a video cover");
    const auto image = qq::wtlogin::Session::parseMessagePush(
        messagePush(mediaMessage(media.data(), 998, 20)), selfUin);
    require(image.mediaKind == qq::MediaKind::Image && image.mediaOnly
                && image.text == "[图片]" && image.mediaUrl == video.mediaUrl,
            "an image must not inherit the video flag from the common media envelope");

    qq::BinaryWriter videoDownload;
    writeProtoString(videoDownload, 1, "/video");
    writeProtoString(videoDownload, 3, "video.example.test");
    qq::BinaryWriter videoIndexNode;
    writeProtoMessage(videoIndexNode, 2, videoDownload.data());
    qq::BinaryWriter videoBody;
    writeProtoMessage(videoBody, 1, videoIndexNode.data());
    qq::BinaryWriter realVideo;
    writeProtoMessage(realVideo, 1, videoBody.data());
    writeProtoMessage(realVideo, 1, index.data());
    writeProtoMessage(realVideo, 2, extension.data());
    const auto coverVideo = qq::wtlogin::Session::parseMessagePush(
        messagePush(mediaMessage(realVideo.data(), 998, 21)), selfUin);
    require(coverVideo.mediaKind == qq::MediaKind::Video
                && coverVideo.mediaUrl == video.mediaUrl
                && !coverVideo.mediaNode.empty(),
            "video messages did not select the second thumbnail body for their cover");

    qq::BinaryWriter animatedFormat;
    writeProtoUInt(animatedFormat, 2, 2000);
    qq::BinaryWriter animatedInfo;
    writeProtoMessage(animatedInfo, 5, animatedFormat.data());
    qq::BinaryWriter animatedIndexNode;
    writeProtoMessage(animatedIndexNode, 1, animatedInfo.data());
    qq::BinaryWriter animatedBody;
    writeProtoMessage(animatedBody, 1, animatedIndexNode.data());
    writeProtoMessage(animatedBody, 2, download.data());
    qq::BinaryWriter animatedMedia;
    writeProtoMessage(animatedMedia, 1, animatedBody.data());
    writeProtoMessage(animatedMedia, 2, extension.data());
    const auto animatedImage = qq::wtlogin::Session::parseMessagePush(
        messagePush(mediaMessage(animatedMedia.data(), 998, 20)), selfUin);
    require(animatedImage.mediaKind == qq::MediaKind::Image
                && animatedImage.mediaAnimated,
            "GIF image metadata was not retained for animated chat loading");

    qq::BinaryWriter voiceInfo;
    writeProtoUInt(voiceInfo, 8, 7);
    qq::BinaryWriter voiceIndexNode;
    writeProtoMessage(voiceIndexNode, 1, voiceInfo.data());
    writeProtoString(voiceIndexNode, 2, "voice-node");
    qq::BinaryWriter voiceBody;
    writeProtoMessage(voiceBody, 1, voiceIndexNode.data());
    qq::BinaryWriter voicePayload;
    writeProtoMessage(voicePayload, 1, voiceBody.data());
    const auto voice = qq::wtlogin::Session::parseMessagePush(
        messagePush(mediaMessage(voicePayload.data(), 998, 22)), selfUin);
    require(voice.mediaKind == qq::MediaKind::Voice && voice.mediaOnly
                && voice.text == "[语音]" && voice.voiceDuration == 7
                && !voice.mediaNode.empty(),
            "modern group voice metadata was not retained");
    const auto directBase = parseProto(messageCommon(
        senderUin, selfUin, 0, 208, "", 100, 998));
    qq::BinaryWriter directRich;
    addCommonElement(directRich, 48, 12, voicePayload.data());
    qq::BinaryWriter directBody;
    writeProtoMessage(directBody, 1, directRich.data());
    qq::BinaryWriter directCommon;
    writeProtoMessage(directCommon, 1, protoField(directBase, 1, 2).data);
    writeProtoMessage(directCommon, 2, protoField(directBase, 2, 2).data);
    writeProtoMessage(directCommon, 3, directBody.data());
    const auto directVoice = qq::wtlogin::Session::parseMessagePush(
        messagePush(directCommon.take()), selfUin);
    require(directVoice.mediaKind == qq::MediaKind::Voice
                && directVoice.type == 166
                && directVoice.chatUin == senderUin
                && directVoice.text == "[语音]",
            "C2C voice type 208 was not mapped to the private timeline");
    const auto compactVoice = qq::wtlogin::Session::parseMessagePush(
        messagePush(messageCommon(senderUin, selfUin, 0, 528, "", 101, 999)),
        selfUin);
    require(compactVoice.mediaKind == qq::MediaKind::NoMedia
                && compactVoice.type == 166
                && compactVoice.chatUin == senderUin
                && compactVoice.text.empty(),
            "empty C2C sync event was mistaken for a voice attachment");

    qq::BinaryWriter legacyPtt;
    writeProtoUInt(legacyPtt, 1, 1);
    writeProtoUInt(legacyPtt, 19, 4);
    writeProtoString(legacyPtt, 17, "https://example.test/voice.amr");
    qq::BinaryWriter legacyVoice;
    addRichElement(legacyVoice, 4, legacyPtt.data());
    const auto oldVoice = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(senderUin, groupUin, 998,
                                     legacyVoice.data())), selfUin);
    require(oldVoice.mediaKind == qq::MediaKind::Voice
                && oldVoice.mediaOnly && oldVoice.voiceDuration == 4
                && oldVoice.mediaUrl == "https://example.test/voice.amr",
            "legacy PTT voice metadata was not retained");
    qq::BinaryWriter pttRich;
    writeProtoMessage(pttRich, 4, legacyPtt.data());
    const auto richVoice = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(senderUin, groupUin, 998, pttRich.data())), selfUin);
    require(richVoice.mediaKind == qq::MediaKind::Voice
                && richVoice.mediaUrl == oldVoice.mediaUrl
                && richVoice.voiceDuration == 4,
            "voice attachment in RichText.Ptt could not be played");

    qq::BinaryWriter variants;
    writeProtoString(variants, 3, "&spec=720");
    qq::BinaryWriter signedDownload;
    writeProtoString(signedDownload, 1, "/download?fileid=example&rkey=from-path");
    writeProtoMessage(signedDownload, 2, variants.data());
    qq::BinaryWriter signedIndex;
    writeProtoMessage(signedIndex, 2, signedDownload.data());
    qq::BinaryWriter signedMedia;
    writeProtoMessage(signedMedia, 1, signedIndex.data());
    writeProtoMessage(signedMedia, 2, extension.data());
    const auto withThumbnail = qq::wtlogin::Session::parseMessagePush(
        messagePush(mediaMessage(signedMedia.data(), 998, 20)), selfUin);
    require(withThumbnail.mediaUrl ==
                "https://multimedia.nt.qq.com.cn/download?fileid=example&rkey=from-path&spec=720",
            "gallery thumbnail must use the supplied size and keep the existing signature");

    qq::BinaryWriter caption;
    writeProtoString(caption, 1, "@某人 正文");
    qq::BinaryWriter captioned;
    addRichElement(captioned, 1, caption.data());
    addCommonElement(captioned, 48, 20, media.data());
    const auto photo = qq::wtlogin::Session::parseMessagePush(
        messagePush(richGroupMessage(senderUin, groupUin, 998, captioned.data())), selfUin);
    require(photo.mediaKind == qq::MediaKind::Image && !photo.mediaOnly
                && photo.text == "@某人 正文",
            "a loaded thumbnail must not replace the message caption");

    qq::BinaryWriter malformedMedia;
    writeProtoMessage(malformedMedia, 1, {0x0f});
    writeProtoMessage(body, 6, mediaMessage(media.data(), 998, 21));
    writeProtoMessage(body, 6, mediaMessage(malformedMedia.data(), 997, 21));
    const auto mixedPage = parseBody();
    const auto &mixedMessages = mixedPage.messages;
    require(mixedMessages.size() == 4 && mixedMessages.front().text == "older"
                && mixedMessages[1].text == "newer"
                && mixedMessages[2].text == "[视频]" && mixedMessages[2].mediaUrl.empty()
                && mixedMessages[3].mediaKind == qq::MediaKind::Video,
            "opaque or malformed video metadata discarded group history");
    require(mixedPage.next.position == 996, "next cursor ignored older media records");

    writeProtoUInt(body, 1, 1);
    requireThrows([&] { parseBody(); }, "group history service error was ignored");
    requireThrows([&] { parseGroupHistoryResponse({}, selfUin, 1000, 30); },
                  "missing group history response was treated as an empty page");

    qq::BinaryWriter firstBody;
    writeProtoMessage(firstBody, 6, messageCommon(senderUin, 0, groupUin, 82,
                                                 "first", 50, 1));
    qq::BinaryWriter firstResponse;
    writeProtoMessage(firstResponse, 3, firstBody.data());
    require(parseGroupHistoryResponse(firstResponse.data(), selfUin, 8, 30).next.position == 0,
            "sequence one should exhaust group history without underflow");
}

void testDirectHistory()
{
    using qq::wtlogin::buildDirectHistoryRequest;
    using qq::wtlogin::parseDirectHistoryResponse;
    constexpr std::uint64_t self = 100;
    constexpr std::uint64_t peer = 200;
    constexpr qq::HistoryCursor first{1000, 0};
    constexpr qq::HistoryCursor cursor{900, 12345};
    qq::BinaryWriter response;
    writeProtoUInt(response, 5, cursor.position);
    writeProtoUInt(response, 6, cursor.random);
    writeProtoMessage(response, 7, messageCommon(peer, self, 0, 166, "older", 900));
    const auto page = parseDirectHistoryResponse(response.data(), self, first);
    require(page.messages.size() == 1 && page.messages.front().chatUin == peer
                && page.next == cursor,
            "direct history did not retain its server timestamp/random cursor");
    const auto request = parseProto(buildDirectHistoryRequest("u_peer", page.next, 30));
    require(protoField(request, 2, 0).value == cursor.position
                && protoField(request, 3, 0).value == cursor.random,
            "older direct history request dropped part of the cursor");
    require(parseDirectHistoryResponse(response.data(), self, {900, 42}).next == cursor,
            "distinct cursors within one second must still page");
    require(parseDirectHistoryResponse(response.data(), self, cursor).next.position == 0,
            "repeated direct history cursor must stop pagination");
    require(parseDirectHistoryResponse({}, self, first).next.position == 0,
            "empty direct history must stop pagination");
    qq::BinaryWriter missingRecipient;
    writeProtoMessage(missingRecipient, 7, messageCommon(self, 0, 0, 166, "sent", 900));
    const auto ownHistory = parseDirectHistoryResponse(missingRecipient.data(), self, first, peer);
    require(ownHistory.messages.size() == 1 && ownHistory.messages.front().outgoing
                && ownHistory.messages.front().chatUin == peer,
            "outgoing history without a recipient was discarded");
}

void testInfoSyncParsing()
{
    qq::BinaryWriter groupNode;
    writeProtoUInt(groupNode, 1, 710443830);
    writeProtoUInt(groupNode, 2, 319);
    writeProtoUInt(groupNode, 3, 317);
    writeProtoUInt(groupNode, 4, 4);
    writeProtoUInt(groupNode, 5, 300);
    writeProtoString(groupNode, 9, "recent group");

    const Bytes groupCommon = messageCommon(
        403845268, 0, 710443830, 82, "group last", 320);
    qq::BinaryWriter groupNotification;
    writeProtoUInt(groupNotification, 3, 710443830);
    writeProtoUInt(groupNotification, 5, 320);
    writeProtoUInt(groupNotification, 8, 320);
    writeProtoMessage(groupNotification, 6, groupCommon);
    qq::BinaryWriter groupNotifications;
    writeProtoMessage(groupNotifications, 3, groupNotification.data());

    const Bytes friendCommon = messageCommon(
        876115377, 1178878128, 0, 166, "friend last", 280);
    qq::BinaryWriter friendNotification;
    writeProtoUInt(friendNotification, 1, 876115377);
    writeProtoUInt(friendNotification, 5, 280);
    writeProtoMessage(friendNotification, 8, friendCommon);
    qq::BinaryWriter friendNotifications;
    writeProtoMessage(friendNotifications, 4, friendNotification.data());

    qq::BinaryWriter push;
    writeProtoMessage(push, 6, groupNode.data());
    writeProtoMessage(push, 7, groupNotifications.data());
    writeProtoMessage(push, 8, friendNotifications.data());

    const auto recent =
        qq::wtlogin::Session::parseInfoSyncPush(push.take(), 1178878128);
    require(recent.size() == 2, "recent chat merge count mismatch");
    require(recent[0].type == 82 && recent[0].uin == 710443830
                && recent[0].lastActivity == 320
                && recent[0].lastSequence == 320
                && recent[0].unreadCount == 2
                && recent[0].muted
                && recent[0].muteKnown
                && recent[0].name == "recent group"
                && recent[0].lastText == "group last",
            "recent group data mismatch");
    require(recent[1].type == 166 && recent[1].uin == 876115377
                && recent[1].lastActivity == 280
                && recent[1].unreadCount == 0
                && !recent[1].muted
                && !recent[1].muteKnown
                && recent[1].lastText == "friend last",
            "recent direct chat data mismatch");
}

void testVoiceSyncDirection()
{
    constexpr std::uint64_t self = 100, peer = 200;
    const auto makeSync = [&](std::uint64_t sender, std::uint64_t recipient,
                              int compactSubtype, bool newerMessage = false,
                              bool newerInSameNotification = false) {
        const auto base = parseProto(messageCommon(sender, recipient, 0, 208, "", 500, 42));
        qq::BinaryWriter ptt;
        writeProtoUInt(ptt, 19, 4);
        writeProtoString(ptt, 17, "https://example.test/voice.silk");
        qq::BinaryWriter rich;
        writeProtoMessage(rich, 4, ptt.data());
        qq::BinaryWriter body;
        writeProtoMessage(body, 1, rich.data());
        qq::BinaryWriter message;
        writeProtoMessage(message, 1, protoField(base, 1, 2).data);
        writeProtoMessage(message, 2, protoField(base, 2, 2).data);
        writeProtoMessage(message, 3, body.data());

        qq::BinaryWriter notification;
        writeProtoUInt(notification, 1, peer);
        writeProtoMessage(notification, 8, message.data());
        const auto syncBase = parseProto(messageCommon(self, self, 0, 528, "", 501, 43));
        qq::BinaryWriter syncContent;
        syncContent.writeBytes(protoField(syncBase, 2, 2).data);
        writeProtoUInt(syncContent, 2, compactSubtype);
        writeProtoUInt(syncContent, 3, compactSubtype);
        qq::BinaryWriter syncEvent;
        writeProtoMessage(syncEvent, 1, protoField(syncBase, 1, 2).data);
        writeProtoMessage(syncEvent, 2, syncContent.data());
        writeProtoMessage(syncEvent, 3, {0x0a, 0x00});
        writeProtoMessage(notification, 8, syncEvent.data());
        if (newerInSameNotification) {
            writeProtoMessage(notification, 8, messageCommon(peer, self, 0, 166, "newer", 601, 44));
        }
        qq::BinaryWriter notifications;
        writeProtoMessage(notifications, 4, notification.data());
        qq::BinaryWriter sync;
        writeProtoMessage(sync, 8, notifications.data());
        if (newerMessage && !newerInSameNotification) {
            qq::BinaryWriter later;
            writeProtoUInt(later, 1, peer);
            writeProtoUInt(later, 5, 601);
            writeProtoMessage(later, 8, messageCommon(peer, self, 0, 166, "newer", 601, 44));
            qq::BinaryWriter anotherBatch;
            writeProtoMessage(anotherBatch, 4, later.data());
            writeProtoMessage(sync, 8, anotherBatch.data());
        }
        return qq::wtlogin::Session::parseInfoSyncPush(sync.take(), self);
    };
    for (bool outgoing : {false, true}) {
        const auto chats = makeSync(outgoing ? self : peer, outgoing ? peer : self, 290);
        require(chats.size() == 1 && chats.front().syncedMessages.size() == 1,
                "empty sync event replaced the actual voice message");
        const auto &message = chats.front().syncedMessages.front();
        require(message.outgoing == outgoing && message.chatUin == peer
                    && message.mediaKind == qq::MediaKind::Voice
                    && message.mediaUrl == "https://example.test/voice.silk",
                "synced voice has the wrong direction, conversation, or audio metadata");
    }
    for (const bool sameNotification : {false, true}) {
        const auto compact = makeSync(self, peer, 199, true, sameNotification);
        require(compact.size() == 1 && compact.front().syncedMessages.size() == 2,
                "a newer synced message hid earlier voice records");
        require(compact.front().lastText == "newer" && compact.front().lastSequence == 44
                    && compact.front().lastActivity == 601,
                "retained voices overrode a more recent chat preview");
        const auto &placeholder = compact.front().syncedMessages.back();
        require(placeholder.mediaKind == qq::MediaKind::Voice && placeholder.outgoing
                    && placeholder.chatUin == peer && placeholder.sequence == 43
                    && placeholder.mediaUrl.empty() && placeholder.mediaNode.empty(),
                "compact voice was not retained in its conversation and on the sender's side");
    }
    const qq::VoiceMessageKey key{self, 501, 43, 1001, 77};
    require(qq::sameVoiceMessage(key, {self, 501, 999, 1002, 77})
                && qq::sameVoiceMessage({self, 501, 42, 0, 0, 201},
                                        {self, 502, 77, 0, 0, 201})
                && !qq::sameVoiceMessage(key, {self, 501, 43, 1002, 78})
                && !qq::sameVoiceMessage(key, {peer, 501, 43, 1001, 77})
                && !qq::sameVoiceMessage(key, {self, 502, 43, 1002, 77}),
            "voice recovery must never use an unrelated same-time recording");
}

void testPinnedChatParsing()
{
    qq::BinaryWriter user;
    writeProtoString(user, 1, "u_pinned_friend");
    writeProtoUInt(user, 2, 1785701377);
    qq::BinaryWriter group;
    writeProtoUInt(group, 1, 710443830);
    writeProtoUInt(group, 2, 1772826667);

    qq::BinaryWriter pinned;
    writeProtoMessage(pinned, 1, user.data());
    writeProtoMessage(pinned, 3, group.data());
    qq::BinaryWriter push;
    writeProtoMessage(push, 12, pinned.data());

    const auto chats =
        qq::wtlogin::Session::parseInfoSyncPinned(push.take());
    require(chats.size() == 2, "pinned chat count mismatch");
    require(chats[0].type == 166 && chats[0].uin == 0
                && chats[0].uid == "u_pinned_friend"
                && chats[0].timestamp == 1785701377,
            "pinned friend data mismatch");
    require(chats[1].type == 82 && chats[1].uin == 710443830
                && chats[1].uid.empty()
                && chats[1].timestamp == 1772826667,
            "pinned group data mismatch");
}

void testSecuritySignature()
{
    const std::string machineId(32, '1');
    const Bytes payload(64, 0x23);
    const auto first = qq::security::signRequest(
        machineId, 0, "wtlogin.trans_emp", 12345, payload);
    require(first.sign.size() == 48, "native QR signature is missing");
    const auto login = qq::security::signRequest(
        machineId, 123456789, "wtlogin.login", 12346, payload);
    require(login.sign.size() == 48 && first.sign != login.sign,
            "native login signature was not updated");
    const auto next = qq::security::signRequest(
        std::string(32, '2'), 0, "wtlogin.trans_emp", 12347, Bytes(64, 0x45));
    require(next.sign.size() == 48 && next.sign != first.sign,
            "native signature was reused across requests");
    requireThrows([&] {
        qq::security::signRequest(machineId, 0, "wtlogin.trans_emp", 1, {});
    }, "empty payload signing was accepted");

    // Without a native module the request is still well formed, minus field 24.
    qq::wtlogin::Session session;
    auto state = session.state();
    state.guid.assign(16, 0x12);
    const auto frame = qq::wtlogin::buildServiceRequest(
        session.appInfo(), state, "wtlogin.trans_emp", Bytes{1, 2, 3}, 7, nullptr, false);
    qq::BinaryReader reader(frame);
    reader.skip(4 + 4 + 1 + 4 + 1);
    reader.readString(reader.readU32() - 4);
    const auto plain = qq::crypto::teaDecrypt(reader.readBytes(reader.remaining()), Bytes(16, 0));
    qq::BinaryReader sso(plain);
    qq::BinaryReader header(sso.readBytes(sso.readU32() - 4));
    header.skip(4 + 4 + 4 + 12);
    header.readU32();
    header.readString(header.readU32() - 4);
    header.readU32();
    header.readString(header.readU32() - 4);
    header.readU32();
    header.readU16();
    const auto fields = header.readBytes(header.readU32() - 4);
    bool hasSecurityInfo = false;
    for (std::size_t i = 0; i + 1 < fields.size(); ++i) {
        if (fields[i] == 0xc2 && fields[i + 1] == 0x01) hasSecurityInfo = true;
    }
    require(!hasSecurityInfo, "unsigned request still carries a security signature");
}

Bytes code2dResponse(const Bytes &payload, const Bytes &key, bool encrypted)
{
    qq::BinaryWriter body;
    body.writeU8(2);
    const auto lengthOffset = body.reserveU16();
    body.writeU16(0x31);
    body.skip(21);
    body.writeU8(3);
    body.writeU16(0);
    body.writeU16(0x32);
    body.writeU32(0);
    body.writeU64(0);
    body.writeBytes(payload);
    body.writeU8(3);
    body.patchU16(lengthOffset, static_cast<std::uint16_t>(body.data().size()));
    const auto data = encrypted ? qq::crypto::teaEncrypt(body.data(), key) : body.data();
    qq::BinaryWriter envelope;
    envelope.writeU8(0);
    envelope.writeU8(encrypted ? 1 : 0);
    envelope.writeU16(static_cast<std::uint16_t>(data.size() + 2));
    envelope.writeU8(2);
    envelope.writeBytes(data);
    envelope.writeBytes({0xaa, 0xbb});
    return envelope.take();
}

void testCode2dResponse()
{
    qq::wtlogin::SessionState state;
    state.stKey.assign(16, 0x23);
    const Bytes payload{0x12, 0x34, 0x56};
    for (const bool encrypted : {false, true}) {
        auto response = code2dResponse(payload, state.stKey, encrypted);
        require(qq::wtlogin::parseCode2dResponse(response, 0x31, state) == payload,
                "code2d response payload mismatch");
        requireThrows([&] { qq::wtlogin::parseCode2dResponse(response, 0x12, state); },
                      "wrong code2d command was accepted");
        response.pop_back();
        requireThrows([&] { qq::wtlogin::parseCode2dResponse(response, 0x31, state); },
                      "truncated code2d response was accepted");
    }
    auto response = code2dResponse(payload, state.stKey, false);
    response[0] = 1;
    requireThrows([&] { qq::wtlogin::parseCode2dResponse(response, 0x31, state); },
                  "code2d transport error was ignored");
    response[0] = 0;
    response[1] = 2;
    requireThrows([&] { qq::wtlogin::parseCode2dResponse(response, 0x31, state); },
                  "unknown code2d transport encryption was accepted");
    response[1] = 0;
    response[4] = 0xff;
    requireThrows([&] { qq::wtlogin::parseCode2dResponse(response, 0x31, state); },
                  "invalid code2d reserved length was accepted");
}

Bytes loginResponse(std::uint8_t code, const TlvMap &fields)
{
    qq::BinaryWriter writer;
    writer.writeU16(9);
    writer.writeU8(code);
    writer.writeBytes(writeTlvs(fields));
    return writer.take();
}

void testLoginResponse()
{
    qq::wtlogin::SessionState state;
    state.tgtgtKey.assign(16, 0x67);
    // Official TLV 0x543 stores the UID in protobuf fields 9 -> 11 -> 1.
    const Bytes userInfo{0x4a, 0x0e, 0x5a, 0x0c, 0x0a, 0x0a,
                         'u', '_', 't', 'e', 's', 't', '1', '2', '3', '4'};
    const Bytes d2{1, 2, 3, 4};
    const Bytes d2Key(16, 0x89);
    const auto encrypted = qq::crypto::teaEncrypt(
        writeTlvs({{0x143, d2}, {0x305, d2Key}}), state.tgtgtKey);
    const auto success = loginResponse(0, {{0x119, encrypted}, {0x543, userInfo}});
    const auto result = qq::wtlogin::parseLoginResponse(success, state);
    require(result.success && result.code == 0, "successful login was rejected");
    require(state.uid == "u_test1234", "login UID was not extracted");
    require(state.d2 == d2 && state.d2Key == d2Key, "login tickets were not applied");
    require(result.tickets.at(0x543) == userInfo,
            "outer login metadata was lost during ticket decryption");

    qq::BinaryWriter error;
    error.writeU32(0);
    error.writeLengthPrefixedU16({'t', 'i', 't', 'l', 'e'});
    error.writeLengthPrefixedU16({'s', 'e', 'r', 'v', 'e', 'r', ' ', 'd', 'e', 't', 'a', 'i', 'l'});
    const auto failed = qq::wtlogin::parseLoginResponse(
        loginResponse(235, {{0x146, error.take()}, {0x143, {9}}}), state);
    require(!failed.success && failed.code == 235, "failed login was accepted");
    require(failed.message == "server detail（状态码 235）",
            "server login error was overwritten");
    require(state.d2 == d2 && state.uid == "u_test1234",
            "failed login changed session tickets");
    const auto fallback = qq::wtlogin::parseLoginResponse(loginResponse(235, {}), state);
    require(fallback.message == "QQ 登录失败，状态码 235",
            "login error fallback mismatch");
    requireThrows([&] {
        qq::wtlogin::parseLoginResponse(
            loginResponse(0, {{0x543, {0x4a, 0xff}}}), state);
    }, "truncated login UID protobuf was accepted");
    require(state.d2 == d2 && state.uid == "u_test1234",
            "malformed login metadata changed the session");
}

void testQrPng()
{
    const auto png = qq::qrcode::encodePng("https://txz.qq.com/p?k=test&f=1600001615");
    require(png.size() > 8, "QR PNG is empty");
    require(png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G',
            "QR PNG signature mismatch");
}
} // namespace

int main(int argc, char **argv)
{
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--native-signing") {
            testServiceRequest();
            testSecuritySignature();
            std::cout << "native signing tests passed\n";
            return 0;
        }
        testFavoriteFaces();
        testGroupStatus();
        testConnectionLifecycle();
        testHash();
        testTea();
        testKeyExchange();
        testPacket();
        testWtLoginShape();
        testLoginRequest();
        testServiceRequest();
        testSendMessagePayload();
        testMessagePushParsing();
        testTemporaryChat();
        testMixedRichText();
        testReplyQuote();
        testGenericFiles();
        testForwardedChatRecord();
        testGroupHistory();
        testDirectHistory();
        testInfoSyncParsing();
        testVoiceSyncDirection();
        testPinnedChatParsing();
        testCode2dResponse();
        testLoginResponse();
        testQrPng();
        std::cout << "protocol tests passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "protocol tests failed: " << error.what() << '\n';
        return 1;
    }
}
