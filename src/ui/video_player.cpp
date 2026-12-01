#include "video_player.h"

#include <mpv/client.h>

#include <algorithm>
#include <cerrno>
#include <clocale>
#include <cstdint>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

namespace qq::ui {

VideoPlayer::~VideoPlayer()
{
    close();
}

bool VideoPlayer::open(std::uintptr_t window, const std::string &url)
{
    close();
    if (window == 0 || url.empty()) return false;
    // libmpv parses media timestamps and filters with the C numeric locale.
    std::setlocale(LC_NUMERIC, "C");
    player_ = mpv_create();
    if (!player_) return false;
    eventFd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (eventFd_ < 0) {
        close();
        return false;
    }

    // The host supplies an X11 window even in a Wayland desktop session.
    // Automatic GPU context selection can choose Wayland and ignore wid.
    constexpr std::pair<const char *, const char *> options[] = {
        {"terminal", "no"},
        {"config", "no"},
        {"idle", "yes"},
        {"keep-open", "yes"},
        {"force-window", "no"},
        {"osc", "no"},
        {"load-scripts", "no"},
        {"load-stats-overlay", "no"},
        {"load-osd-console", "no"},
        {"load-auto-profiles", "no"},
        {"load-select", "no"},
        {"load-positioning", "no"},
        {"load-commands", "no"},
        {"load-context-menu", "no"},
        {"osd-level", "0"},
        {"osd-bar", "no"},
        {"input-default-bindings", "no"},
        {"input-builtin-bindings", "no"},
        {"input-builtin-dragging", "no"},
        {"input-cursor", "no"},
        {"input-vo-keyboard", "no"},
        {"input-media-keys", "no"},
        {"input-terminal", "no"},
        {"hwdec", "auto-safe"},
        {"vo", "gpu,x11"},
        {"gpu-api", "opengl"},
        {"gpu-context", "x11egl"},
        {"ytdl", "no"},
        {"audio-file-auto", "no"},
        {"sub-auto", "no"},
        {"cover-art-auto", "no"},
        {"audio-client-name", "QQ"},
        {"http-header-fields",
         "User-Agent: Mozilla/4.0 (compatible; MSIE 6.0; Windows NT 5.1),"
         "Referer: https://im.qq.com/"},
    };
    for (const auto &[name, value] : options) {
        if (mpv_set_option_string(player_, name, value) < 0) {
            close();
            return false;
        }
    }
    std::int64_t windowId = static_cast<std::int64_t>(window);
    if (mpv_set_option(player_, "wid", MPV_FORMAT_INT64, &windowId) < 0
        || mpv_initialize(player_) < 0) {
        close();
        return false;
    }
    mpv_set_wakeup_callback(player_, [](void *context) {
        const auto *self = static_cast<VideoPlayer *>(context);
        while (::eventfd_write(self->eventFd_, 1) < 0 && errno == EINTR) {}
    }, this);
    if (mpv_observe_property(player_, 1, "pause", MPV_FORMAT_FLAG) < 0
        || mpv_observe_property(player_, 2, "volume", MPV_FORMAT_DOUBLE) < 0
        || mpv_observe_property(player_, 3, "eof-reached", MPV_FORMAT_FLAG) < 0) {
        close();
        return false;
    }
    const char *command[] = {"loadfile", url.c_str(), "replace", nullptr};
    const int result = mpv_command(player_, command);
    if (result < 0) {
        close();
        return false;
    }
    return true;
}

void VideoPlayer::close()
{
    // Keep the notification fd alive until all libmpv callbacks have stopped.
    if (player_) mpv_terminate_destroy(player_);
    player_ = nullptr;
    if (eventFd_ >= 0) ::close(eventFd_);
    eventFd_ = -1;
    paused_ = false;
    ended_ = false;
    failed_ = false;
    volume_ = 100;
}

bool VideoPlayer::togglePause()
{
    if (!player_ || failed_) return false;
    int pause = !paused_;
    if (ended_) {
        const char *command[] = {"seek", "0", "absolute+exact", nullptr};
        if (mpv_command(player_, command) < 0) return false;
        ended_ = false;
        pause = 0;
    }
    if (mpv_set_property(player_, "pause", MPV_FORMAT_FLAG, &pause) < 0) return false;
    paused_ = pause;
    return true;
}

bool VideoPlayer::setVolume(int volume)
{
    if (!player_ || failed_) return false;
    double value = std::clamp(volume, 0, 100);
    if (mpv_set_property(player_, "volume", MPV_FORMAT_DOUBLE, &value) < 0) return false;
    volume_ = static_cast<int>(value);
    return true;
}

bool VideoPlayer::readEvents()
{
    if (!player_) return false;
    eventfd_t count{};
    while (::eventfd_read(eventFd_, &count) < 0 && errno == EINTR) {}
    const bool wasPaused = paused_;
    const bool wasFailed = failed_;
    const int oldVolume = volume_;
    for (;;) {
        const auto *event = mpv_wait_event(player_, 0);
        if (event->event_id == MPV_EVENT_NONE) break;
        if (event->event_id == MPV_EVENT_END_FILE) {
            const auto *end = static_cast<mpv_event_end_file *>(event->data);
            if (end->reason == MPV_END_FILE_REASON_ERROR) failed_ = true;
        }
    }
    int pause = 0;
    int ended = 0;
    double volume = volume_;
    if (mpv_get_property(player_, "pause", MPV_FORMAT_FLAG, &pause) >= 0) paused_ = pause;
    if (mpv_get_property(player_, "eof-reached", MPV_FORMAT_FLAG, &ended) >= 0) ended_ = ended;
    if (mpv_get_property(player_, "volume", MPV_FORMAT_DOUBLE, &volume) >= 0) {
        volume_ = static_cast<int>(std::clamp(volume, 0.0, 100.0));
    }
    return wasPaused != paused_ || wasFailed != failed_ || oldVolume != volume_;
}

} // namespace qq::ui
