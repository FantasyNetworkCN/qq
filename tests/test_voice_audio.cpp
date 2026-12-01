#include "ui/voice_audio.h"
#include "qqavatar.h"

#include <poll.h>

#include <chrono>
#include <iostream>
#include <stdexcept>

namespace qq::avatar {

std::vector<std::uint8_t> fetchMediaBytes(const std::string &, std::size_t)
{
    // Simulate a download failure without depending on the network or codec.
    return {};
}

} // namespace qq::avatar

int main()
{
    using namespace std::chrono_literals;
    try {
        qq::ui::VoiceAudio audio;
        if (!audio.start()) throw std::runtime_error("voice worker did not start");
        // Let the worker go idle: task submission must wake it, not just the UI.
        std::this_thread::sleep_for(50ms);
        audio.request(1, "https://example.test/voice.silk");
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto snapshot = audio.snapshot(1);
            if (snapshot && snapshot->state == qq::ui::VoiceAudio::State::Failed) {
                if (snapshot->error != "语音下载失败") {
                    throw std::runtime_error("the download failure was not reported");
                }
                return 0;
            }
            pollfd event{audio.eventFd(), POLLIN, 0};
            if (::poll(&event, 1, 100) > 0) audio.readEvents();
        }
        throw std::runtime_error("enqueue did not wake the voice download worker");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
