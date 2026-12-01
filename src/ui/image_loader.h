#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace qq::ui {

// Fetches assets off both the X11 and QQ protocol threads. The UI requests
// only images it is about to draw; results never go through the protocol pipe.
class ImageLoader
{
public:
    enum class Kind { UserAvatar, GroupAvatar, Thumbnail };
    struct Key
    {
        Kind kind;
        std::uint64_t id;
        bool operator==(const Key &) const = default;
    };
    using Bytes = std::vector<std::uint8_t>;
    struct Result { Key key; Bytes bytes; };
    using Fetch = std::function<Bytes(Key, const std::string &)>;

    explicit ImageLoader(Fetch fetch);
    ~ImageLoader();
    bool start();
    int eventFd() const { return eventFd_; }
    void request(Key key, const std::string &url = {});
    std::deque<Result> takeResults();
    void shutdown();

private:
    struct Request { Key key; std::string url; };
    void run();

    Fetch fetch_;
    int eventFd_ = -1;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stopping_ = false;
    std::deque<Request> requests_;
    std::optional<Key> active_;
    std::deque<Result> results_;
};

} // namespace qq::ui
