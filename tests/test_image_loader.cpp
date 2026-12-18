#include "ui/image_loader.h"

#include <algorithm>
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
    const ImageLoader::Key sidebar{Kind::UserAvatar, 3};
    const ImageLoader::Key sender{Kind::UserAvatar, 4};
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
        if (key == sidebar || key == sender) return {4};
        throw std::runtime_error("mock network error");
    });
    require(loader.start(), "cannot start image loader");
    loader.request(user);
    require(startedSignal.wait_for(2s) == std::future_status::ready,
            "mock slow asset did not begin");
    // A blocked fetch must not prevent the UI from enqueuing other work.
    loader.request(user);
    // Same numeric user/group keys stay distinct and a visible sender is
    // promoted out of the sidebar queue instead of being requested twice.
    loader.request(group);
    loader.request(sidebar);
    loader.request(sender);
    loader.request(sender, {}, ImageLoader::Priority::VisibleSender);
    loader.request(media, "https://example.test/preview");
    loader.request(media, "https://example.test/preview");
    pollfd event{loader.eventFd(), POLLIN, 0};
    auto received = loader.takeResults();
    const auto hasThumbnail = [&] {
        return std::any_of(
            received.begin(), received.end(), [&](const auto &result) {
                return result.key == media
                    && result.bytes == ImageLoader::Bytes{2, 0, 2};
            });
    };
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!hasThumbnail() && std::chrono::steady_clock::now() < deadline) {
        require(::poll(&event, 1, 1000) == 1, "thumbnail result did not wake the UI");
        for (auto &result : loader.takeResults()) received.push_back(std::move(result));
    }
    release.set_value();
    require(hasThumbnail(),
            "a blocked avatar stalled or corrupted the thumbnail result");

    while (received.size() < 5) {
        require(::poll(&event, 1, 2000) == 1 && (event.revents & POLLIN),
                "background image result did not wake the UI");
        for (auto &result : loader.takeResults()) received.push_back(std::move(result));
    }
    require(received.size() == 5 && calls == 5, "duplicate assets were downloaded");
    const auto contains = [&](const ImageLoader::Key &key) {
        return std::any_of(received.begin(), received.end(),
                           [&](const auto &result) { return result.key == key; });
    };
    require(contains(user) && contains(sender) && contains(group)
                && contains(sidebar) && contains(media),
            "one or more avatar results were lost");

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

void testBlockedThumbnail()
{
    std::promise<void> started;
    std::promise<void> release;
    auto startedSignal = started.get_future();
    auto releaseSignal = release.get_future();
    const ImageLoader::Key media{Kind::Thumbnail, 1};
    const ImageLoader::Key sender{Kind::UserAvatar, 2};
    ImageLoader loader([&](auto key, const auto &) -> ImageLoader::Bytes {
        if (key == media) {
            started.set_value();
            releaseSignal.wait_for(3s);
        }
        return {1};
    });
    require(loader.start(), "cannot start image loader");
    loader.request(media);
    require(startedSignal.wait_for(2s) == std::future_status::ready,
            "mock slow thumbnail did not begin");
    loader.request(sender, {}, ImageLoader::Priority::VisibleSender);
    pollfd event{loader.eventFd(), POLLIN, 0};
    const auto readiness = ::poll(&event, 1, 2000);
    const auto results = loader.takeResults();
    release.set_value();
    require(readiness == 1 && results.size() == 1 && results.front().key == sender,
            "group sender avatar was blocked behind a thumbnail");
}

void testAnimatedThumbnailKey()
{
    const ImageLoader::Key still{Kind::Thumbnail, 9};
    const ImageLoader::Key animated{Kind::AnimatedThumbnail, 9};
    ImageLoader loader([&](auto key, const auto &) -> ImageLoader::Bytes {
        return key.kind == Kind::AnimatedThumbnail
            ? ImageLoader::Bytes{0x47, 0x49, 0x46}
            : ImageLoader::Bytes{0x89, 0x50, 0x4e, 0x47};
    });
    require(loader.start(), "cannot start image loader");
    loader.request(still, "https://example.test/image");
    loader.request(animated, "https://example.test/image");
    pollfd event{loader.eventFd(), POLLIN, 0};
    auto results = loader.takeResults();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (results.size() < 2 && std::chrono::steady_clock::now() < deadline) {
        require(::poll(&event, 1, 1000) == 1,
                "animated thumbnail result did not wake the UI");
        for (auto &result : loader.takeResults()) results.push_back(std::move(result));
    }
    require(results.size() == 2,
            "animated and static thumbnails with the same id were deduplicated");
}
void testLatestPreviewWins()
{
    std::promise<void> started, release;
    auto ready = started.get_future();
    auto resume = release.get_future();
    ImageLoader loader([&](auto key, const auto &) -> ImageLoader::Bytes {
        if (key.id == 1) {
            started.set_value();
            resume.wait_for(2s);
        }
        return {1};
    });
    require(loader.start(), "preview worker failed");
    loader.request({Kind::Preview, 1});
    require(ready.wait_for(2s) == std::future_status::ready, "preview did not start");
    loader.request({Kind::Preview, 2});
    loader.request({Kind::Video, 3});
    release.set_value();
    pollfd event{loader.eventFd(), POLLIN, 0};
    std::vector<std::uint64_t> ids;
    while (ids.size() < 2) {
        require(::poll(&event, 1, 2000) == 1, "preview result missing");
        for (auto &result : loader.takeResults())
            ids.push_back(result.key.id);
    }
    require(ids == std::vector<std::uint64_t>{1, 3}, "stale preview displaced new video");
}
} // namespace

int main()
{
    try {
        testBlockedFetch();
        testBlockedThumbnail();
        testAnimatedThumbnailKey();
        testLatestPreviewWins();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "image loader tests failed: " << error.what() << '\n';
        return 1;
    }
}
