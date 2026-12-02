#include "ui/voice_audio.h"
#include "qqavatar.h"

#include <poll.h>
#include <sys/stat.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace qq::avatar {

std::vector<std::uint8_t> fetchMediaBytes(const std::string &url, std::size_t)
{
    if (url.ends_with(".amr")) return {'#', '!', 'A', 'M', 'R', '\n', 0x7c};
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
                audio.request(2, "https://example.test/voice.amr");
                break;
            }
            pollfd event{audio.eventFd(), POLLIN, 0};
            if (::poll(&event, 1, 100) > 0) audio.readEvents();
        }
        const auto voice = audio.snapshot(1);
        if (!voice || voice->state != qq::ui::VoiceAudio::State::Failed) {
            throw std::runtime_error("enqueue did not wake the voice download worker");
        }
        const auto amrDeadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < amrDeadline) {
            if (const auto snapshot = audio.snapshot(2);
                snapshot && snapshot->state == qq::ui::VoiceAudio::State::Ready) {
                struct stat info{};
                if (::stat(snapshot->path.c_str(), &info) != 0 || (info.st_mode & 0777) != 0600) {
                    throw std::runtime_error("voice file is not private");
                }
                std::ifstream file(snapshot->path, std::ios::binary);
                std::string data(std::istreambuf_iterator<char>(file), {});
                if (data != "#!AMR\n\x7c") throw std::runtime_error("AMR bytes changed");
                audio.shutdown();
                if (std::filesystem::exists(snapshot->path)) {
                    throw std::runtime_error("voice file was not cleaned up");
                }
                return 0;
            }
            pollfd event{audio.eventFd(), POLLIN, 0};
            if (::poll(&event, 1, 100) > 0) audio.readEvents();
        }
        throw std::runtime_error("AMR voice was not prepared for playback");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
