#include "image_loader.h"

#include <algorithm>
#include <cerrno>
#include <exception>
#include <iterator>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

namespace qq::ui {
namespace {
constexpr std::array<std::size_t, 3> maxRequests{64, 24, 1};
constexpr std::array<std::size_t, 6> workerLanes{0, 0, 1, 1, 1, 2};
constexpr std::size_t maxResults = 12;
}

ImageLoader::ImageLoader(Fetch fetch) : fetch_(std::move(fetch)) {}

ImageLoader::~ImageLoader()
{
    shutdown();
    if (eventFd_ >= 0) ::close(eventFd_);
}

bool ImageLoader::start()
{
    if (eventFd_ >= 0) return true;
    eventFd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (eventFd_ < 0) return false;
    for (std::size_t worker = 0; worker < workers_.size(); ++worker) {
        workers_[worker] = std::thread(&ImageLoader::run, this, workerLanes[worker]);
    }
    return true;
}

void ImageLoader::request(Key key, const std::string &url, Priority priority)
{
    if (key.id == 0 || eventFd_ < 0) return;
    const std::size_t lane = (key.kind == Kind::Preview || key.kind == Kind::Video) ? 2
        : (key.kind == Kind::Clipboard || key.kind == Kind::Thumbnail
           || key.kind == Kind::AnimatedThumbnail
           || key.kind == Kind::VideoThumbnail) ? 1 : 0;
    {
        const std::lock_guard lock(mutex_);
        const auto matches = [key](const auto &item) { return item.key == key; };
        if (stopping_
            || std::find(active_.begin(), active_.end(), key) != active_.end()
            || std::any_of(results_.begin(), results_.end(), matches)) return;
        auto &pending = requests_[lane];
        if (key.kind == Kind::Clipboard) {
            std::erase_if(pending, [](const Request &r) { return r.key.kind == Kind::Clipboard; });
            if (pending.size() >= maxRequests[lane]) pending.pop_back();
            pending.push_front({key, url, priority});
            changed_.notify_all();
            return;
        }
        const auto existing = std::find_if(pending.begin(), pending.end(), matches);
        if (existing != pending.end()) {
            if (priority == Priority::VisibleSender && existing->priority != priority) {
                existing->priority = priority;
                std::rotate(pending.begin(), existing, std::next(existing));
            }
            return;
        }
        if (pending.size() >= maxRequests[lane]) {
            // Only the most recently opened preview is still useful.
            if (lane != 2 && (priority != Priority::VisibleSender
                || pending.back().priority == Priority::VisibleSender)) return;
            pending.pop_back();
        }
        if (priority == Priority::VisibleSender) pending.push_front({key, {}, priority});
        else pending.push_back({key, url, priority});
    }
    changed_.notify_all();
}

std::deque<ImageLoader::Result> ImageLoader::takeResults()
{
    if (eventFd_ < 0) return {};
    eventfd_t count{};
    while (::eventfd_read(eventFd_, &count) < 0 && errno == EINTR) {}
    std::deque<Result> results;
    {
        const std::lock_guard lock(mutex_);
        results.swap(results_);
    }
    changed_.notify_all();
    return results;
}

void ImageLoader::shutdown()
{
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_all();
    for (auto &worker : workers_) {
        if (worker.joinable()) worker.join();
    }
}

void ImageLoader::run(std::size_t lane)
{
    for (;;) {
        Request request;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this, lane] {
                return stopping_ || (!requests_[lane].empty() && results_.size() < maxResults);
            });
            if (stopping_) return;
            request = std::move(requests_[lane].front());
            requests_[lane].pop_front();
            active_.push_back(request.key);
        }
        Bytes bytes;
        try {
            bytes = fetch_(request.key, request.url);
        } catch (const std::exception &) {
            // A failed decoration should leave its placeholder intact.
        }
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return stopping_ || results_.size() < maxResults; });
            if (stopping_) return;
            results_.push_back({request.key, std::move(bytes)});
            const auto active =
                std::find(active_.begin(), active_.end(), request.key);
            if (active != active_.end()) active_.erase(active);
        }
        while (::eventfd_write(eventFd_, 1) < 0 && errno == EINTR) {}
    }
}

} // namespace qq::ui
