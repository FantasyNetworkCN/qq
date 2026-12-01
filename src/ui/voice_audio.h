#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace qq::ui {

class VoiceAudio
{
public:
    enum class State { Idle, Loading, Ready, Failed };
    struct Snapshot
    {
        State state = State::Idle;
        std::string path;
        std::string error;
        std::uint32_t duration = 0;
    };

    VoiceAudio();
    ~VoiceAudio();
    VoiceAudio(const VoiceAudio &) = delete;
    VoiceAudio &operator=(const VoiceAudio &) = delete;

    bool start();
    int eventFd() const { return eventFd_; }
    void request(std::uint64_t id, const std::string &url);
    std::optional<Snapshot> snapshot(std::uint64_t id) const;
    void readEvents();
    void shutdown();

private:
    struct Request
    {
        std::uint64_t id = 0;
        std::string url;
    };
    struct Entry
    {
        State state = State::Loading;
        std::string path;
        std::string error;
        std::uint32_t duration = 0;
    };
    struct Decoder
    {
        using GetSize = int (*)(int *);
        using Init = int (*)(void *);
        using Decode = int (*)(void *, void *, int, const std::uint8_t *,
                               int, std::int16_t *, int *, int);

        void *library = nullptr;
        GetSize getSize = nullptr;
        Init init = nullptr;
        Decode decode = nullptr;
    };

    void run();
    void notify();
    static std::string prepare(const std::string &url,
                               std::uint32_t &duration);
    static Decoder loadDecoder();
    static std::string decodeSilk(const std::vector<std::uint8_t> &data,
                                  std::uint64_t id,
                                  std::uint32_t &duration);
    void removeTemporaryFiles();

    int eventFd_ = -1;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Request> requests_;
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::deque<std::uint64_t> readyOrder_;
    std::thread worker_;
    bool stopping_ = false;
};

} // namespace qq::ui
