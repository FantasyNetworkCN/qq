#pragma once

#include <cstdint>
#include <string>

struct mpv_handle;

namespace qq::ui {

// Plays media inside this process. libmpv renders into the supplied X11
// window and never launches an external player process.
class VideoPlayer
{
public:
    VideoPlayer() = default;
    ~VideoPlayer();
    VideoPlayer(const VideoPlayer &) = delete;
    VideoPlayer &operator=(const VideoPlayer &) = delete;

    bool open(std::uintptr_t window, const std::string &url);
    void close();

private:
    mpv_handle *player_ = nullptr;
};

} // namespace qq::ui
