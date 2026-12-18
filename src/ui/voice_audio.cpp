#include "voice_audio.h"

#include "qqavatar.h"

#include <dlfcn.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace qq::ui {
namespace {
constexpr std::size_t kMaximumSilkBytes = 8 * 1024 * 1024;
// Leave room for the image caches and the next WAV being prepared.
constexpr std::size_t kReadyVoiceLimit = 4;
constexpr int kSampleRate = 24000;
constexpr std::size_t kMaximumSamples =
    static_cast<std::size_t>(kSampleRate) * 180;

struct SilkDecControl
{
    int apiSampleRate;
    int channelsApi;
    int channelsInternal;
    int maximumInternalSampleRate;
    int payloadSizeMs;
};

void writeU16(std::ostream &output, std::uint16_t value)
{
    const std::array<char, 2> bytes{
        static_cast<char>(value & 0xff),
        static_cast<char>((value >> 8) & 0xff)};
    output.write(bytes.data(), bytes.size());
}

void writeU32(std::ostream &output, std::uint32_t value)
{
    const std::array<char, 4> bytes{
        static_cast<char>(value & 0xff),
        static_cast<char>((value >> 8) & 0xff),
        static_cast<char>((value >> 16) & 0xff),
        static_cast<char>((value >> 24) & 0xff)};
    output.write(bytes.data(), bytes.size());
}

// Use a unique, owner-only file: recordings can contain private speech.
std::string writeTemporaryAudio(std::span<const std::uint8_t> bytes,
                                std::span<const std::uint8_t> payload = {})
{
    auto path = (std::filesystem::temp_directory_path() / "qq-voice-XXXXXX").string();
    const int fd = ::mkstemp(path.data());
    if (fd < 0) throw std::runtime_error("QQ 语音缓存写入失败");
    const auto write = [fd](std::span<const std::uint8_t> data) {
        while (!data.empty()) {
            const auto written = ::write(fd, data.data(), data.size());
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) return false;
            data = data.subspan(static_cast<std::size_t>(written));
        }
        return true;
    };
    const bool written = write(bytes) && write(payload);
    const int closed = ::close(fd);
    if (!written || closed != 0) {
        ::unlink(path.c_str());
        throw std::runtime_error("QQ 语音缓存写入失败");
    }
    return path;
}

std::string writeWave(const std::vector<std::int16_t> &samples)
{
    const auto dataBytes = static_cast<std::uint32_t>(samples.size() * sizeof(std::int16_t));
    std::ostringstream output(std::ios::binary | std::ios::out);
    output.write("RIFF", 4);
    writeU32(output, static_cast<std::uint32_t>(36 + dataBytes));
    output.write("WAVEfmt ", 8);
    writeU32(output, 16);
    writeU16(output, 1);
    writeU16(output, 1);
    writeU32(output, kSampleRate);
    writeU32(output, kSampleRate * 2);
    writeU16(output, 2);
    writeU16(output, 16);
    output.write("data", 4);
    writeU32(output, static_cast<std::uint32_t>(dataBytes));
    const auto header = output.str();
    return writeTemporaryAudio(
        {reinterpret_cast<const std::uint8_t *>(header.data()), header.size()},
        {reinterpret_cast<const std::uint8_t *>(samples.data()), dataBytes});
}
} // namespace

VoiceAudio::VoiceAudio() = default;

VoiceAudio::~VoiceAudio()
{
    shutdown();
}

bool VoiceAudio::start()
{
    if (worker_.joinable()) return true;
    eventFd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (eventFd_ < 0) return false;
    try {
        worker_ = std::thread(&VoiceAudio::run, this);
    } catch (const std::exception &) {
        ::close(eventFd_);
        eventFd_ = -1;
        return false;
    }
    return true;
}

void VoiceAudio::request(std::uint64_t id, const std::string &url)
{
    if (id == 0 || url.empty()) {
        std::lock_guard lock(mutex_);
        entries_[id] = {State::Failed, {}, "语音下载地址不可用", 0};
        return notify();
    }
    {
        std::lock_guard lock(mutex_);
        const auto existing = entries_.find(id);
        if (stopping_) return;
        if (existing != entries_.end()
            && (existing->second.state == State::Loading
                || existing->second.state == State::Ready)) {
            return;
        }
        entries_[id] = {State::Loading, {}, {}, 0};
        requests_.push_back({id, url});
    }
    changed_.notify_one();
    notify();
}

std::optional<VoiceAudio::Snapshot> VoiceAudio::snapshot(std::uint64_t id) const
{
    std::lock_guard lock(mutex_);
    const auto found = entries_.find(id);
    if (found == entries_.end()) return std::nullopt;
    return Snapshot{
        found->second.state, found->second.path,
        found->second.error, found->second.duration};
}

void VoiceAudio::readEvents()
{
    if (eventFd_ < 0) return;
    eventfd_t count = 0;
    while (::eventfd_read(eventFd_, &count) < 0 && errno == EINTR) {}
}

void VoiceAudio::shutdown()
{
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        stopping_ = true;
        requests_.clear();
    }
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();
    if (eventFd_ >= 0) {
        ::close(eventFd_);
        eventFd_ = -1;
    }
    removeTemporaryFiles();
}

void VoiceAudio::run()
{
    for (;;) {
        Request request;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [&] {
                return stopping_ || !requests_.empty();
            });
            if (stopping_) break;
            request = std::move(requests_.front());
            requests_.pop_front();
        }
        std::string path;
        std::string error;
        std::uint32_t duration = 0;
        try {
            path = prepare(request.url, duration);
            if (path.empty()) error = "语音解码失败";
        } catch (const std::exception &exception) {
            error = exception.what();
        }
        {
            std::lock_guard lock(mutex_);
            auto &entry = entries_[request.id];
            if (path.empty()) {
                entry = {State::Failed, {}, error, 0};
            } else {
                entry = {State::Ready, path, {}, duration};
                readyOrder_.push_back(request.id);
                while (readyOrder_.size() > kReadyVoiceLimit) {
                    const auto expiredId = readyOrder_.front();
                    readyOrder_.pop_front();
                    if (expiredId == request.id) continue;
                    const auto expired = entries_.find(expiredId);
                    if (expired == entries_.end()) continue;
                    std::error_code ignored;
                    std::filesystem::remove(expired->second.path, ignored);
                    entries_.erase(expired);
                }
            }
        }
        notify();
    }
}

void VoiceAudio::notify()
{
    if (eventFd_ < 0) return;
    while (::eventfd_write(eventFd_, 1) < 0 && errno == EINTR) {}
}

std::string VoiceAudio::prepare(const std::string &url,
                                std::uint32_t &duration)
{
    const auto bytes = qq::avatar::fetchMediaBytes(url, kMaximumSilkBytes);
    if (bytes.empty()) throw std::runtime_error("语音下载失败");
    const std::string_view audio(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    // Older voice attachments can contain native AMR rather than SILK
    // despite using the same filename extension. Let Qt Multimedia decode AMR.
    if (audio.starts_with("#!AMR\n") || audio.starts_with("#!AMR-WB\n")) {
        return writeTemporaryAudio(bytes);
    }
    return decodeSilk(bytes, duration);
}

VoiceAudio::Decoder VoiceAudio::loadDecoder()
{
    static std::once_flag once;
    static Decoder decoder;
    std::call_once(once, [] {
        std::array<char, 4096> executable{};
        const ssize_t length = ::readlink(
            "/proc/self/exe", executable.data(), executable.size() - 1);
        if (length > 0) {
            executable[static_cast<std::size_t>(length)] = '\0';
            const auto stub =
                std::filesystem::path(executable.data()).parent_path()
                / "libbugly.so";
            if (std::filesystem::exists(stub)) {
                ::dlopen(stub.c_str(), RTLD_NOW | RTLD_GLOBAL | RTLD_NODELETE);
            }
        }
        std::vector<std::string> candidates;
        if (const char *configured = std::getenv("QQ_AVSDK_PLUGIN");
            configured && *configured) {
            candidates.emplace_back(configured);
        }
        candidates.emplace_back(
            "/opt/QQ/resources/app/avsdk/libAVSDKPlugin.so");
        candidates.emplace_back(
            "/usr/lib/qq/resources/app/avsdk/libAVSDKPlugin.so");

        for (const auto &path : candidates) {
            decoder.library = ::dlopen(
                path.c_str(), RTLD_LAZY | RTLD_LOCAL | RTLD_NODELETE);
            if (decoder.library) break;
        }
        if (!decoder.library) return;
        decoder.getSize = reinterpret_cast<Decoder::GetSize>(
            ::dlsym(decoder.library, "SKP_Silk_SDK_Get_Decoder_Size"));
        decoder.init = reinterpret_cast<Decoder::Init>(
            ::dlsym(decoder.library, "SKP_Silk_SDK_InitDecoder"));
        decoder.decode = reinterpret_cast<Decoder::Decode>(
            ::dlsym(decoder.library, "SKP_Silk_SDK_Decode"));
    });
    return decoder;
}

std::string VoiceAudio::decodeSilk(
    const std::vector<std::uint8_t> &data, std::uint32_t &duration)
{
    constexpr std::string_view header = "#!SILK_V3";
    const auto found = std::search(data.begin(), data.end(),
                                   header.begin(), header.end());
    if (found == data.end()) throw std::runtime_error("不是有效的 QQ 语音");
    const std::size_t payloadStart =
        static_cast<std::size_t>(found - data.begin()) + header.size();
    const Decoder decoder = loadDecoder();
    if (!decoder.library || !decoder.getSize || !decoder.init || !decoder.decode) {
        throw std::runtime_error("SILK 解码器不可用");
    }

    int decoderBytes = 0;
    if (decoder.getSize(&decoderBytes) != 0 || decoderBytes <= 0) {
        throw std::runtime_error("SILK 解码器初始化失败");
    }
    std::vector<std::uint8_t> state(
        static_cast<std::size_t>(decoderBytes), 0);
    if (decoder.init(state.data()) != 0) {
        throw std::runtime_error("SILK 解码器初始化失败");
    }

    SilkDecControl control{kSampleRate, 1, 1, kSampleRate, 20};
    std::vector<std::int16_t> pcm;
    pcm.reserve(kSampleRate * 8);
    std::size_t offset = payloadStart;
    while (offset + 2 <= data.size() && pcm.size() < kMaximumSamples) {
        const std::uint16_t packetBytes =
            static_cast<std::uint16_t>(data[offset])
            | static_cast<std::uint16_t>(data[offset + 1]) << 8;
        offset += 2;
        if (packetBytes == 0 || packetBytes > data.size() - offset) break;
        std::array<std::int16_t, 9600> samples{};
        int sampleCount = 0;
        const int result = decoder.decode(
            state.data(), &control, 0, data.data() + offset, packetBytes,
            samples.data(), &sampleCount,
            static_cast<int>(samples.size() * sizeof(std::int16_t)));
        if (result != 0 || sampleCount <= 0
            || sampleCount > static_cast<int>(samples.size())) {
            throw std::runtime_error("QQ 语音解码失败");
        }
        const std::size_t remaining =
            kMaximumSamples - std::min(kMaximumSamples, pcm.size());
        const std::size_t append = std::min<std::size_t>(
            static_cast<std::size_t>(sampleCount), remaining);
        pcm.insert(pcm.end(), samples.begin(), samples.begin() + append);
        offset += packetBytes;
    }
    if (pcm.empty()) throw std::runtime_error("QQ 语音没有可播放内容");
    duration = static_cast<std::uint32_t>(
        (pcm.size() + kSampleRate - 1) / kSampleRate);

    return writeWave(pcm);
}

void VoiceAudio::removeTemporaryFiles()
{
    std::lock_guard lock(mutex_);
    for (const auto &[id, entry] : entries_) {
        (void)id;
        if (entry.path.empty()) continue;
        std::error_code ignored;
        std::filesystem::remove(entry.path, ignored);
    }
    entries_.clear();
    readyOrder_.clear();
}

} // namespace qq::ui
