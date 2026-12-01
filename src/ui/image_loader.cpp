#include "image_loader.h"

#include <algorithm>
#include <cerrno>
#include <exception>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

namespace qq::ui {
namespace {
constexpr std::size_t maxRequests = 64;
constexpr std::size_t maxAvatarRequests = 48;
constexpr std::size_t maxResults = 4;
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
    worker_ = std::thread(&ImageLoader::run, this);
    return true;
}

void ImageLoader::request(Key key, const std::string &url)
{
    if (key.id == 0 || eventFd_ < 0) return;
    const bool thumbnail = key.kind == Kind::Thumbnail;
    {
        const std::lock_guard lock(mutex_);
        const auto matches = [key](const auto &item) { return item.key == key; };
        if (stopping_ || active_ == key
            || std::any_of(requests_.begin(), requests_.end(), matches)
            || std::any_of(results_.begin(), results_.end(), matches)
            || requests_.size() >= (thumbnail ? maxRequests : maxAvatarRequests)) {
            return;
        }
        if (thumbnail) requests_.push_front({key, url});
        else requests_.push_back({key, {}});
    }
    changed_.notify_one();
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
    changed_.notify_one();
    return results;
}

void ImageLoader::shutdown()
{
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_one();
    if (worker_.joinable()) worker_.join();
}

void ImageLoader::run()
{
    for (;;) {
        Request request;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] {
                return stopping_ || (!requests_.empty() && results_.size() < maxResults);
            });
            if (stopping_) return;
            request = std::move(requests_.front());
            requests_.pop_front();
            active_ = request.key;
        }
        Bytes bytes;
        try {
            bytes = fetch_(request.key, request.url);
        } catch (const std::exception &) {
            // A failed decoration should leave its placeholder intact.
        }
        {
            const std::lock_guard lock(mutex_);
            if (stopping_) return;
            results_.push_back({request.key, std::move(bytes)});
            active_.reset();
        }
        while (::eventfd_write(eventFd_, 1) < 0 && errno == EINTR) {}
    }
}

} // namespace qq::ui
