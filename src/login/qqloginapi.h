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
        std::optional<qq::ReplyQuote>)>;
    using HistoryDoneCallback =
        std::function<void(std::uint64_t, int, qq::HistoryCursor, const std::string &)>;
    using SendErrorCallback = std::function<void(
        std::uint64_t, int, const std::string &, const std::string &)>;
    using ImageSentCallback = std::function<void(
        std::uint64_t, int, std::uint64_t, std::uint64_t)>;
    using ImageSendErrorCallback = std::function<void(
        std::uint64_t, int, std::uint64_t, const std::string &)>;
    using RecentCallback = std::function<void(
        std::uint64_t, int, const std::string &, const std::string &,
        std::int64_t, std::uint64_t, int, bool, bool)>;
    using PinnedCallback = std::function<void(
        int, std::uint64_t, int, const std::string &)>;

    QqLoginApi();
    ~QqLoginApi();

    bool start();
    void refresh();
    void cancel();
    void sendMessage(std::uint64_t uin, const std::string &uid,
                     const std::string &text, int type = 166);
    void sendImage(std::uint64_t uin, const std::string &uid,
                   std::vector<std::uint8_t> image, int type,
                   std::uint32_t width, std::uint32_t height,
                   std::uint32_t pictureFormat, std::uint64_t localId);
    void sendBatch(std::uint64_t uin, const std::string &uid,
                   const std::string &text, std::vector<ImageSend> images,
                   int type, std::uint64_t localId);
    void loadHistory(std::uint64_t uin, const std::string &uid, int type,
                     qq::HistoryCursor cursor);
    void shutdown();
    void readEvents();
    int eventFd() const;

    QrCallback onQrCode;
    StateCallback onState;
    LoginCallback onLogin;
    ContactCallback onContact;
    GroupCallback onGroup;
    ContactsDoneCallback onContactsDone;
    MessageCallback onMessage;
    SendErrorCallback onSendError;
    ImageSentCallback onImageSent;
    ImageSendErrorCallback onImageSendError;
    HistoryDoneCallback onHistoryDone;
    RecentCallback onRecent;
    PinnedCallback onPinned;

private:
    void workerLoop();
    void emitEvent(const std::string &event);
    void emitState(const std::string &message);
    void emitFatal(const std::string &message);
    void enterOnline(std::uint64_t uin);
    void syncContacts();
    void messageLoop();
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
        std::vector<std::uint8_t> image;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t pictureFormat = 0;
        std::uint64_t localId = 0;
        bool imageMessage = false;
        std::vector<ImageSend> imageBatch;
        bool batchMessage = false;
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
    std::unordered_map<std::string, std::uint64_t> uinByUid_;
    std::unordered_set<std::string> emittedPinned_;
};
