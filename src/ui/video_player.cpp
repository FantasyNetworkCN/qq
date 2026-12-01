#include "video_player.h"

#include <mpv/client.h>

#include <clocale>
#include <cstdint>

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

    const auto option = [&](const char *name, const char *value) {
        mpv_set_option_string(player_, name, value);
    };
    option("terminal", "no");
    option("idle", "yes");
    option("keep-open", "no");
    option("force-window", "yes");
    option("osc", "yes");
    option("input-default-bindings", "yes");
    option("input-vo-keyboard", "yes");
    option("hwdec", "auto-safe");
    option("vo", "gpu,x11");
    option("ytdl", "no");
    option("audio-file-auto", "no");
    option("sub-auto", "no");
    option("cover-art-auto", "no");
    option("audio-client-name", "QQ");
    option("http-header-fields",
           "User-Agent: Mozilla/4.0 (compatible; MSIE 6.0; Windows NT 5.1),"
           "Referer: https://im.qq.com/");
    std::int64_t windowId = static_cast<std::int64_t>(window);
    mpv_set_option(player_, "wid", MPV_FORMAT_INT64, &windowId);

    if (mpv_initialize(player_) < 0) {
        mpv_terminate_destroy(player_);
        player_ = nullptr;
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
    if (!player_) return;
    mpv_terminate_destroy(player_);
    player_ = nullptr;
}

} // namespace qq::ui
