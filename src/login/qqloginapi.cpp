#include "qqloginapi.h"

#include "qqpacket.h"
#include "qqqrcode.h"
#include "qqwtlogin.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace {
using Bytes = std::vector<std::uint8_t>;
using qq::BinaryWriter;

bool writeAll(int fd, const std::string &text,
              const std::atomic_bool &stop)
{
    std::size_t offset = 0;
    while (offset < text.size()) {
        const ssize_t count =
            ::write(fd, text.data() + offset, text.size() - offset);
        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
            if (stop.load()) return false;
            pollfd descriptor{fd, POLLOUT, 0};
            const int ready = ::poll(&descriptor, 1, 100);
            if (ready < 0 && errno != EINTR) return false;
            continue;
        }
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

Bytes decodeBase64(const std::string &input)
{
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int table[256];
    std::fill(std::begin(table), std::end(table), -1);
    for (int i = 0; i < 64; ++i) {
        table[static_cast<unsigned char>(kAlphabet[i])] = i;
    }

    Bytes result;
    result.reserve(input.size() * 3 / 4);
    std::uint32_t value = 0;
    int bits = -8;
    for (const unsigned char character : input) {
        if (character == '=') break;
        if (table[character] < 0) continue;
        value = (value << 6) | table[character];
        bits += 6;
        if (bits >= 0) {
            result.push_back(static_cast<std::uint8_t>((value >> bits) & 0xff));
            bits -= 8;
        }
    }
    return result;
}

std::string encodeBase64(const Bytes &input)
{
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve((input.size() + 2) / 3 * 4);
    for (std::size_t offset = 0; offset < input.size(); offset += 3) {
        const std::uint32_t first = input[offset];
        const std::uint32_t second =
            offset + 1 < input.size() ? input[offset + 1] : 0;
        const std::uint32_t third =
            offset + 2 < input.size() ? input[offset + 2] : 0;
        const std::uint32_t value = first << 16 | second << 8 | third;
        result.push_back(kAlphabet[(value >> 18) & 0x3f]);
        result.push_back(kAlphabet[(value >> 12) & 0x3f]);
        result.push_back(offset + 1 < input.size()
                             ? kAlphabet[(value >> 6) & 0x3f]
                             : '=');
        result.push_back(offset + 2 < input.size()
                             ? kAlphabet[value & 0x3f]
                             : '=');
    }
    return result;
}

std::string encodeText(const std::string &text)
{
    return encodeBase64(Bytes(text.begin(), text.end()));
}

std::string decodeText(const std::string &text)
{
    const Bytes bytes = decodeBase64(text);
    return std::string(bytes.begin(), bytes.end());
}

std::string encodeFaces(const std::vector<qq::FaceSpan> &faces)
{
    BinaryWriter writer;
    for (const auto &face : faces) {
        writer.writeU32(static_cast<std::uint32_t>(face.offset));
        writer.writeU32(face.id);
    }
    return encodeBase64(writer.data());
}

std::vector<qq::FaceSpan> decodeFaces(const std::string_view field)
{
    const auto bytes = decodeBase64(std::string(field));
    qq::BinaryReader reader(bytes);
    std::vector<qq::FaceSpan> faces;
    faces.reserve(bytes.size() / 8);
    while (reader.remaining() >= 8) {
        faces.push_back({reader.readU32(), reader.readU32()});
    }
    return faces;
}

std::string encodeReply(const std::optional<qq::ReplyQuote> &reply)
{
    if (!reply) return {};
    BinaryWriter writer;
    writer.writeU64(reply->sequence);
    writer.writeU64(reply->sender);
    writer.writeU64(reply->messageId);
    writer.writeU32(static_cast<std::uint32_t>(reply->text.size()));
    writer.writeString(reply->text);
    writer.writeU32(static_cast<std::uint32_t>(reply->senderUid.size()));
    writer.writeString(reply->senderUid);
    return encodeBase64(writer.data());
}

std::optional<qq::ReplyQuote> decodeReply(std::string_view field)
{
    const auto bytes = decodeBase64(std::string(field));
    if (bytes.size() < 24) return std::nullopt;
    qq::BinaryReader reader(bytes);
    const auto sequence = reader.readU64();
    const auto sender = reader.readU64();
    const auto messageId = reader.readU64();
    const auto text = reader.readLengthPrefixedU32();
    const auto senderUid = reader.readLengthPrefixedU32();
    return qq::ReplyQuote{
        sequence, sender, messageId,
        std::string(senderUid.begin(), senderUid.end()),
        std::string(text.begin(), text.end())};
}

std::string cleanField(std::string text)
{
    for (char &character : text) {
        if (character == '\t' || character == '\n' || character == '\r') {
            character = ' ';
        }
    }
    return text;
}

std::string cachePath()
{
    const char *home = std::getenv("HOME");
    return std::string(home ? home : "/tmp") + "/.cache/qq-login-api/session.bin";
}

template <typename Writer>
void writeBlob(Writer &writer, const Bytes &value)
{
    writer.writeU32(static_cast<std::uint32_t>(value.size()));
    writer.writeBytes(value);
}

void writeBlob(BinaryWriter &writer, const std::string &value)
{
    writeBlob(writer, Bytes(value.begin(), value.end()));
}

std::string localHostName()
{
    std::array<char, 256> hostname{};
    if (::gethostname(hostname.data(), hostname.size() - 1) == 0) {
        hostname.back() = '\0';
        if (hostname[0]) return hostname.data();
    }
    return "Linux";
}

std::optional<qq::wtlogin::SessionState> readSessionFile()
{
    std::ifstream file(cachePath(), std::ios::binary);
    if (!file) return std::nullopt;
    Bytes data((std::istreambuf_iterator<char>(file)),
               std::istreambuf_iterator<char>());
    if (data.size() < 4 || std::string(data.begin(), data.begin() + 4) != "QQN1") {
        return std::nullopt;
    }
    try {
        qq::BinaryReader reader(data.data() + 4, data.size() - 4);
        auto blob = [&] { return reader.readLengthPrefixedU32(); };
        qq::wtlogin::SessionState state;
        state.uin = reader.readU64();
        state.guid = blob();
        state.randomKey = blob();
        state.keyPair.privateKey = blob();
        state.keyPair.publicKey = blob();
        state.keyPair.compressedPublicKey = blob();
        state.tgtgtKey = blob();
        state.a1 = blob();
        state.a1Key = blob();
        state.a2 = blob();
        state.a2Key = blob();
        state.d2 = blob();
        state.d2Key = blob();
        state.skey = blob();
        state.st = blob();
        state.stKey = blob();
        state.wtSessionTicket = blob();
        state.wtSessionTicketKey = blob();
        const Bytes uid = blob();
        state.uid.assign(uid.begin(), uid.end());
        state.deviceName = localHostName();
        state.connectionSequence =
            static_cast<std::uint32_t>(std::time(nullptr));
        if (state.uin == 0 || state.guid.size() != 16
            || state.d2.empty() || state.d2Key.size() != 16) {
            return std::nullopt;
        }
        return state;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

bool writeSessionFile(const qq::wtlogin::SessionState &state)
{
    BinaryWriter writer;
    writer.writeBytes({'Q', 'Q', 'N', '1'});
    writer.writeU64(state.uin);
    writeBlob(writer, state.guid);
    writeBlob(writer, state.randomKey);
    writeBlob(writer, state.keyPair.privateKey);
    writeBlob(writer, state.keyPair.publicKey);
    writeBlob(writer, state.keyPair.compressedPublicKey);
    writeBlob(writer, state.tgtgtKey);
    writeBlob(writer, state.a1);
    writeBlob(writer, state.a1Key);
    writeBlob(writer, state.a2);
    writeBlob(writer, state.a2Key);
    writeBlob(writer, state.d2);
    writeBlob(writer, state.d2Key);
    writeBlob(writer, state.skey);
    writeBlob(writer, state.st);
    writeBlob(writer, state.stKey);
    writeBlob(writer, state.wtSessionTicket);
    writeBlob(writer, state.wtSessionTicketKey);
    writeBlob(writer, state.uid);

    constexpr std::size_t kMaxSessionFileBytes = 100 * 1024 * 1024;
    if (writer.data().size() > kMaxSessionFileBytes) return false;
    const std::string path = cachePath();
    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(),
                                        directoryError);
    if (directoryError) return false;
    std::string temporaryPath = path + ".XXXXXX";
    const int fd = ::mkostemp(temporaryPath.data(), O_CLOEXEC);
    if (fd < 0) return false;
    const auto &bytes = writer.data();
    std::size_t offset = 0;
    bool success = true;
    while (offset < bytes.size()) {
        const ssize_t count =
            ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (count <= 0) {
            if (count < 0 && errno == EINTR) continue;
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(count);
    }
    if (success) success = ::fsync(fd) == 0;
    if (::close(fd) != 0) success = false;
    if (success) success = ::rename(temporaryPath.c_str(), path.c_str()) == 0;
    if (!success) ::unlink(temporaryPath.c_str());
    return success;
}

std::vector<std::string_view> splitTabs(const std::string &line)
{
    std::vector<std::string_view> fields;
    std::string_view view(line);
    std::size_t start = 0;
    for (;;) {
        const std::size_t tab = view.find('\t', start);
        if (tab == std::string_view::npos) {
            fields.push_back(view.substr(start));
            break;
        }
        fields.push_back(view.substr(start, tab - start));
        start = tab + 1;
    }
    return fields;
}
} // namespace

QqLoginApi::QqLoginApi() = default;

QqLoginApi::~QqLoginApi()
{
    shutdown();
    if (eventReadFd_ >= 0) {
        ::close(eventReadFd_);
    }
    if (eventWriteFd_ >= 0) {
        ::close(eventWriteFd_);
    }
    if (workerWakeFd_ >= 0) ::close(workerWakeFd_);
}

bool QqLoginApi::start(bool resume)
{
    if (worker_.joinable()) return true;
    int events[2];
    if (::pipe2(events, O_CLOEXEC) != 0) {
        fail("无法创建进程内通信通道");
        return false;
    }
    workerWakeFd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (workerWakeFd_ < 0) {
        ::close(events[0]);
        ::close(events[1]);
        fail("无法创建工作线程唤醒通道");
        return false;
    }
    eventReadFd_ = events[0];
    eventWriteFd_ = events[1];
    ::fcntl(eventReadFd_, F_SETFL, ::fcntl(eventReadFd_, F_GETFL, 0) | O_NONBLOCK);
    ::fcntl(eventWriteFd_, F_SETFL, ::fcntl(eventWriteFd_, F_GETFL, 0) | O_NONBLOCK);
    stopRequested_ = false;
    restartRequested_ = false;
    cancelRequested_ = false;
    worker_ = std::thread(&QqLoginApi::workerLoop, this, resume);
    return true;
}

void QqLoginApi::refresh()
{
    cancelRequested_ = false;
    restartRequested_ = true;
    wakeWorker();
    if (onQrCode) onQrCode({}, {});
    setState(State::Starting, "正在刷新二维码…");
}

void QqLoginApi::cancel()
{
    cancelRequested_ = true;
    wakeWorker();
    setState(State::Cancelled, "已取消登录");
}

void QqLoginApi::sendMessage(std::uint64_t uin, const std::string &uid,
                             const std::string &text, int type,
                             std::optional<qq::ReplyQuote> reply,
                             std::vector<qq::MentionTarget> mentions,
                             std::vector<qq::FaceSpan> faces)
{
    if (uin == 0 || text.empty() || (type == 166 && uid.empty())) return;
    const std::lock_guard lock(outgoingMutex_);
    OutgoingMessage message;
    message.uin = uin;
    message.uid = uid;
    message.text = text;
    message.type = type;
    message.reply = std::move(reply);
    message.mentions = std::move(mentions);
    message.faces = std::move(faces);
    outgoing_.push_back(std::move(message));
    wakeWorker();
}

void QqLoginApi::sendImage(std::uint64_t uin, const std::string &uid,
                           std::vector<std::uint8_t> image, int type,
                           std::uint32_t width, std::uint32_t height,
                           std::uint32_t pictureFormat, std::uint64_t localId)
{
    if (uin == 0 || image.empty() || image.size() > 8 * 1024 * 1024
        || width == 0 || height == 0
        || (type == 166 && uid.empty())) return;
    const std::lock_guard lock(outgoingMutex_);
    OutgoingMessage message;
    message.uin = uin;
    message.uid = uid;
    message.type = type;
    message.image = std::move(image);
    message.width = width;
    message.height = height;
    message.pictureFormat = pictureFormat;
    message.localId = localId;
    message.imageMessage = true;
    outgoing_.push_back(std::move(message));
    wakeWorker();
}

std::uint32_t QqLoginApi::sendBatch(std::uint64_t uin, const std::string &uid,
                           const std::string &text,
                           std::vector<ImageSend> images, int type,
                           std::uint64_t localId,
                           std::optional<qq::ReplyQuote> reply,
                           std::vector<qq::MentionTarget> mentions)
{
    if (uin == 0 || images.empty() || (type == 166 && uid.empty())) return 0;
    // Allocate the wire nonce before enqueueing so an early push can be matched.
    std::uint32_t random = 0;
    do {
        const auto bytes = qq::crypto::randomBytes(sizeof(random));
        std::memcpy(&random, bytes.data(), sizeof(random));
    } while (!random);
    const std::lock_guard lock(outgoingMutex_);
    OutgoingMessage message;
    message.uin = uin;
    message.uid = uid;
    message.text = text;
    message.type = type;
    message.imageBatch = std::move(images);
    message.localId = localId;
    message.batchMessage = true;
    message.imageRandom = random;
    message.reply = std::move(reply);
    message.mentions = std::move(mentions);
    message.queuedAt = std::chrono::steady_clock::now();
    outgoing_.push_back(std::move(message));
    wakeWorker();
    return random;
}

void QqLoginApi::sendFile(std::uint64_t uin, const std::string &uid,
                          const std::string &path, int type,
                          std::uint64_t localId)
{
    if (uin == 0 || path.empty() || localId == 0
        || (type == 166 && uid.empty())) {
        return;
    }
    const std::lock_guard lock(outgoingMutex_);
    OutgoingMessage message;
    message.uin = uin;
    message.uid = uid;
    message.type = type;
    message.localId = localId;
    message.fileMessage = true;
    message.filePath = path;
    outgoing_.push_back(std::move(message));
    wakeWorker();
}

void QqLoginApi::loadHistory(std::uint64_t uin, const std::string &uid,
                             int type, qq::HistoryCursor cursor)
{
    if (uin == 0 || (type == 166 && uid.empty())
        || (type == 82 && cursor.position == 0)) return;
    const std::lock_guard lock(historyMutex_);
    historyRequests_.push_back(
        {uin, uid, type, cursor, std::chrono::steady_clock::now()});
    wakeWorker();
}

void QqLoginApi::recoverVoiceUrl(std::uint64_t id, std::uint64_t chatUin,
                                 const std::string &peerUid, qq::VoiceMessageKey key)
{
    std::lock_guard lock(voiceUrlMutex_);
    voiceUrlRequest_ = VoiceUrlRequest{id, chatUin, peerUid, key};
    wakeWorker();
}

void QqLoginApi::resolveFileUrl(
    std::uint64_t localId, std::uint64_t chatUin, int type,
    const std::string &peerUid, const std::string &fileId,
    const std::string &fileUuid, const std::string &fileHash,
    const std::string &fileMd5, const std::string &fileName,
    std::uint64_t fileSize)
{
    if (localId == 0 || chatUin == 0
        || (type == 82 && fileId.empty())
        || (type != 82 && fileUuid.empty())) return;
    const std::lock_guard lock(fileUrlMutex_);
    fileUrlRequests_.push_back({
        localId, chatUin, type, peerUid, fileId, fileUuid,
        fileHash, fileMd5, fileName, fileSize});
    wakeWorker();
}

void QqLoginApi::loadForwarded(std::uint64_t localId,
                               const std::string &resId,
                               std::uint64_t chatUin, int chatType,
                               const std::string &peerUid)
{
    if (localId == 0 || resId.empty()) return;
    const std::lock_guard lock(forwardMutex_);
    forwardRequests_.push_back({localId, resId, chatUin, chatType, peerUid});
    wakeWorker();
}

void QqLoginApi::recallMessage(
    std::uint64_t chatUin, const std::string &peerUid, int type,
    std::uint64_t sequence, std::uint32_t random, std::int64_t time,
    std::uint64_t clientSequence)
{
    if (chatUin == 0 || sequence == 0 || (type != 82 && peerUid.empty())) {
        return;
    }
    const std::lock_guard lock(recallMutex_);
    recallRequests_.push_back({
        chatUin, peerUid, type, sequence, random, time, clientSequence});
    wakeWorker();
}

void QqLoginApi::loadFavoriteFaces()
{
    if (state_ != State::Succeeded) {
        if (onFavoriteFaces) onFavoriteFaces({}, "当前离线，请连接后重试");
        return;
    }
    favoritesRequested_ = true;
    wakeWorker();
}

void QqLoginApi::requestNickname(std::uint64_t uin, bool prioritize)
{
    if (!uin) return;
    const std::lock_guard lock(nicknameMutex_);
    if (prioritize) nicknameRequests_.push_front(uin);
    else nicknameRequests_.push_back(uin);
    wakeWorker();
}

void QqLoginApi::prioritizeNickname(std::uint64_t uin)
{
    const std::lock_guard lock(nicknameMutex_);
    const auto it = std::find(nicknameRequests_.begin(), nicknameRequests_.end(), uin);
    if (it != nicknameRequests_.end())
        std::rotate(nicknameRequests_.begin(), it, std::next(it));
}

void QqLoginApi::watchGroup(std::uint64_t group)
{
    if (watchedGroup_.exchange(group) != group) wakeWorker();
}

void QqLoginApi::wakeWorker()
{
    if (workerWakeFd_ < 0) return;
    while (::eventfd_write(workerWakeFd_, 1) < 0 && errno == EINTR) {}
}

void QqLoginApi::shutdown()
{
    stopRequested_ = true;
    wakeWorker();
    if (worker_.joinable()) worker_.join();
    session_.reset();
}

int QqLoginApi::eventFd() const
{
    return eventReadFd_;
}

void QqLoginApi::readEvents()
{
    char buffer[8192];
    for (;;) {
        const ssize_t count = ::read(eventReadFd_, buffer, sizeof(buffer));
        if (count > 0) {
            inputBuffer_.append(buffer, static_cast<std::size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        break;
    }

    std::size_t newline;
    while ((newline = inputBuffer_.find('\n')) != std::string::npos) {
        const std::string line = inputBuffer_.substr(0, newline);
        inputBuffer_.erase(0, newline + 1);
        const auto fields = splitTabs(line);
        if (fields.empty()) continue;
        const std::string_view kind = fields[0];
        if (kind == "state" && fields.size() >= 2) {
            setState(State::Starting, std::string(fields[1]));
        } else if (kind == "qr" && fields.size() >= 2) {
            Bytes png = decodeBase64(std::string(fields[1]));
            setState(State::WaitingForScan, "请使用手机 QQ 扫描客户端二维码");
            if (onQrCode) {
                onQrCode(std::move(png),
                         fields.size() >= 3 ? std::string(fields[2]) : std::string());
            }
        } else if (kind == "scanned") {
            setState(State::WaitingForConfirm, "已扫描，请在手机上确认登录");
        } else if (kind == "reconnecting" && fields.size() >= 2) {
            setState(State::Reconnecting, "正在重连 · 第 " + std::string(fields[1]) + " 次尝试");
        } else if (kind == "restored") {
            setState(State::Succeeded, "连接已恢复");
        } else if (kind == "offline") {
            setState(State::Offline, "无法连接，请检查网络后重试");
        } else if (kind == "signed_out") {
            setState(State::SignedOut, fields.size() > 1 && fields[1] == "kick"
                ? "账号已被强制下线，可能已在其他设备登录"
                : "无法恢复会话，请重新扫码登录");
        } else if (kind == "favorites" && fields.size() >= 2 && onFavoriteFaces) {
            std::vector<std::string> urls;
            for (std::size_t i = 2; i < fields.size(); ++i) urls.emplace_back(fields[i]);
            onFavoriteFaces(std::move(urls), std::string(fields[1]));
        } else if (kind == "logged_in") {
            setState(State::Succeeded, "已登录");
            if (onLogin) {
                std::string payload =
                    fields.size() >= 2 ? std::string(fields[1]) : "{}";
                if (fields.size() >= 3) {
                    payload += "\t";
                    payload += fields[2];
                }
                onLogin(payload);
            }
        } else if (kind == "nickname" && fields.size() == 3) {
            if (onNickname) onNickname(std::strtoull(std::string(fields[1]).c_str(), nullptr, 10),
                                       decodeText(std::string(fields[2])));
        } else if (kind == "temporary_peer" && fields.size() == 4) {
            if (onTemporaryPeer) {
                onTemporaryPeer(std::strtoull(std::string(fields[1]).c_str(), nullptr, 10),
                                decodeText(std::string(fields[2])), decodeText(std::string(fields[3])));
            }
        } else if (kind == "contact" && fields.size() >= 4) {
            try {
                const std::uint64_t uin =
                    std::stoull(std::string(fields[1]));
                if (onContact) {
                    onContact(uin, std::string(fields[2]),
                              std::string(fields[3]));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "group" && fields.size() >= 3) {
            try {
                const std::uint64_t uin =
                    std::stoull(std::string(fields[1]));
                if (onGroup) onGroup(uin, std::string(fields[2]));
            } catch (const std::exception &) {
            }
        } else if (kind == "contacts_done") {
            if (onContactsDone) {
                onContactsDone(fields.size() >= 2
                                   ? static_cast<std::size_t>(
                                         std::strtoull(std::string(fields[1]).c_str(),
                                                       nullptr, 10))
                                   : 0,
                               fields.size() >= 3 ? std::string(fields[2]) : "");
            }
        } else if ((kind == "message" || kind == "history_message")
                   && fields.size() == 29) {
            try {
                const auto parseUnsigned = [](std::string_view value)
                    -> std::uint64_t {
                    try {
                        return std::stoull(std::string(value));
                    } catch (const std::exception &) {
                        return std::uint64_t{0};
                    }
                };
                const auto parseSigned = [](std::string_view value)
                    -> std::int64_t {
                    try {
                        return std::stoll(std::string(value));
                    } catch (const std::exception &) {
                        return std::int64_t{0};
                    }
                };
                const auto parseInt = [](std::string_view value) {
                    try {
                        return std::stoi(std::string(value));
                    } catch (const std::exception &) {
                        return 0;
                    }
                };
                const std::uint64_t chatUin =
                    parseUnsigned(fields[1]);
                const int type = parseInt(fields[2]);
                const std::uint64_t fromUin =
                    parseUnsigned(fields[3]);
                const std::int64_t time = parseSigned(fields[4]);
                const bool outgoing = fields[5] == "1";
                const auto mediaKind = static_cast<qq::MediaKind>(
                    parseInt(fields[9]));
                if (onMessage) {
                    onMessage(chatUin, type, fromUin, time,
                              std::string(fields[6]), std::string(fields[7]),
                              decodeText(std::string(fields[8])),
                              outgoing, kind == "history_message", mediaKind,
                              decodeText(std::string(fields[10])),
                              decodeText(std::string(fields[11])),
                              fields[12] == "1",
                              fields[13] == "1",
                              parseUnsigned(fields[14]),
                              decodeFaces(fields[15]), decodeReply(fields[16]),
                              decodeText(std::string(fields[17])),
                              parseUnsigned(fields[18]),
                              decodeText(std::string(fields[19])),
                              decodeText(std::string(fields[20])),
                              decodeText(std::string(fields[21])),
                              decodeText(std::string(fields[22])),
                              decodeText(std::string(fields[23])),
                              decodeText(std::string(fields[24])),
                              parseUnsigned(fields[25]),
                              parseUnsigned(fields[26]),
                              parseUnsigned(fields[27]),
                              static_cast<std::uint32_t>(
                                  parseUnsigned(fields[28])));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "history_done" && fields.size() >= 5) {
            try {
                if (onHistoryDone) {
                    onHistoryDone(std::stoull(std::string(fields[1])),
                                  std::stoi(std::string(fields[2])),
                                  {std::stoull(std::string(fields[3])),
                                   static_cast<std::uint32_t>(std::stoul(std::string(fields[4])))},
                                  fields.size() >= 6 ? std::string(fields[5]) : "");
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "message_failed" && fields.size() >= 3) {
            if (onMessage) {
                onMessage(std::strtoull(std::string(fields[1]).c_str(), nullptr, 10),
                          166, 0, 0, "", "", std::string(fields[2]),
                          true, false, qq::MediaKind::NoMedia, {}, {}, false,
                          false, 0, {}, {}, {}, 0, {}, {}, {}, {}, {}, {}, 0,
                          0, 0, 0);
            }
        } else if ((kind == "file_url" || kind == "voice_url") && fields.size() >= 4) {
            try {
                const auto &callback = kind == "voice_url" ? onVoiceUrl : onFileUrl;
                if (callback) {
                    callback(std::stoull(std::string(fields[1])),
                             decodeText(std::string(fields[2])),
                             std::string(fields[3]));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "file_progress" && fields.size() >= 7) {
            try {
                if (onFileProgress) {
                    onFileProgress(
                        std::stoull(std::string(fields[1])),
                        std::stoull(std::string(fields[2])),
                        std::stoull(std::string(fields[3])),
                        std::stod(std::string(fields[4])),
                        std::stoi(std::string(fields[5])),
                        decodeText(std::string(fields[6])));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "file_sent" && fields.size() >= 11) {
            try {
                if (onFileSent) {
                    onFileSent(
                        std::stoull(std::string(fields[1])),
                        std::stoull(std::string(fields[2])),
                        std::stoi(std::string(fields[3])),
                        decodeText(std::string(fields[4])),
                        std::stoull(std::string(fields[5])),
                        decodeText(std::string(fields[6])),
                        decodeText(std::string(fields[7])),
                        decodeText(std::string(fields[8])),
                        decodeText(std::string(fields[9])),
                        std::stoull(std::string(fields[10])));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "forward_message" && fields.size() >= 20) {
            try {
                if (onForwardMessage) {
                    onForwardMessage(
                        std::stoull(std::string(fields[1])),
                        std::stoull(std::string(fields[2])),
                        fields[3] == "1",
                        decodeText(std::string(fields[4])),
                        decodeText(std::string(fields[5])),
                        std::stoll(std::string(fields[6])),
                        static_cast<qq::MediaKind>(
                            std::stoi(std::string(fields[7]))),
                        decodeText(std::string(fields[8])),
                        decodeText(std::string(fields[9])),
                        std::stoull(std::string(fields[10])),
                        decodeText(std::string(fields[11])),
                        decodeText(std::string(fields[12])),
                        decodeText(std::string(fields[13])),
                        decodeText(std::string(fields[14])),
                        decodeText(std::string(fields[15])),
                        fields[16] == "1",
                        decodeText(std::string(fields[17])),
                        static_cast<std::uint32_t>(
                            std::stoul(std::string(fields[18]))),
                        decodeFaces(fields[19]));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "forward_done" && fields.size() >= 4) {
            try {
                if (onForwardDone) {
                    onForwardDone(
                        std::stoull(std::string(fields[1])),
                        static_cast<std::size_t>(
                            std::stoull(std::string(fields[2]))),
                        std::string(fields[3]));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "message_recalled" && fields.size() >= 5) {
            try {
                if (onRecall) {
                    onRecall(
                        std::stoull(std::string(fields[1])),
                        std::stoi(std::string(fields[2])),
                        std::stoull(std::string(fields[3])),
                        std::string(fields[4]));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "group_status" && fields.size() == 5) {
            if (onGroupStatus) {
                onGroupStatus(std::stoull(std::string(fields[1])), fields[2] == "1",
                              std::stoull(std::string(fields[3])), std::stoull(std::string(fields[4])));
            }
        } else if (kind == "group_roles_reset" && fields.size() == 2) {
            if (onGroupRolesReset) onGroupRolesReset(std::stoull(std::string(fields[1])));
        } else if (kind == "group_role" && fields.size() == 6 && onGroupRole) {
            onGroupRole(std::stoull(std::string(fields[1])), std::stoull(std::string(fields[2])),
                        decodeText(std::string(fields[3])), std::stoi(std::string(fields[4])),
                        decodeText(std::string(fields[5])));
        } else if (kind == "message_send_error" && fields.size() >= 5) {
            try {
                onSendError(
                    std::stoull(std::string(fields[1])),
                    std::stoi(std::string(fields[2])),
                    decodeText(std::string(fields[4])),
                    std::string(fields[3]));
            } catch (const std::exception &) {
            }
        } else if (kind == "image_sent" && fields.size() == 6) {
            try {
                if (onImageSent) {
                    onImageSent(
                        std::stoull(std::string(fields[1])),
                        std::stoi(std::string(fields[2])),
                        std::stoull(std::string(fields[3])),
                        qq::ImageReceipt{std::stoull(std::string(fields[4])),
                                         std::stoull(std::string(fields[5]))});
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "image_send_error" && fields.size() >= 5) {
            try {
                if (onImageSendError) {
                    onImageSendError(
                        std::stoull(std::string(fields[1])),
                        std::stoi(std::string(fields[2])),
                        std::stoull(std::string(fields[3])),
                        std::string(fields[4]));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "recent" && fields.size() >= 6) {
            try {
                const std::uint64_t uin = std::stoull(std::string(fields[1]));
                const int type = std::stoi(std::string(fields[2]));
                const std::string name(fields[3]);
                const std::string lastText(fields[4]);
                const std::int64_t time = std::stoll(std::string(fields[5]));
                const std::uint64_t lastSequence =
                    fields.size() >= 7
                        ? std::stoull(std::string(fields[6])) : 0;
                const int unreadCount = fields.size() >= 8
                    ? std::stoi(std::string(fields[7])) : 0;
                const bool muted = fields.size() >= 9 && fields[8] == "1";
                const bool muteKnown = fields.size() >= 10 && fields[9] == "1";
                if (onRecent) {
                    onRecent(uin, type, name, lastText, time, lastSequence,
                             unreadCount, muted, muteKnown);
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "pinned" && fields.size() >= 5) {
            try {
                const int order = std::stoi(std::string(fields[1]));
                const int type = std::stoi(std::string(fields[2]));
                const std::uint64_t uin =
                    std::stoull(std::string(fields[3]));
                if (onPinned) {
                    onPinned(order, type, uin, std::string(fields[4]));
                }
            } catch (const std::exception &) {
            }
        } else if (kind == "cancelled") {
            if (onQrCode) onQrCode({}, {});
            setState(State::Cancelled, "已取消登录");
        } else if (kind == "failed") {
            if (onQrCode) onQrCode({}, {});
            fail(fields.size() >= 2 ? std::string(fields[1]) : "QQ 登录失败");
        }
    }
}

void QqLoginApi::workerLoop(bool resume)
{
    bool requestNewCode = true;
    bool scanReported = false;
    bool attemptedResume = !resume;
    auto sleepShort = [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
    };

    while (!stopRequested_) {
        if (cancelRequested_.exchange(false)) {
            if (session_) session_->close();
            emitEvent("cancelled");
            requestNewCode = false;
            scanReported = false;
        }
        if (restartRequested_.exchange(false)) {
            if (session_) session_->close();
            session_.reset();
            requestNewCode = true;
            scanReported = false;
        }
        if (!requestNewCode) {
            sleepShort();
            continue;
        }

        if (!attemptedResume) {
            attemptedResume = true;
            if (const auto saved = readSessionFile()) {
                try {
                    emitState("正在恢复已保存的 QQ 会话…");
                    session_ = std::make_unique<qq::wtlogin::Session>();
                    session_->state() = *saved;
                    if (!session_->connect()) {
                        throw std::runtime_error("无法连接 QQ 登录服务器");
                    }
                    enterOnline(saved->uin);
                    requestNewCode = false;
                    continue;
                } catch (const std::exception &) {
                    if (session_ && session_->kicked()) {
                        reportSignOut();
                        requestNewCode = false;
                        continue;
                    }
                    if (session_) session_->close();
                    session_.reset();
                    emitState("未能恢复会话，正在准备扫码登录…");
                }
            }
        }

        try {
            emitState("正在连接 QQ 登录服务器…");
            session_ = std::make_unique<qq::wtlogin::Session>();
            if (!session_->connect()) {
                throw std::runtime_error("无法连接 QQ 登录服务器");
            }
            emitState("正在请求登录二维码…");
            const auto qr = session_->requestQrCode();
            const Bytes png = qq::qrcode::encodePng(qr.url);
            emitEvent("qr\t" + encodeBase64(png) + "\t" + cleanField(qr.url));
            requestNewCode = false;
            scanReported = false;

            while (!stopRequested_ && !restartRequested_ && !cancelRequested_) {
                const auto poll = session_->poll();
                if (poll.state == qq::wtlogin::PollState::WaitingForConfirm
                    && !scanReported) {
                    scanReported = true;
                    emitEvent("scanned");
                }
                if (poll.state == qq::wtlogin::PollState::Confirmed) {
                    emitState("手机已确认，正在完成 QQ 登录…");
                    const auto result = session_->finishLogin(poll);
                    if (!result.success) {
                        throw std::runtime_error(result.message);
                    }
                    enterOnline(poll.uin);
                    requestNewCode = false;
                    break;
                }
                if (poll.state == qq::wtlogin::PollState::Expired
                    || poll.state == qq::wtlogin::PollState::Cancelled
                    || poll.state == qq::wtlogin::PollState::Invalid) {
                    emitFatal("二维码已失效，请刷新");
                    requestNewCode = false;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1200));
            }
        } catch (const std::exception &error) {
            if (session_ && session_->kicked()) {
                reportSignOut();
            } else if (!stopRequested_ && !restartRequested_) {
                emitFatal(error.what());
            }
            if (session_) session_->close();
            session_.reset();
            requestNewCode = false;
            scanReported = false;
        }
    }
}

void QqLoginApi::enterOnline(std::uint64_t uin)
{
    emittedPinned_.clear();
    mutedGroups_.clear();
    managedGroups_.clear();
    std::string onlineMessage;
    if (!session_->registerOnline(onlineMessage)) {
        throw std::runtime_error(
            onlineMessage.empty() ? "QQ 会话无法在线注册" : onlineMessage);
    }
    saveSession();
    emitEvent("logged_in\tuin=" + std::to_string(uin)
              + "\tdevice=" + cleanField(session_->state().deviceName));
    syncContacts();
    int attempt = 0;
    for (;;) {
        const auto started = std::chrono::steady_clock::now();
        messageLoop();
        if (stopRequested_ || restartRequested_ || cancelRequested_ || session_->kicked()) return;
        // A server that accepts registration and immediately drops the socket
        // must not cause an unbounded reconnect loop.
        if (std::chrono::steady_clock::now() - started >= std::chrono::minutes(1)) attempt = 0;
        if (!recoverConnection(attempt)) return;
        emitEvent("restored");
        syncContacts();
    }
}

void QqLoginApi::reportSignOut()
{
    session_->close();
    emitEvent(session_->kicked() ? "signed_out\tkick" : "signed_out\texpired");
    // Do not resume a revoked ticket on the next launch. A different login
    // may already have replaced the cached session.
    if (!session_->kicked()) return;
    const auto saved = readSessionFile();
    if (saved && saved->uin == session_->state().uin && saved->d2 == session_->state().d2) {
        ::unlink(cachePath().c_str());
    }
}

void QqLoginApi::retryConnection()
{
    if (state_ != State::Offline) return;
    setState(State::Reconnecting, "正在重新连接…");
    retryRequested_ = true;
    wakeWorker();
}

bool QqLoginApi::recoverConnection(int &attempt)
{
    using namespace std::chrono;
    constexpr int delays[] = {1, 2, 4, 8, 16};
    const auto interrupted = [&] { return stopRequested_ || restartRequested_ || cancelRequested_; };
    while (!interrupted()) {
        session_->close();
        if (session_->kicked()) {
            reportSignOut();
            return false;
        }
        const bool manual = attempt >= static_cast<int>(std::size(delays));
        if (manual) emitEvent("offline");
        else emitEvent("reconnecting\t" + std::to_string(attempt + 1));
        const auto deadline = steady_clock::now() + seconds(manual ? 0 : delays[attempt]);
        while (!interrupted()) {
            if (manual && retryRequested_.exchange(false)) {
                attempt = 0;
                emitEvent("reconnecting\t1");
                break;
            }
            const auto left = ceil<milliseconds>(deadline - steady_clock::now()).count();
            if (!manual && left <= 0) break;
            pollfd wake{workerWakeFd_, POLLIN, 0};
            if (::poll(&wake, 1, manual ? -1 : static_cast<int>(left)) > 0) {
                eventfd_t count{};
                ::eventfd_read(workerWakeFd_, &count);
            }
        }
        if (interrupted()) return false;
        ++attempt;
        try {
            if (!session_->connect()) continue;
            std::string message;
            if (session_->registerOnline(message)) return !interrupted();
            if (message.empty()) continue;
            reportSignOut();
            return false;
        } catch (const std::exception &) {
            // Recheck the terminal push flag before attempting another connection.
        }
    }
    return false;
}

void QqLoginApi::syncContacts()
{
    try {
        const auto contacts = session_->fetchChatContacts();
        const auto groups = session_->fetchChatGroups();
        uinByUid_.clear();
        emitEvent("contacts_begin\t"
                  + std::to_string(contacts.size() + groups.size()));
        for (const auto &contact : contacts) {
            if (!contact.uid.empty()) uinByUid_[contact.uid] = contact.uin;
            emitEvent("contact\t" + std::to_string(contact.uin) + "\t"
                      + cleanField(contact.nickname) + "\t"
                      + cleanField(contact.uid));
        }
        for (const auto &group : groups) {
            emitEvent("group\t" + std::to_string(group.uin) + "\t"
                      + cleanField(group.name));
        }
        emitEvent("contacts_done\t"
                  + std::to_string(contacts.size() + groups.size())
                  + "\t好友与群列表同步完成");
    } catch (const std::exception &error) {
        emitEvent("contacts_done\t0\t" + cleanField(error.what()));
    }
}

bool QqLoginApi::takeOutgoing(OutgoingMessage &out, bool fileBusy, bool imageBusy)
{
    // The file and image futures are independent. Skip only a busy upload
    // kind, preserving FIFO within each kind and keeping text dispatchable.
    const std::lock_guard lock(outgoingMutex_);
    const auto next = std::find_if(outgoing_.begin(), outgoing_.end(),
        [fileBusy, imageBusy](const OutgoingMessage &message) {
            if (message.fileMessage) return !fileBusy;
            if (message.batchMessage || message.imageMessage) return !imageBusy;
            return true;
        });
    if (next == outgoing_.end()) return false;
    out = std::move(*next);
    outgoing_.erase(next);
    return true;
}

void QqLoginApi::messageLoop()
{
    using Clock = std::chrono::steady_clock;
    constexpr auto historyInterval = std::chrono::milliseconds(300);
    auto nextHistoryAt = Clock::time_point::min();
    struct PendingBatch
    {
        OutgoingMessage message;
        std::future<qq::wtlogin::BatchUploadData> future;
        Clock::time_point started;
    };
    std::optional<PendingBatch> pendingBatch;
    struct PendingFile
    {
        OutgoingMessage message;
        std::future<qq::wtlogin::FileUploadData> future;
        std::optional<qq::wtlogin::FileUploadData> prepared;
        std::string_view stage = "校验文件";
    };
    std::optional<PendingFile> pendingFile;
    disconnected_ = false;
    const auto requireWritable = [&](const OutgoingMessage &message) {
        if (message.type == 82 && mutedGroups_.contains(message.uin)
            && !managedGroups_.contains(message.uin)) {
            throw std::runtime_error("本群已开启全员禁言");
        }
    };
    std::uint64_t lastGroup = 0;
    auto nextGroupCheck = Clock::time_point::min();
    auto nextRoles = Clock::time_point::min();
    Bytes memberCookie;
    std::vector<qq::wtlogin::GroupMemberRole> badges;
    int memberPages = 0;
    auto nextNickname = Clock::time_point::min();
    auto nextHeartbeat = Clock::now() + std::chrono::seconds(30);
    while (session_->isOpen() && !stopRequested_ && !restartRequested_ && !cancelRequested_) {
        if (Clock::now() >= nextHeartbeat) {
            try {
                const auto interval = session_->heartbeatSeconds();
                nextHeartbeat = Clock::now() + std::chrono::seconds(interval);
            } catch (const std::exception &) {
                if (!session_->isOpen()) break;
                // A service error or malformed response is not a TCP failure.
                nextHeartbeat = Clock::now() + std::chrono::seconds(60);
            }
        }
        eventfd_t wakeCount{};
        while (::eventfd_read(workerWakeFd_, &wakeCount) < 0 && errno == EINTR) {}
        if (favoritesRequested_.exchange(false)) {
            try {
                std::string event = "favorites\t";
                for (const auto &url : session_->fetchFavoriteFaces()) event += "\t" + url;
                emitEvent(event);
            } catch (const std::exception &) {
                emitEvent("favorites\t收藏同步失败，请稍后重试");
                if (!session_->isOpen()) break;
            }
        }
        const auto group = watchedGroup_.load();
        if (group != lastGroup) {
            memberCookie.clear();
            badges.clear();
            memberPages = 0;
            nextRoles = Clock::time_point::min();
        }
        if (group && (group != lastGroup || Clock::now() >= nextGroupCheck)) {
            nextGroupCheck = Clock::now() + std::chrono::seconds(30);
            try {
                const auto status = session_->fetchGroupStatus(group);
                if (status.allMuted && status.owner != session_->state().uin) {
                    if (mutedGroups_.insert(group).second) nextRoles = Clock::time_point::min();
                } else mutedGroups_.erase(group);
                emitEvent("group_status\t" + std::to_string(group) + "\t"
                          + (status.allMuted ? "1" : "0") + "\t"
                          + std::to_string(status.members) + "\t" + std::to_string(status.owner));
            } catch (const std::exception &) {
                if (!session_->isOpen()) break;
                // A failed refresh must not clear a previously confirmed mute.
                if (std::getenv("QQ_PROTOCOL_DEBUG")) std::fprintf(stderr, "group status unavailable\n");
            }
        }
        lastGroup = group;
        if (pendingFile
            && pendingFile->future.wait_for(std::chrono::milliseconds(0))
                   == std::future_status::ready) {
            try {
                const auto localId = pendingFile->message.localId;
                if (!pendingFile->prepared) {
                    auto hashed = pendingFile->future.get();
                    pendingFile->stage = "申请上传";
                    pendingFile->prepared = session_->prepareFileUpload(
                        pendingFile->message.uin,
                        pendingFile->message.uid,
                        std::move(hashed),
                        pendingFile->message.type);
                    const auto file = *pendingFile->prepared;
                    emitEvent("file_progress\t" + std::to_string(localId)
                              + "\t0\t" + std::to_string(file.size)
                              + "\t0\t2\t");
                    pendingFile->future = std::async(
                        std::launch::async, [this, file, localId]() mutable {
                            const auto started = Clock::now();
                            auto lastReport = started;
                            std::deque<std::pair<Clock::time_point, std::uint64_t>> samples{{started, 0}};
                            qq::wtlogin::uploadFileData(
                                file, [this, localId, &file, &samples,
                                       &lastReport](std::uint64_t bytes) {
                                    const auto now = Clock::now();
                                    if (bytes != file.size
                                        && now - lastReport
                                            < std::chrono::milliseconds(200)) {
                                        return;
                                    }
                                    lastReport = now;
                                    while (samples.size() > 1 && now - samples[1].first >= std::chrono::seconds(2))
                                        samples.pop_front();
                                    const auto [since, previous] = samples.front();
                                    const double elapsed = std::chrono::duration<double>(now - since).count();
                                    const double speed = elapsed > 0 ? (bytes - previous) / elapsed : 0;
                                    samples.emplace_back(now, bytes);
                                    emitEvent(
                                        "file_progress\t"
                                        + std::to_string(localId) + "\t"
                                        + std::to_string(bytes) + "\t"
                                        + std::to_string(file.size) + "\t"
                                        + std::to_string(speed) + "\t3\t");
                                },
                                [this] {
                                    return stopRequested_ || restartRequested_
                                        || cancelRequested_ || disconnected_;
                                });
                            wakeWorker();
                            return file;
                        });
                    pendingFile->stage = "上传文件";
                    continue;
                }
                const auto file = pendingFile->future.get();
                pendingFile->stage = "提交文件消息";
                requireWritable(pendingFile->message);
                const auto sent = session_->finishFileUpload(
                    pendingFile->message.uin, pendingFile->message.uid, file);
                emitEvent("file_sent\t" + std::to_string(localId) + "\t"
                          + std::to_string(pendingFile->message.uin) + "\t"
                          + std::to_string(pendingFile->message.type) + "\t"
                          + encodeText(file.name) + "\t"
                          + std::to_string(file.size) + "\t"
                          + encodeText(sent.fileId) + "\t"
                          + encodeText(sent.fileUuid) + "\t"
                          + encodeText(sent.fileHash) + "\t"
                          + encodeText(sent.fileMd5) + "\t"
                          + std::to_string(sent.sequence));
                emitEvent("file_progress\t" + std::to_string(localId)
                          + "\t" + std::to_string(file.size) + "\t"
                          + std::to_string(file.size) + "\t0\t4\t");
            } catch (const std::exception &error) {
                const auto reason =
                    std::string(pendingFile->stage) + "：" + error.what();
                if (std::getenv("QQ_PROTOCOL_DEBUG")) {
                    std::fprintf(stderr, "file send failed: %s\n", reason.c_str());
                }
                emitEvent("file_progress\t"
                          + std::to_string(pendingFile->message.localId)
                          + "\t0\t0\t0\t5\t" + encodeText(reason));
            }
            pendingFile.reset();
        }
        if (pendingBatch
            && pendingBatch->future.wait_for(std::chrono::milliseconds(0))
                == std::future_status::ready) {
            try {
                const auto upload = pendingBatch->future.get();
                requireWritable(pendingBatch->message);
                const auto uploadedAt = Clock::now();
                const auto receipt =
                    session_->sendPreparedBatchMessage(
                        pendingBatch->message.imageRandom,
                        pendingBatch->message.uin, pendingBatch->message.uid,
                        pendingBatch->message.text, upload,
                        pendingBatch->message.type,
                        pendingBatch->message.reply,
                        pendingBatch->message.mentions);
                if (std::getenv("QQ_IMAGE_SEND_DEBUG")) {
                    std::fprintf(stderr, "image send upload_ms=%lld message_ms=%lld\n",
                        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                            uploadedAt - pendingBatch->started).count()),
                        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                            Clock::now() - uploadedAt).count()));
                }
                emitEvent(
                    "image_sent\t" + std::to_string(pendingBatch->message.uin)
                    + "\t" + std::to_string(pendingBatch->message.type)
                    + "\t" + std::to_string(pendingBatch->message.localId)
                    + "\t" + std::to_string(receipt.sequence)
                    + "\t" + std::to_string(receipt.alternate));
            } catch (const std::exception &error) {
                emitEvent(
                    "image_send_error\t"
                    + std::to_string(pendingBatch->message.uin) + "\t"
                    + std::to_string(pendingBatch->message.type) + "\t"
                    + std::to_string(pendingBatch->message.localId) + "\t"
                    + cleanField(error.what()));
            }
            pendingBatch.reset();
        }
        OutgoingMessage outgoing;
        const bool hasOutgoing = takeOutgoing(outgoing, pendingFile.has_value(),
                                              pendingBatch.has_value());
        if (hasOutgoing) {
            try {
                requireWritable(outgoing);
                std::uint64_t sentSequence = 0;
                if (outgoing.fileMessage) {
                    const auto localId = outgoing.localId;
                    emitEvent("file_progress\t" + std::to_string(localId)
                              + "\t0\t0\t0\t1\t");
                    pendingFile.emplace();
                    pendingFile->message = std::move(outgoing);
                    pendingFile->future = std::async(
                        std::launch::async,
                        [this, path = pendingFile->message.filePath] {
                            // Always wake the worker: the message loop sleeps on
                            // the eventfd and would otherwise stay stuck at
                            // "校验中" until unrelated traffic arrives.
                            struct Wake
                            {
                                QqLoginApi *api;
                                ~Wake() { api->wakeWorker(); }
                            } wake{this};
                            return qq::wtlogin::hashUploadFile(path, [this] {
                                return stopRequested_ || restartRequested_
                                    || cancelRequested_ || disconnected_;
                            });
                        });
                } else if (outgoing.batchMessage) {
                    const auto started = Clock::now();
                    if (std::getenv("QQ_IMAGE_SEND_DEBUG")) {
                        std::fprintf(stderr, "image send count=%zu queue_ms=%lld\n",
                            outgoing.imageBatch.size(),
                            static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                started - outgoing.queuedAt).count()));
                    }
                    std::vector<qq::wtlogin::ImageAttachment> attachments;
                    attachments.reserve(outgoing.imageBatch.size());
                    for (auto &image : outgoing.imageBatch) {
                        attachments.push_back({
                            std::move(image.bytes), image.width, image.height,
                            image.pictureFormat});
                    }
                    auto uploadFuture = session_->beginBatchImageUpload(
                        outgoing.uin, outgoing.uid, std::move(attachments), outgoing.type,
                        [this] { wakeWorker(); });
                    pendingBatch.emplace(std::move(outgoing),
                                         std::move(uploadFuture), started);
                } else if (outgoing.imageMessage) {
                    const std::uint64_t sequence = outgoing.type == 82
                        ? session_->sendGroupImageMessage(
                              outgoing.uin, outgoing.image,
                              outgoing.width, outgoing.height,
                              outgoing.pictureFormat)
                        : session_->sendImageMessage(
                              outgoing.uin, outgoing.uid, outgoing.image,
                              outgoing.width, outgoing.height,
                              outgoing.pictureFormat);
                    emitEvent("image_sent\t"
                              + std::to_string(outgoing.uin) + "\t"
                              + std::to_string(outgoing.type) + "\t"
                              + std::to_string(outgoing.localId) + "\t"
                              + std::to_string(sequence) + "\t0");
                } else if (outgoing.type == 82) {
                    sentSequence = session_->sendGroupTextMessage(
                        outgoing.uin, outgoing.text, outgoing.reply,
                        outgoing.mentions, outgoing.faces);
                } else {
                    sentSequence = session_->sendTextMessage(
                        outgoing.uin, outgoing.uid, outgoing.text,
                        outgoing.reply, outgoing.mentions, outgoing.faces);
                }
                if (!outgoing.fileMessage && !outgoing.imageMessage
                    && !outgoing.batchMessage) {
                    qq::wtlogin::IncomingMessage sent;
                    sent.chatUin = outgoing.uin;
                    sent.type = outgoing.type;
                    sent.fromUin = session_->state().uin;
                    sent.fromUid = session_->state().uid;
                    sent.toUid = outgoing.uid;
                    sent.time = static_cast<std::int64_t>(std::time(nullptr));
                    sent.outgoing = true;
                    sent.text = outgoing.text;
                    sent.sequence = sentSequence;
                    sent.reply = outgoing.reply;
                    sent.faces = outgoing.faces;
                    emitIncomingMessage(sent, false);
                }
            } catch (const std::exception &error) {
                if (std::getenv("QQ_PROTOCOL_DEBUG")) {
                    std::fprintf(stderr, "message send failed uin=%llu type=%d: %s\n",
                                 static_cast<unsigned long long>(outgoing.uin),
                                 outgoing.type, error.what());
                }
                if (outgoing.fileMessage) {
                    emitEvent("file_progress\t" + std::to_string(outgoing.localId)
                              + "\t0\t0\t0\t5\t" + encodeText(error.what()));
                } else if (outgoing.imageMessage || outgoing.batchMessage) {
                    emitEvent("image_send_error\t"
                              + std::to_string(outgoing.uin) + "\t"
                              + std::to_string(outgoing.type) + "\t"
                              + std::to_string(outgoing.localId) + "\t"
                              + cleanField(error.what()));
                } else {
                    emitEvent("message_send_error\t"
                              + std::to_string(outgoing.uin) + "\t"
                              + std::to_string(outgoing.type) + "\t"
                              + cleanField(error.what()) + "\t"
                              + encodeText(outgoing.text));
                }
            }
        }

        FileUrlRequest fileUrl;
        bool hasFileUrl = false;
        {
            const std::lock_guard lock(fileUrlMutex_);
            if (!fileUrlRequests_.empty()) {
                fileUrl = std::move(fileUrlRequests_.front());
                fileUrlRequests_.pop_front();
                hasFileUrl = true;
            }
        }
        if (hasFileUrl) {
            try {
                qq::wtlogin::IncomingMessage message;
                message.type = fileUrl.type;
                message.chatUin = fileUrl.chatUin;
                message.fileId = fileUrl.fileId;
                message.fileUuid = fileUrl.fileUuid;
                message.fileHash = fileUrl.fileHash;
                message.fileMd5 = fileUrl.fileMd5;
                message.fileName = fileUrl.fileName;
                message.fileSize = fileUrl.fileSize;
                message.mediaKind = qq::MediaKind::File;
                const std::string url =
                    session_->resolveFileUrl(message, fileUrl.peerUid);
                emitEvent("file_url\t" + std::to_string(fileUrl.localId)
                          + "\t" + encodeText(url) + "\t");
            } catch (const std::exception &error) {
                emitEvent("file_url\t" + std::to_string(fileUrl.localId)
                          + "\t\t" + cleanField(error.what()));
            }
        }

        ForwardRequest forward;
        bool hasForward = false;
        {
            const std::lock_guard lock(forwardMutex_);
            if (!forwardRequests_.empty()) {
                forward = std::move(forwardRequests_.front());
                forwardRequests_.pop_front();
                hasForward = true;
            }
        }
        if (hasForward) {
            try {
                const auto messages = session_->fetchForwardedMessages(
                    forward.resId, forward.chatType == 82);
                for (const auto &message : messages) {
                    auto outgoing = qq::wtlogin::withForwardMediaContext(
                        message, forward.chatUin, forward.chatType, forward.peerUid);
                    if ((outgoing.mediaKind == qq::MediaKind::Video
                         || outgoing.mediaKind == qq::MediaKind::Image
                         || outgoing.mediaKind == qq::MediaKind::Voice)
                        && !outgoing.mediaNode.empty()) {
                        std::string refreshedUrl;
                        try {
                            refreshedUrl = session_->refreshMediaUrl(outgoing);
                        } catch (const std::exception &) {
                        }
                        if (std::getenv("QQ_MEDIA_DEBUG")) {
                            std::fprintf(stderr,
                                "forward media refresh kind=%d type=%d has_chat=%d "
                                "has_uid=%d has_node=%d has_existing_url=%d refreshed=%d\n",
                                static_cast<int>(outgoing.mediaKind), outgoing.type,
                                outgoing.chatUin != 0,
                                !outgoing.fromUid.empty() || !outgoing.toUid.empty(),
                                !outgoing.mediaNode.empty(),
                                !outgoing.mediaUrl.empty() || !outgoing.mediaDownloadUrl.empty(),
                                !refreshedUrl.empty());
                        }
                        if (refreshedUrl.empty() && forward.chatUin != 0
                            && (forward.chatType == 82 || !forward.peerUid.empty())) {
                            auto fallback = outgoing;
                            fallback.type = forward.chatType;
                            fallback.chatUin = forward.chatUin;
                            if (fallback.type == 166) {
                                if (fallback.outgoing) fallback.toUid = forward.peerUid;
                                else fallback.fromUid = forward.peerUid;
                            }
                            if (fallback.type != outgoing.type
                                || fallback.chatUin != outgoing.chatUin
                                || fallback.fromUid != outgoing.fromUid
                                || fallback.toUid != outgoing.toUid) {
                                try {
                                    refreshedUrl = session_->refreshMediaUrl(fallback);
                                } catch (const std::exception &) {
                                }
                                if (std::getenv("QQ_MEDIA_DEBUG")) {
                                    std::fprintf(stderr, "forward media context_retry=%d\n",
                                                 !refreshedUrl.empty());
                                }
                            }
                        }
                        if (!refreshedUrl.empty()) {
                            if (outgoing.mediaKind == qq::MediaKind::Video) {
                                outgoing.mediaDownloadUrl = refreshedUrl;
                            } else {
                                outgoing.mediaUrl = refreshedUrl;
                            }
                        }
                    }
                    const bool needsUrl =
                        !outgoing.fileUuid.empty()
                        && ((outgoing.mediaKind == qq::MediaKind::Image
                             && outgoing.mediaUrl.empty())
                            || (outgoing.mediaKind == qq::MediaKind::Video
                                && outgoing.mediaDownloadUrl.empty())
                            || (outgoing.mediaKind == qq::MediaKind::File
                                && outgoing.mediaDownloadUrl.empty()));
                    if (needsUrl) {
                        try {
                            const std::string peerUid = outgoing.outgoing
                                ? outgoing.toUid : outgoing.fromUid;
                            const std::string url =
                                session_->resolveFileUrl(outgoing, peerUid);
                            if (outgoing.mediaKind == qq::MediaKind::Image) {
                                outgoing.mediaUrl = url;
                            } else {
                                outgoing.mediaDownloadUrl = url;
                            }
                        } catch (const std::exception &) {
                        }
                    }
                    const std::string sender = !outgoing.senderName.empty()
                        ? outgoing.senderName
                        : outgoing.outgoing ? "我"
                        : std::to_string(outgoing.fromUin);
                    emitEvent(
                        "forward_message\t"
                        + std::to_string(forward.localId) + "\t"
                        + std::to_string(outgoing.fromUin) + "\t"
                        + (outgoing.outgoing ? "1" : "0") + "\t"
                        + encodeText(sender) + "\t"
                        + encodeText(outgoing.text) + "\t"
                        + std::to_string(outgoing.time) + "\t"
                        + std::to_string(static_cast<int>(outgoing.mediaKind))
                        + "\t" + encodeText(outgoing.mediaUrl) + "\t"
                        + encodeText(outgoing.mediaDownloadUrl) + "\t"
                        + std::to_string(outgoing.fileSize) + "\t"
                        + encodeText(outgoing.fileName) + "\t"
                        + encodeText(outgoing.fileId) + "\t"
                        + encodeText(outgoing.fileUuid) + "\t"
                        + encodeText(outgoing.fileHash) + "\t"
                        + encodeText(outgoing.fileMd5) + "\t"
                        + (outgoing.mediaAnimated ? "1" : "0") + "\t"
                        + encodeText(outgoing.forwardResId) + "\t"
                        + std::to_string(outgoing.voiceDuration) + "\t"
                        + encodeFaces(outgoing.faces));
                }
                emitEvent("forward_done\t"
                          + std::to_string(forward.localId) + "\t"
                          + std::to_string(messages.size()) + "\t");
            } catch (const std::exception &error) {
                emitEvent("forward_done\t"
                          + std::to_string(forward.localId) + "\t0\t"
                          + cleanField(error.what()));
            }
        }

        RecallRequest recall;
        bool hasRecall = false;
        {
            const std::lock_guard lock(recallMutex_);
            if (!recallRequests_.empty()) {
                recall = std::move(recallRequests_.front());
                recallRequests_.pop_front();
                hasRecall = true;
            }
        }
        if (hasRecall) {
            try {
                session_->recallMessage(
                    recall.chatUin, recall.peerUid, recall.type,
                    recall.sequence, recall.random, recall.time,
                    recall.clientSequence);
                emitEvent("message_recalled\t"
                          + std::to_string(recall.chatUin) + "\t"
                          + std::to_string(recall.type) + "\t"
                          + std::to_string(recall.sequence) + "\t");
            } catch (const std::exception &error) {
                emitEvent("message_recalled\t"
                          + std::to_string(recall.chatUin) + "\t"
                          + std::to_string(recall.type) + "\t"
                          + std::to_string(recall.sequence) + "\t"
                          + cleanField(error.what()));
            }
        }

        std::optional<VoiceUrlRequest> voice;
        {
            const std::lock_guard lock(voiceUrlMutex_);
            voice.swap(voiceUrlRequest_);
        }
        if (voice) {
            std::string url;
            try {
                if (voice->peerUid.empty() && voice->chatUin == session_->state().uin) {
                    voice->peerUid = session_->state().uid;
                }
                url = session_->recoverDirectVoiceUrl(voice->chatUin, voice->peerUid, voice->key);
            } catch (const std::exception &) {}
            emitEvent("voice_url\t" + std::to_string(voice->id) + "\t"
                      + encodeText(url) + (url.empty() ? "\t音频不可用" : "\t"));
        }

        HistoryRequest history;
        bool hasHistory = false;
        int idleWait =
            (pendingBatch || hasFileUrl || hasForward || hasRecall
             || !memberCookie.empty()) ? 50 : 400;
        {
            const std::lock_guard lock(historyMutex_);
            if (!historyRequests_.empty()) {
                const auto now = Clock::now();
                if (now >= nextHistoryAt) {
                    history = std::move(historyRequests_.front());
                    historyRequests_.pop_front();
                    hasHistory = true;
                } else {
                    idleWait = std::min(idleWait, static_cast<int>(
                        std::chrono::ceil<std::chrono::milliseconds>(nextHistoryAt - now).count()));
                }
            }
        }
        if (hasHistory) {
            const auto started = Clock::now();
            nextHistoryAt = started + historyInterval;
            const bool debug = std::getenv("QQ_HISTORY_DEBUG");
            const auto millis = [](Clock::duration duration) {
                return static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
            };
            try {
                if (debug) {
                    std::fprintf(stderr,
                                 "history fetch type=%d uin=%llu cursor=%llu queue_ms=%lld\n",
                                 history.type,
                                 static_cast<unsigned long long>(history.uin),
                                 static_cast<unsigned long long>(
                                     history.cursor.position),
                                 millis(started - history.queuedAt));
                }
                const auto page =
                    history.type == 82
                        ? session_->fetchGroupMessages(
                              history.uin, history.cursor.position, 30)
                        : session_->fetchDirectMessages(history.uid, history.cursor, 30, history.uin);
                const auto received = Clock::now();
                std::size_t delivered = 0;
                for (const auto &message : page.messages) {
                    if (message.chatUin != history.uin || message.type != history.type
                        || message.fromUin == 0
                        || (message.text.empty() && !message.reply)
                        || message.text == "[已删除]") continue;
                    emitIncomingMessage(message, true);
                    ++delivered;
                }
                emitEvent("history_done\t" + std::to_string(history.uin)
                          + "\t" + std::to_string(history.type) + "\t"
                          + std::to_string(page.next.position) + "\t"
                          + std::to_string(page.next.random));
                if (debug) {
                    std::fprintf(stderr, "history result type=%d uin=%llu received=%zu "
                                 "delivered=%zu fetch_ms=%lld dispatch_ms=%lld\n",
                                 history.type,
                                 static_cast<unsigned long long>(history.uin),
                                 page.messages.size(), delivered, millis(received - started),
                                 millis(Clock::now() - received));
                }
            } catch (const std::exception &error) {
                if (debug) {
                    std::fprintf(stderr,
                                 "history error type=%d uin=%llu: %s\n",
                                 history.type,
                                 static_cast<unsigned long long>(history.uin),
                                 error.what());
                }
                emitEvent("history_done\t" + std::to_string(history.uin)
                          + "\t" + std::to_string(history.type) + "\t0\t0\t"
                          + cleanField(error.what()));
            }
        }

        // Fetch at most one page per iteration so large groups cannot starve chat traffic.
        if (group && group == watchedGroup_.load() && !hasOutgoing && !hasHistory
            && Clock::now() >= nextRoles && session_->isOpen()) {
            try {
                auto page = session_->fetchGroupMemberPage(group, memberCookie);
                for (auto &role : page) {
                    if (role.uin == session_->state().uin || role.permission == 1
                        || role.permission == 2 || !role.title.empty()) {
                        badges.push_back(std::move(role));
                    }
                }
                if (++memberPages >= 100 && !memberCookie.empty())
                    throw std::runtime_error("group member page limit");
                if (memberCookie.empty()) {
                    // Publish only complete snapshots. A failed refresh preserves known roles.
                    managedGroups_.erase(group);
                    emitEvent("group_roles_reset\t" + std::to_string(group));
                    for (const auto &role : badges) {
                        if (role.uin == session_->state().uin
                            && (role.permission == 1 || role.permission == 2))
                            managedGroups_.insert(group);
                        emitEvent("group_role\t" + std::to_string(group) + "\t"
                                  + std::to_string(role.uin) + "\t" + encodeText(role.name) + "\t"
                                  + std::to_string(role.permission) + "\t" + encodeText(role.title));
                    }
                    memberPages = 0;
                    badges.clear();
                    nextRoles = Clock::now() + std::chrono::minutes(5);
                }
            } catch (const std::exception &) {
                memberCookie.clear();
                memberPages = 0;
                badges.clear();
                nextRoles = Clock::now() + std::chrono::seconds(30);
                if (!session_->isOpen()) break;
            }
        }
        // Let outgoing messages and history take precedence over missing names.
        if (!hasOutgoing && !hasHistory && Clock::now() >= nextNickname) {
            std::uint64_t peer = 0;
            {
                const std::lock_guard lock(nicknameMutex_);
                if (!nicknameRequests_.empty()) {
                    peer = nicknameRequests_.front();
                    nicknameRequests_.pop_front();
                }
            }
            if (peer) {
                std::string nickname;
                try {
                    nickname = session_->fetchNickname(peer);
                } catch (const std::exception &) {
                    // Keep the conversation usable when the profile is unavailable.
                }
                emitEvent("nickname\t" + std::to_string(peer) + "\t" + encodeText(nickname));
                nextNickname = Clock::now() + std::chrono::milliseconds(500);
                if (!session_->isOpen()) break;
            }
        }
        std::string command;
        Bytes payload;
        try {
            if (session_->pollService(hasHistory || hasOutgoing ? 0 : idleWait,
                                      command, payload, workerWakeFd_)
                && (command == "trpc.msg.olpush.OlPushService.MsgPush"
                    || command ==
                           "trpc.msg.register_proxy.RegisterProxy.InfoSyncPush")) {
                if (command == "trpc.msg.olpush.OlPushService.MsgPush") {
                    const auto message =
                        qq::wtlogin::Session::parseMessagePush(
                            payload, session_->state().uin);
                    if (message.chatUin != 0 && (!message.text.empty() || message.reply)
                        && message.fromUin != 0
                        && message.text != "[已删除]") {
                        emitIncomingMessage(message, false);
                    }
                } else {
                    int pinnedOrder = 0;
                    const auto pinned =
                        qq::wtlogin::Session::parseInfoSyncPinned(payload);
                    for (const auto &chat : pinned) {
                        std::uint64_t uin = chat.uin;
                        if (uin == 0) {
                            const auto resolved = uinByUid_.find(chat.uid);
                            if (resolved == uinByUid_.end()) continue;
                            uin = resolved->second;
                        }
                        const std::string key = std::to_string(chat.type)
                            + ":" + std::to_string(uin);
                        if (!emittedPinned_.insert(key).second) continue;
                        emitEvent(
                            "pinned\t" + std::to_string(pinnedOrder++) + "\t"
                            + std::to_string(chat.type) + "\t"
                            + std::to_string(uin) + "\t"
                            + cleanField(chat.uid));
                    }
                    const auto recent =
                        qq::wtlogin::Session::parseInfoSyncPush(payload, session_->state().uin);
                    for (const auto &chat : recent) {
                        for (const auto &message : chat.syncedMessages) {
                            emitIncomingMessage(message, true);
                        }
                        emitEvent(
                            "recent\t" + std::to_string(chat.uin) + "\t"
                            + std::to_string(chat.type) + "\t"
                            + cleanField(chat.name) + "\t"
                            + cleanField(chat.lastText) + "\t"
                            + std::to_string(chat.lastActivity) + "\t"
                            + std::to_string(chat.lastSequence) + "\t"
                            + std::to_string(chat.unreadCount) + "\t"
                            + (chat.muted ? "1" : "0") + "\t"
                            + (chat.muteKnown ? "1" : "0"));
                    }
                }
            }
        } catch (const std::exception &) {
            if (!session_->isOpen()) break;
            if (std::getenv("QQ_PROTOCOL_DEBUG")) std::fprintf(stderr, "ignored invalid push\n");
        }
    }
    if (stopRequested_ || restartRequested_ || cancelRequested_) return;
    disconnected_ = true;
    if (session_->kicked()) reportSignOut();
    else if (pendingFile || pendingBatch) emitEvent("reconnecting\t1");
    if (pendingFile) {
        if (pendingFile->future.valid()) pendingFile->future.wait();
        emitEvent("file_progress\t" + std::to_string(pendingFile->message.localId)
                  + "\t0\t0\t0\t5\t" + encodeText("连接中断，请检查后重试"));
    }
    if (pendingBatch) {
        const auto &message = pendingBatch->message;
        emitEvent("image_send_error\t" + std::to_string(message.uin) + "\t"
                  + std::to_string(message.type) + "\t" + std::to_string(message.localId)
                  + "\t连接中断，请检查后重试");
    }
}

void QqLoginApi::emitIncomingMessage(const qq::wtlogin::IncomingMessage &message,
                                     bool history)
{
    if (message.temporary && message.chatUin) {
        const auto &peerUid = message.outgoing ? message.toUid : message.fromUid;
        emitEvent("temporary_peer\t" + std::to_string(message.chatUin) + "\t"
                  + encodeText(message.chatName) + "\t" + encodeText(peerUid));
    }
    qq::wtlogin::IncomingMessage outgoing = message;
    if ((outgoing.mediaKind == qq::MediaKind::Image
         || outgoing.mediaKind == qq::MediaKind::Video)
        && outgoing.mediaUrl.empty()
        && outgoing.mediaDownloadUrl.empty()
        && !outgoing.fileUuid.empty()) {
        try {
            const std::string peerUid =
                outgoing.outgoing ? outgoing.toUid : outgoing.fromUid;
            const std::string url =
                session_->resolveFileUrl(outgoing, peerUid);
            if (outgoing.mediaKind == qq::MediaKind::Video) {
                outgoing.mediaDownloadUrl = url;
            } else {
                outgoing.mediaUrl = url;
            }
            if (std::getenv("QQ_PROTOCOL_DEBUG")) {
                std::fprintf(
                    stderr,
                    "file media url kind=%d peer=%s uuid=%s hash=%s "
                    "result=%s\n",
                    static_cast<int>(outgoing.mediaKind), peerUid.c_str(),
                    outgoing.fileUuid.c_str(), outgoing.fileHash.c_str(),
                    url.empty() ? "-" : url.c_str());
            }
        } catch (const std::exception &error) {
            if (std::getenv("QQ_PROTOCOL_DEBUG")) {
                std::fprintf(
                    stderr, "file media url failed kind=%d uuid=%s: %s\n",
                    static_cast<int>(outgoing.mediaKind),
                    outgoing.fileUuid.c_str(), error.what());
            }
        }
    }
    if (outgoing.mediaKind == qq::MediaKind::Video) {
        if (!outgoing.mediaNode.empty()) {
            try {
                const auto refreshed = session_->refreshMediaUrl(message);
                if (!refreshed.empty()) outgoing.mediaDownloadUrl = refreshed;
            } catch (const std::exception &) {
            }
        }
    } else if (outgoing.mediaKind != qq::MediaKind::NoMedia
               && !outgoing.mediaNode.empty()) {
        try {
            if (outgoing.type == 166 && outgoing.mediaKind == qq::MediaKind::Voice) {
                auto &target = outgoing.outgoing ? outgoing.toUid : outgoing.fromUid;
                if (target.empty()) {
                    if (outgoing.chatUin == session_->state().uin) target = session_->state().uid;
                    else {
                        const auto peer = std::find_if(uinByUid_.begin(), uinByUid_.end(),
                            [&](const auto &entry) { return entry.second == outgoing.chatUin; });
                        if (peer != uinByUid_.end()) target = peer->first;
                    }
                }
            }
            const auto refreshed = session_->refreshMediaUrl(outgoing);
            if (!refreshed.empty()) outgoing.mediaUrl = refreshed;
        } catch (const std::exception &) {
            // Keep the signed URL from the message as a fallback.
        }
    }
    const auto messageTime = outgoing.time > 0
        ? message.time : static_cast<std::int64_t>(std::time(nullptr));
    if (std::getenv("QQ_PROTOCOL_DEBUG")) {
        std::fprintf(
            stderr,
            "message chat=%llu type=%d from=%llu outgoing=%d history=%d kind=%d "
            "time=%lld file=%s size=%llu text=%s\n",
            static_cast<unsigned long long>(outgoing.chatUin),
            outgoing.type,
            static_cast<unsigned long long>(outgoing.fromUin),
            outgoing.outgoing ? 1 : 0, history ? 1 : 0,
            static_cast<int>(outgoing.mediaKind),
            static_cast<long long>(messageTime),
            outgoing.fileName.empty() ? "-" : outgoing.fileName.c_str(),
            static_cast<unsigned long long>(outgoing.fileSize),
            outgoing.text.empty() ? "-" : outgoing.text.c_str());
    }
    emitEvent(std::string(history ? "history_message\t" : "message\t")
              + std::to_string(outgoing.chatUin) + "\t"
              + std::to_string(outgoing.type) + "\t"
              + std::to_string(outgoing.fromUin) + "\t"
              + std::to_string(messageTime) + "\t"
              + (outgoing.outgoing ? "1" : "0") + "\t"
              + cleanField(outgoing.chatName) + "\t"
              + cleanField(outgoing.senderName) + "\t"
              + encodeText(outgoing.text) + "\t"
              + std::to_string(static_cast<int>(outgoing.mediaKind)) + "\t"
              + encodeText(outgoing.mediaUrl) + "\t"
              + encodeText(outgoing.mediaDownloadUrl) + "\t"
              + (outgoing.mediaOnly ? "1" : "0") + "\t"
              + (outgoing.mediaAnimated ? "1" : "0") + "\t"
              + std::to_string(outgoing.sequence) + "\t"
              + encodeFaces(outgoing.faces) + "\t"
              + encodeReply(outgoing.reply) + "\t"
              + encodeText(outgoing.fileName) + "\t"
              + std::to_string(outgoing.fileSize) + "\t"
              + encodeText(outgoing.fileId) + "\t"
              + encodeText(outgoing.fileUuid) + "\t"
              + encodeText(outgoing.fileHash) + "\t"
              + encodeText(outgoing.fileMd5) + "\t"
              + encodeText(outgoing.forwardResId) + "\t"
              + encodeText(outgoing.fromUid) + "\t"
              + std::to_string(outgoing.messageId) + "\t"
              + std::to_string(outgoing.random) + "\t"
              + std::to_string(outgoing.clientSequence) + "\t"
              + std::to_string(outgoing.voiceDuration));
}

void QqLoginApi::emitEvent(const std::string &event)
{
    const std::lock_guard lock(eventMutex_);
    if (eventWriteFd_ >= 0) writeAll(eventWriteFd_, event + "\n", stopRequested_);
}

void QqLoginApi::emitState(const std::string &message)
{
    emitEvent("state\t" + cleanField(message));
}

void QqLoginApi::emitFatal(const std::string &message)
{
    emitEvent("failed\t" + cleanField(message));
}

void QqLoginApi::saveSession()
{
    if (!session_ || !writeSessionFile(session_->state())) {
        throw std::runtime_error("无法持久化登录会话");
    }
}

void QqLoginApi::setState(State state, const std::string &message)
{
    state_ = state;
    if (onState) onState(state, message);
}

void QqLoginApi::fail(const std::string &message)
{
    setState(State::Failed, message);
}
