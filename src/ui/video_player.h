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
    bool openAudio(const std::string &url);
    void close();
    bool togglePause();
    bool setVolume(int volume);
    bool paused() const { return paused_; }
    bool ended() const { return ended_; }
    int volume() const { return volume_; }
    bool failed() const { return failed_; }
    int eventFd() const { return eventFd_; }
    bool readEvents();

private:
    bool openInternal(std::uintptr_t window, const std::string &url,
                      bool audioOnly);
    mpv_handle *player_ = nullptr;
    int eventFd_ = -1;
    bool paused_ = false;
    bool ended_ = false;
    bool failed_ = false;
    int volume_ = 100;
};

} // namespace qq::ui
