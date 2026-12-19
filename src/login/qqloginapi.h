#pragma once

#include "qqhistory.h"
#include "qqmessage.h"

#include <cstdint>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qq::wtlogin {
class Session;
struct IncomingMessage;
struct GroupMemberRole;
}

class QqLoginApi
{
public:
    struct ImageSend
    {
        std::vector<std::uint8_t> bytes;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t pictureFormat = 0;
    };
    enum class State
    {
        Starting,
        WaitingForScan,
        WaitingForConfirm,
        Succeeded,
        Reconnecting,
        Offline,
        SignedOut,
        Cancelled,
        Failed,
    };

    using QrCallback = std::function<void(std::vector<std::uint8_t>, const std::string &)>;
    using StateCallback = std::function<void(State, const std::string &)>;
    using LoginCallback = std::function<void(const std::string &)>;
    using ContactCallback =
        std::function<void(std::uint64_t, const std::string &, const std::string &)>;
    using GroupCallback =
        std::function<void(std::uint64_t, const std::string &)>;
    using ContactsDoneCallback =
        std::function<void(std::size_t, const std::string &)>;
    using MessageCallback = std::function<void(
        std::uint64_t, int, std::uint64_t, std::int64_t,
        const std::string &, const std::string &, const std::string &,
        bool, bool, qq::MediaKind, const std::string &, const std::string &,
        bool, bool, std::uint64_t, std::vector<qq::FaceSpan>,
        std::optional<qq::ReplyQuote>, const std::string &, std::uint64_t,
        const std::string &, const std::string &, const std::string &,
        const std::string &, const std::string &, const std::string &,
        std::uint64_t, std::uint64_t, std::uint64_t, std::uint32_t)>;
    using HistoryDoneCallback =
        std::function<void(std::uint64_t, int, qq::HistoryCursor, const std::string &)>;
    using SendErrorCallback = std::function<void(
        std::uint64_t, int, const std::string &, const std::string &)>;
    using ImageSentCallback = std::function<void(
        std::uint64_t, int, std::uint64_t, qq::ImageReceipt)>;
    using ImageSendErrorCallback = std::function<void(
        std::uint64_t, int, std::uint64_t, const std::string &)>;
    using RecentCallback = std::function<void(
        std::uint64_t, int, const std::string &, const std::string &,
        std::int64_t, std::uint64_t, int, bool, bool)>;
    using PinnedCallback = std::function<void(
        int, std::uint64_t, int, const std::string &)>;
    using FileUrlCallback = std::function<void(
        std::uint64_t, const std::string &, const std::string &)>;
    using ForwardMessageCallback = std::function<void(
        std::uint64_t, std::uint64_t, bool, const std::string &,
        const std::string &, std::int64_t, qq::MediaKind,
        const std::string &, const std::string &, std::uint64_t,
        const std::string &, const std::string &, const std::string &,
        const std::string &, const std::string &, bool,
        const std::string &, std::uint32_t,
        std::vector<qq::FaceSpan>)>;
    using ForwardDoneCallback = std::function<void(
        std::uint64_t, std::size_t, const std::string &)>;
    using RecallCallback = std::function<void(
        std::uint64_t, int, std::uint64_t, const std::string &)>;
    using GroupRoleCallback = std::function<void(
        std::uint64_t, std::uint64_t, const std::string &,
        const std::string &, int)>;
    using GroupRolesDoneCallback = std::function<void(
        std::uint64_t, const std::string &)>;

    QqLoginApi();
    ~QqLoginApi();

    bool start(bool resume = true);
    void retryConnection();
    void refresh();
    void cancel();
    void sendMessage(std::uint64_t uin, const std::string &uid,
                     const std::string &text, int type = 166,
                     std::optional<qq::ReplyQuote> reply = std::nullopt,
                     std::vector<qq::MentionTarget> mentions = {},
                     std::vector<qq::FaceSpan> faces = {});
    void sendImage(std::uint64_t uin, const std::string &uid,
                   std::vector<std::uint8_t> image, int type,
                   std::uint32_t width, std::uint32_t height,
                   std::uint32_t pictureFormat, std::uint64_t localId);
    std::uint32_t sendBatch(std::uint64_t uin, const std::string &uid,
                   const std::string &text, std::vector<ImageSend> images,
                   int type, std::uint64_t localId,
                   std::optional<qq::ReplyQuote> reply = std::nullopt,
                   std::vector<qq::MentionTarget> mentions = {});
    void sendFile(std::uint64_t uin, const std::string &uid,
                  const std::string &path, int type, std::uint64_t localId);
    void loadHistory(std::uint64_t uin, const std::string &uid, int type,
                     qq::HistoryCursor cursor);
    void recoverVoiceUrl(std::uint64_t id, std::uint64_t chatUin,
                         const std::string &peerUid, qq::VoiceMessageKey key);
    void resolveFileUrl(std::uint64_t localId, std::uint64_t chatUin,
                        int type, const std::string &peerUid,
                        const std::string &fileId,
                        const std::string &fileUuid,
                        const std::string &fileHash,
                        const std::string &fileMd5,
                        const std::string &fileName,
                        std::uint64_t fileSize);
    void loadForwarded(std::uint64_t localId, const std::string &resId,
                       std::uint64_t chatUin, int chatType,
                       const std::string &peerUid);
    void recallMessage(std::uint64_t chatUin, const std::string &peerUid,
                       int type, std::uint64_t sequence,
                       std::uint32_t random, std::int64_t time,
                       std::uint64_t clientSequence);
    void loadFavoriteFaces();
    std::function<void(std::vector<std::string>, const std::string &)> onFavoriteFaces;
    void requestNickname(std::uint64_t uin, bool prioritize);
    void prioritizeNickname(std::uint64_t uin);
    std::function<void(std::uint64_t, const std::string &)> onNickname;
    void watchGroup(std::uint64_t group);
    void loadGroupRoles(std::uint64_t groupUin);
    void shutdown();
    void readEvents();
    int eventFd() const;

    QrCallback onQrCode;
    StateCallback onState;
    LoginCallback onLogin;
    ContactCallback onContact;
    ContactCallback onTemporaryPeer;
    GroupCallback onGroup;
    ContactsDoneCallback onContactsDone;
    MessageCallback onMessage;
    SendErrorCallback onSendError;
    ImageSentCallback onImageSent;
    ImageSendErrorCallback onImageSendError;
    HistoryDoneCallback onHistoryDone;
    RecentCallback onRecent;
    PinnedCallback onPinned;
    FileUrlCallback onFileUrl;
    FileUrlCallback onVoiceUrl;
    ForwardMessageCallback onForwardMessage;
    ForwardDoneCallback onForwardDone;
    RecallCallback onRecall;
    std::function<void(std::uint64_t, bool, std::uint64_t, std::uint64_t)> onGroupStatus;
    GroupRoleCallback onGroupRole;
    GroupRolesDoneCallback onGroupRolesDone;
    using FileProgressCallback = std::function<void(
        std::uint64_t, std::uint64_t, std::uint64_t, double, int,
        const std::string &)>;
    using FileSentCallback = std::function<void(
        std::uint64_t, std::uint64_t, int, const std::string &,
        std::uint64_t, const std::string &, const std::string &,
        const std::string &, const std::string &, std::uint64_t)>;
    FileProgressCallback onFileProgress;
    FileSentCallback onFileSent;

private:
    void workerLoop(bool resume);
    bool recoverConnection(int &attempt);
    void emitEvent(const std::string &event);
    void emitState(const std::string &message);
    void emitFatal(const std::string &message);
    void enterOnline(std::uint64_t uin);
    void syncContacts();
    void messageLoop();
    void reportSignOut();
    void emitIncomingMessage(const qq::wtlogin::IncomingMessage &message, bool history);
    void saveSession();
    void setState(State state, const std::string &message);
    void fail(const std::string &message);
    void wakeWorker();

    int eventWriteFd_ = -1;
    int eventReadFd_ = -1;
    int workerWakeFd_ = -1;
    std::string inputBuffer_;
    State state_ = State::Starting;
    std::thread worker_;
    std::mutex eventMutex_;
    std::atomic_bool favoritesRequested_{false};
    std::atomic_bool disconnected_{false};
    std::atomic_bool retryRequested_{false};
    std::atomic_bool stopRequested_{false};
    std::atomic_bool restartRequested_{false};
    std::atomic_bool cancelRequested_{false};
    std::unique_ptr<qq::wtlogin::Session> session_;
    struct OutgoingMessage
    {
        std::uint64_t uin = 0;
        std::string uid;
        std::string text;
        int type = 166;
        std::vector<qq::MentionTarget> mentions;
        std::vector<qq::FaceSpan> faces;
        std::vector<std::uint8_t> image;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t pictureFormat = 0;
        std::uint64_t localId = 0;
        bool imageMessage = false;
        std::vector<ImageSend> imageBatch;
        std::uint32_t imageRandom = 0;
        bool batchMessage = false;
        bool fileMessage = false;
        std::string filePath;
        std::optional<qq::ReplyQuote> reply;
        std::chrono::steady_clock::time_point queuedAt;
    };
    std::mutex outgoingMutex_;
    std::deque<OutgoingMessage> outgoing_;
    struct HistoryRequest
    {
        std::uint64_t uin = 0;
        std::string uid;
        int type = 166;
        qq::HistoryCursor cursor;
        std::chrono::steady_clock::time_point queuedAt;
    };
    std::mutex historyMutex_;
    std::deque<HistoryRequest> historyRequests_;
    struct VoiceUrlRequest
    {
        std::uint64_t id;
        std::uint64_t chatUin;
        std::string peerUid;
        qq::VoiceMessageKey key;
    };
    std::mutex voiceUrlMutex_;
    // Only the most recently requested voice can start playback.
    std::optional<VoiceUrlRequest> voiceUrlRequest_;
    struct FileUrlRequest
    {
        std::uint64_t localId = 0;
        std::uint64_t chatUin = 0;
        int type = 0;
        std::string peerUid;
        std::string fileId;
        std::string fileUuid;
        std::string fileHash;
        std::string fileMd5;
        std::string fileName;
        std::uint64_t fileSize = 0;
    };
    std::mutex fileUrlMutex_;
    std::deque<FileUrlRequest> fileUrlRequests_;
    struct ForwardRequest
    {
        std::uint64_t localId = 0;
        std::string resId;
        std::uint64_t chatUin = 0;
        int chatType = 0;
        std::string peerUid;
    };
    std::mutex forwardMutex_;
    std::deque<ForwardRequest> forwardRequests_;
    struct RecallRequest
    {
        std::uint64_t chatUin = 0;
        std::string peerUid;
        int type = 0;
        std::uint64_t sequence = 0;
        std::uint32_t random = 0;
        std::int64_t time = 0;
        std::uint64_t clientSequence = 0;
    };
    std::mutex recallMutex_;
    std::deque<RecallRequest> recallRequests_;
    // Worker-owned state survives transport reconnects, not account changes.
    std::unordered_set<std::uint64_t> mutedGroups_;
    std::unordered_set<std::uint64_t> managedGroups_;
    std::atomic<std::uint64_t> watchedGroup_{0};
    std::mutex nicknameMutex_;
    std::deque<std::uint64_t> nicknameRequests_;
    std::mutex groupRolesMutex_;
    std::deque<std::uint64_t> groupRoleRequests_;
    std::unordered_map<std::string, std::uint64_t> uinByUid_;
    std::unordered_set<std::string> emittedPinned_;
};
