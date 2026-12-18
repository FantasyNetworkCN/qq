#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>

namespace qq::ui {

class FileDownloader
{
public:
    enum class State { Idle, Queued, Downloading, Cancelling, Cancelled, Completed, Failed };
    struct Snapshot
    {
        State state = State::Idle;
        std::uint64_t bytes = 0;
        std::uint64_t total = 0;
        double bytesPerSecond = 0.0;
        std::string path;
        std::string error;
    };

    FileDownloader();
    ~FileDownloader();

    bool start();
    int eventFd() const { return eventFd_; }
    bool cancel(std::uint64_t id);
    bool request(std::uint64_t id, std::string url,
                 std::string fileName, std::uint64_t sizeHint = 0);
    std::optional<Snapshot> snapshot(std::uint64_t id) const;
    void readEvents();
    void shutdown();

    static std::filesystem::path downloadDirectory();
    static std::string sanitizeFileName(const std::string &fileName);

private:
    using Clock = std::chrono::steady_clock;
    struct Request
    {
        std::uint64_t id = 0;
        std::string url;
        std::string fileName;
        std::uint64_t sizeHint = 0;
    };
    struct Entry
    {
        State state = State::Queued;
        std::uint64_t bytes = 0;
        std::uint64_t total = 0;
        std::string path;
        std::string error;
        int socket = -1;
        Clock::time_point started = Clock::now();
        Clock::time_point lastNotify = Clock::time_point::min();
    };

    void run();
    void notify();
    bool download(const Request &request, int output,
                  std::uint64_t &downloaded, std::uint64_t &total,
                  std::string &error);

    int eventFd_ = -1;
    std::array<std::thread, 3> workers_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Request> requests_;
    std::unordered_map<std::uint64_t, Entry> entries_;
    bool stopping_ = false;
};

} // namespace qq::ui
