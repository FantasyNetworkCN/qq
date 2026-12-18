#pragma once

#include <array>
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

// Fetches assets off both the Qt GUI and QQ protocol threads. The UI requests
// only images it is about to draw; results never go through the protocol pipe.
class ImageLoader
{
public:
    enum class Kind {
        UserAvatar,
        GroupAvatar,
        Thumbnail,
        AnimatedThumbnail,
        VideoThumbnail,
        Video,
        Clipboard,
        Preview
    };
    enum class Priority { Normal, VisibleSender };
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
    void request(Key key, const std::string &url = {},
                 Priority priority = Priority::Normal);
    std::deque<Result> takeResults();
    void shutdown();

private:
    struct Request { Key key; std::string url; Priority priority; };
    void run(std::size_t lane);

    Fetch fetch_;
    int eventFd_ = -1;
    std::array<std::thread, 6> workers_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stopping_ = false;
    std::array<std::deque<Request>, 3> requests_;
    std::vector<Key> active_;
    std::deque<Result> results_;
};

} // namespace qq::ui
