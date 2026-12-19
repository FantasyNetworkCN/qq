#pragma once

#include "qqcrypto.h"
#include "qqhistory.h"
#include "qqmessage.h"
#include "qqtcp.h"
#include "qqsign.h"

#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace qq::wtlogin {

struct AppInfo
{
    std::string os = "Linux";
    std::string currentVersion = "3.2.36-55123";
    std::string ptVersion = "2.0.0";
    std::string packageName = "com.tencent.qq";
    std::string sdkVersion = "nt.wtlogin.0.0.1";
    std::uint32_t appId = 1600001615;
    std::uint32_t subAppId = 537404088;
    std::uint32_t platformAppId = 537404088;
    std::uint32_t qrMiscBitMap = 0x00007ffc;
    std::uint32_t loginMiscBitMap = 0x00b7fffc;
    std::uint32_t mainSigMap = 169742560;
    std::uint16_t appClientVersion = 13172;
    std::uint16_t wtLoginClientVersion = 13172;
    std::uint16_t ssoVersion = 19;
    std::uint32_t ntCoreVersion = 101;
};

struct SessionState
{
    std::vector<std::uint8_t> guid;
    std::vector<std::uint8_t> randomKey;
    crypto::Secp192KeyPair keyPair;
    std::vector<std::uint8_t> shareKey;
    std::string deviceName;
    std::uint32_t connectionSequence = 0;

    std::vector<std::uint8_t> qrSig;
    std::vector<std::uint8_t> st;
    std::vector<std::uint8_t> stKey;
    std::vector<std::uint8_t> tgtgtKey;
    std::vector<std::uint8_t> a1;
    std::vector<std::uint8_t> a1Key;
    std::vector<std::uint8_t> a2;
    std::vector<std::uint8_t> a2Key;
    std::vector<std::uint8_t> d2;
    std::vector<std::uint8_t> d2Key;
    std::vector<std::uint8_t> skey;
    std::vector<std::uint8_t> wtSessionTicket;
    std::vector<std::uint8_t> wtSessionTicketKey;
    std::string uid;
    std::uint64_t uin = 0;
};

struct QrCodeInfo
{
    std::string url;
    std::vector<std::uint8_t> signature;
};

enum class PollState
{
    WaitingForScan = 48,
    WaitingForConfirm = 53,
    Confirmed = 0,
    Expired = 17,
    Cancelled = 54,
    Invalid = 144,
    Unknown = -1,
};

struct PollResult
{
    PollState state = PollState::Unknown;
    int rawCode = -1;
    std::uint64_t uin = 0;
    std::vector<std::uint8_t> tgtgtKey;
    std::vector<std::uint8_t> noPicSig;
    std::vector<std::uint8_t> tempPassword;
    std::string message;
};

struct LoginResult
{
    bool success = false;
    int code = -1;
    std::string message;
    std::map<std::uint16_t, std::vector<std::uint8_t>> tickets;
};

struct ChatContact
{
    std::uint64_t uin = 0;
    std::string uid;
    std::string nickname;
    std::string remark;
    int categoryId = 0;
    int categorySortId = 0;
    int nameRank = 0;
};

struct IncomingMessage
{
    bool temporary = false;
    int type = 0;
    std::uint64_t chatUin = 0;
    std::uint64_t fromUin = 0;
    std::string fromUid;
    std::string toUid;
    std::uint64_t sequence = 0;
    std::uint64_t messageId = 0;
    std::uint64_t random = 0;
    std::uint64_t clientSequence = 0;
    std::string senderName;
    std::string text;
    MediaKind mediaKind = MediaKind::NoMedia;
    std::string mediaUrl;
    std::string mediaDownloadUrl;
    std::vector<std::uint8_t> mediaNode;
    std::vector<std::uint8_t> mediaThumbnailNode;
    std::string fileName;
    std::uint64_t fileSize = 0;
    std::string fileId;
    std::string fileUuid;
    std::string fileHash;
    std::string fileMd5;
    std::uint32_t voiceDuration = 0;
    std::string forwardResId;
    std::string forwardFileName;
    bool mediaOnly = false;
    bool mediaAnimated = false;
    std::vector<FaceSpan> faces;
    std::optional<ReplyQuote> reply;
    std::string chatName;
    std::int64_t time = 0;
    bool outgoing = false;
};

struct ImageAttachment
{
    std::vector<std::uint8_t> bytes;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t pictureFormat = 0;
};

IncomingMessage withForwardMediaContext(IncomingMessage message,
                                       std::uint64_t chatUin, int chatType,
                                       const std::string &peerUid);

struct BatchUploadData
{
    std::vector<std::vector<std::uint8_t>> messageInfos;
    std::vector<std::vector<std::uint8_t>> compats;
};

struct FileUploadData
{
    std::string path;
    std::string name;
    std::uint64_t size = 0;
    std::int64_t modified = 0;
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::vector<std::uint8_t> md5;
    std::vector<std::uint8_t> sha1;
    std::vector<std::uint8_t> serverSha1;
    std::vector<std::uint8_t> md5First10MiB;
    std::string fileId;
    std::string fileHash;
    std::uint32_t busId = 0;
    bool exists = false;
    std::string host;
    std::uint16_t port = 0;
    std::vector<std::string> hosts;
    std::vector<std::uint16_t> ports;
    std::string applyIp;
    std::uint16_t applyPort = 80;
    std::vector<std::string> downloadHosts;
    std::vector<std::uint16_t> downloadPorts;
    std::uint64_t peerUin = 0;
    std::vector<std::uint8_t> uploadKey;
    std::vector<std::uint8_t> ticket;
    std::vector<std::uint8_t> extension;
    std::uint64_t selfUin = 0;
    std::vector<std::uint8_t> a2;
    std::uint32_t appId = 0;
    bool group = false;
};

FileUploadData hashUploadFile(
    const std::string &path, const std::function<bool()> &cancelled = {});
void uploadFileData(const FileUploadData &file,
                    const std::function<void(std::uint64_t)> &progress,
                    const std::function<bool()> &cancelled);

struct HistoryPage
{
    std::vector<IncomingMessage> messages;
    HistoryCursor next;
};

struct RecentChat
{
    std::uint64_t uin = 0;
    int type = 0;
    std::string name;
    std::string lastText;
    std::int64_t lastActivity = 0;
    std::uint64_t lastSequence = 0;
    // Retain records that cannot be reconstructed from the friend list alone.
    std::vector<IncomingMessage> syncedMessages;
    int unreadCount = 0;
    bool muted = false;
    bool muteKnown = false;
};

struct ChatGroup
{
    std::uint64_t uin = 0;
    std::string name;
};

struct GroupStatus
{
    bool allMuted = false;
    std::uint64_t members = 0;
    std::uint64_t owner = 0;

    bool readOnly(std::uint64_t self, int role) const
    {
        return allMuted && !(owner && owner == self) && role != 1 && role != 2;
    }
};

struct GroupMemberRole
{
    std::uint64_t uin = 0;
    std::string uid;
    std::string name;
    std::string title;
    int permission = 0; // 0 member, 1 owner, 2 administrator
};

struct PinnedChat
{
    int type = 0;
    std::uint64_t uin = 0;
    std::string uid;
    std::int64_t timestamp = 0;
};

class Session
{
public:
    explicit Session(AppInfo appInfo = {});

    bool connect(const std::string &host = "msfwifi.3g.qq.com",
                 std::uint16_t port = 8080, int timeoutMs = 15000);
    void close();
    bool isOpen() const;
    bool kicked() const { return kicked_; }
    int heartbeatSeconds();
    std::vector<std::string> fetchFavoriteFaces();

    QrCodeInfo requestQrCode();
    PollResult poll();
    LoginResult finishLogin(const PollResult &pollResult);
    bool registerOnline(std::string &message);
    std::vector<ChatContact> fetchChatContacts();
    std::vector<ChatGroup> fetchChatGroups();
    std::string fetchNickname(std::uint64_t uin);
    GroupStatus fetchGroupStatus(std::uint64_t group);
    static GroupStatus parseGroupStatus(const std::vector<std::uint8_t> &response,
                                        std::uint64_t group);
    std::vector<GroupMemberRole> fetchGroupMemberPage(
        std::uint64_t groupUin, std::vector<std::uint8_t> &cookie);
    std::vector<std::uint8_t> requestService(
        const std::string &command, const std::vector<std::uint8_t> &payload);
    std::uint64_t sendTextMessage(std::uint64_t peerUin,
                                  const std::string &peerUid,
                                  const std::string &text,
                                  const std::optional<ReplyQuote> &reply = std::nullopt,
                                  const std::vector<MentionTarget> &mentions = {},
                                  const std::vector<FaceSpan> &faces = {});
    std::uint64_t sendGroupTextMessage(std::uint64_t groupUin,
                                       const std::string &text,
                                       const std::optional<ReplyQuote> &reply = std::nullopt,
                                       const std::vector<MentionTarget> &mentions = {},
                                       const std::vector<FaceSpan> &faces = {});
    void recallMessage(std::uint64_t chatUin, const std::string &peerUid,
                       int type, std::uint64_t sequence,
                       std::uint32_t random, std::int64_t time,
                       std::uint64_t clientSequence);
    std::uint64_t sendImageMessage(std::uint64_t peerUin,
                                   const std::string &peerUid,
                                   const std::vector<std::uint8_t> &image,
                                   std::uint32_t width, std::uint32_t height,
                                   std::uint32_t pictureFormat);
    std::uint64_t sendGroupImageMessage(
        std::uint64_t groupUin, const std::vector<std::uint8_t> &image,
        std::uint32_t width, std::uint32_t height,
        std::uint32_t pictureFormat);
    std::uint64_t sendBatchMessage(
        std::uint64_t peerUin, const std::string &peerUid,
        const std::string &text, const std::vector<ImageAttachment> &images,
        int type, const std::vector<MentionTarget> &mentions = {});
    std::future<BatchUploadData> beginBatchImageUpload(
        std::uint64_t peerUin, const std::string &peerUid,
        std::vector<ImageAttachment> images, int type,
        std::function<void()> onComplete = {});
    ImageReceipt sendPreparedBatchMessage(
        std::uint32_t random,
        std::uint64_t peerUin, const std::string &peerUid,
        const std::string &text, const BatchUploadData &uploaded, int type,
        const std::optional<ReplyQuote> &reply = std::nullopt,
        const std::vector<MentionTarget> &mentions = {});
    FileUploadData prepareFileUpload(
        std::uint64_t peerUin, const std::string &peerUid,
        FileUploadData file, int type);
    IncomingMessage finishFileUpload(
        std::uint64_t peerUin, const std::string &peerUid,
        const FileUploadData &file);
    bool pollService(int timeoutMs, std::string &command,
                     std::vector<std::uint8_t> &payload, int wakeFd = -1);
    void pumpIncoming(int timeoutMs = 0);
    void setIncomingHandler(
        std::function<bool(const std::string &,
                           const std::vector<std::uint8_t> &)> handler);
    HistoryPage fetchDirectMessages(
        const std::string &peerUid, HistoryCursor cursor, std::uint32_t count = 30,
        std::uint64_t peerUin = 0);
    std::string recoverDirectVoiceUrl(std::uint64_t chatUin, const std::string &peerUid,
                                       const VoiceMessageKey &key);
    HistoryPage fetchGroupMessages(
        std::uint64_t groupUin, std::uint64_t endSequence,
        std::uint32_t count = 30);
    std::string refreshMediaUrl(const IncomingMessage &message);
    std::string resolveFileUrl(const IncomingMessage &message,
                               const std::string &peerUid);
    std::vector<IncomingMessage> fetchForwardedMessages(
        const std::string &resId, bool group);
    static IncomingMessage parseMessagePush(
        const std::vector<std::uint8_t> &payload, std::uint64_t selfUin);
    static std::vector<RecentChat> parseInfoSyncPush(
        const std::vector<std::uint8_t> &payload, std::uint64_t selfUin);
    static std::vector<PinnedChat> parseInfoSyncPinned(
        const std::vector<std::uint8_t> &payload);

    const SessionState &state() const;
    SessionState &state();
    const AppInfo &appInfo() const;

private:
    void queuePush(const std::string &command,
                   const std::vector<std::uint8_t> &payload);
    std::vector<std::uint8_t> sendWtLogin(
        std::uint16_t command, const std::vector<std::uint8_t> &payload,
        std::uint8_t method = 0x87);
    std::vector<std::uint8_t> buildQrRequest();
    std::vector<std::uint8_t> buildPollRequest();
    std::vector<std::uint8_t> receiveServiceFrame();

    AppInfo appInfo_;
    SessionState state_;
    TcpSocket socket_;
    bool kicked_ = false;
    int sequence_ = 0;
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> pendingServices_;
    std::function<bool(const std::string &,
                       const std::vector<std::uint8_t> &)> incomingHandler_;
};

std::vector<std::uint8_t> buildQrRequest(const AppInfo &appInfo,
                                         const SessionState &state);
std::vector<std::uint8_t> buildFavoriteFacesRequest(std::uint64_t uin, const AppInfo &app);
std::vector<std::string> parseFavoriteFaces(const std::vector<std::uint8_t> &data, std::uint64_t uin);
std::vector<std::uint8_t> buildSendTextRequest(
    std::uint64_t peerUin, const std::string &peerUid,
    const std::string &text, std::uint64_t clientSequence,
    std::uint32_t random, bool group = false,
    const std::optional<ReplyQuote> &reply = std::nullopt,
    const std::vector<MentionTarget> &mentions = {},
    const std::vector<FaceSpan> &faces = {});
std::vector<std::uint8_t> buildGroupHistoryRequest(
    std::uint64_t groupUin, std::uint64_t endSequence, std::uint32_t count);
HistoryPage parseGroupHistoryResponse(const std::vector<std::uint8_t> &response,
                                      std::uint64_t selfUin,
                                      std::uint64_t endSequence, std::uint32_t count);
std::vector<std::uint8_t> buildDirectHistoryRequest(
    const std::string &peerUid, HistoryCursor cursor, std::uint32_t count);
HistoryPage parseDirectHistoryResponse(const std::vector<std::uint8_t> &response,
                                       std::uint64_t selfUin, HistoryCursor cursor,
                                       std::uint64_t peerUin = 0);
std::vector<std::uint8_t> buildPollRequest(const AppInfo &appInfo,
                                           const SessionState &state);
std::vector<std::uint8_t> buildLoginRequest(const AppInfo &appInfo,
                                          const SessionState &state,
                                          const PollResult &pollResult);
std::vector<std::uint8_t> buildServiceRequest(
    const AppInfo &appInfo, const SessionState &state, const std::string &command,
    const std::vector<std::uint8_t> &payload, int sequence,
    const security::Signature *signature = nullptr, bool includeSignature = true);
std::vector<std::uint8_t> parseCode2dResponse(
    const std::vector<std::uint8_t> &plain, std::uint16_t expectedCommand,
    const SessionState &state);
LoginResult parseLoginResponse(const std::vector<std::uint8_t> &plain,
                               SessionState &state);

} // namespace qq::wtlogin
