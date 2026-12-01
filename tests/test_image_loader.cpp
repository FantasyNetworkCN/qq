#include "ui/image_loader.h"

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <poll.h>
#include <stdexcept>

namespace {
using qq::ui::ImageLoader;
using Kind = ImageLoader::Kind;
using namespace std::chrono_literals;

void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

void testBlockedFetch()
{
    const ImageLoader::Key user{Kind::UserAvatar, 1};
    const ImageLoader::Key group{Kind::GroupAvatar, 1};
    const ImageLoader::Key media{Kind::Thumbnail, 2};
    std::promise<void> started;
    std::promise<void> release;
    auto startedSignal = started.get_future();
    auto releaseSignal = release.get_future();
    std::atomic_int calls = 0;
    ImageLoader loader([&](auto key, const auto &url) -> ImageLoader::Bytes {
        ++calls;
        if (key == user) {
            started.set_value();
            if (releaseSignal.wait_for(3s) != std::future_status::ready) return {};
            return {1};
        }
        if (key == media && url == "https://example.test/preview") return {2, 0, 2};
        if (key == group) return {3};
        throw std::runtime_error("mock network error");
    });
    require(loader.start(), "cannot start image loader");
    loader.request(user);
    require(startedSignal.wait_for(2s) == std::future_status::ready,
            "mock slow asset did not begin");
    // A blocked fetch must not prevent the UI from enqueuing other work.
    loader.request(user);
    loader.request(group);
    loader.request(media, "https://example.test/preview");
    loader.request(media, "https://example.test/preview");
    pollfd event{loader.eventFd(), POLLIN, 0};
    const auto readyWhileBlocked = ::poll(&event, 1, 0);
    release.set_value();
    require(readyWhileBlocked == 0, "asset completed before the CDN released it");

    std::vector<ImageLoader::Result> received;
    while (received.size() < 3) {
        require(::poll(&event, 1, 2000) == 1 && (event.revents & POLLIN),
                "background image result did not wake the UI");
        for (auto &result : loader.takeResults()) received.push_back(std::move(result));
    }
    require(received.size() == 3 && calls == 3, "duplicate assets were downloaded");
    require(received[0].key == user && received[0].bytes == ImageLoader::Bytes{1},
            "user avatar result was lost");
    require(received[1].key == media && received[1].bytes == ImageLoader::Bytes{2, 0, 2},
            "visible thumbnail did not get priority or its bytes were changed");
    require(received[2].key == group && received[2].bytes == ImageLoader::Bytes{3},
            "user and group avatar keys were conflated");

    const ImageLoader::Key failed{Kind::Thumbnail, 4};
    loader.request(failed, "https://example.test/fail");
    for (;;) {
        require(::poll(&event, 1, 2000) == 1 && (event.revents & POLLIN),
                "failed CDN request did not wake the UI");
        const auto results = loader.takeResults();
        if (results.empty()) continue;
        require(results.size() == 1 && results.front().key == failed
                    && results.front().bytes.empty(),
                "failed asset should keep its placeholder");
        break;
    }
}
} // namespace

int main()
{
    try {
        testBlockedFetch();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "image loader tests failed: " << error.what() << '\n';
        return 1;
    }
}
