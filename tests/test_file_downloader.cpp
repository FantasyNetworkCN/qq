#include "ui/file_downloader.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace
{
void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}
} // namespace

int main()
{
    try {
        setenv("XDG_DOWNLOAD_DIR", "/tmp/qq-download-test", 1);
        const auto directory = qq::ui::FileDownloader::downloadDirectory();
        require(directory == "/tmp/qq-download-test/QQ",
                "download directory must use XDG downloads/QQ");
        require(qq::ui::FileDownloader::sanitizeFileName("../../a\tb.txt") == ".._.._a_b.txt",
                "file name sanitization failed");
        require(qq::ui::FileDownloader::sanitizeFileName("") == "QQ文件",
                "empty file name fallback failed");
        require(qq::ui::FileDownloader::sanitizeFileName(std::string(300, 'x')).size() == 180,
                "download file names were not bounded");
        require(qq::ui::FileDownloader::sanitizeFileName(std::string(179, 'a') + "文.txt").size() ==
                    179,
                "long UTF-8 name truncated mid-character");
        if (const char *url = std::getenv("QQ_TEST_FILE_URL")) {
            using Downloader = qq::ui::FileDownloader;
            using State = Downloader::State;
            auto path = std::filesystem::temp_directory_path() /
                        ("qq-download-" + std::to_string(::getpid()));
            require(std::filesystem::create_directory(path), "cannot isolate download test");
            setenv("XDG_DOWNLOAD_DIR", path.c_str(), 1);
            Downloader d;
            require(d.start(), "worker start");
            const auto await = [&](int id, auto ready) {
                for (int i = 0; i < 500; ++i) {
                    if (auto info = d.snapshot(id); info && ready(*info))
                        return *info;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                throw std::runtime_error("download timeout");
            };
            auto done = [](auto s) {
                return s.state == State::Completed || s.state == State::Failed;
            };
            for (int id : {1, 2})
                require(d.request(id, std::string(url) + "/ok", "same.pdf"), "start duplicate");
            auto first = await(1, done), second = await(2, done);
            require(first.state == State::Completed && second.state == State::Completed &&
                        first.path != second.path && first.bytes == 65536 && second.bytes == 65536,
                    "parallel files lost");
            require(d.request(3, std::string(url) + "/slow", "cancel.zip"), "start slow");
            await(3, [](auto s) { return s.bytes > 0; });
            require(d.cancel(3), "cancel active");
            await(3, [](auto s) { return s.state == State::Cancelled; });
            require(!std::filesystem::exists(path / "QQ/cancel.zip"), "cancel left file");
            require(d.request(3, std::string(url) + "/broken", "retry.txt"), "retry cancel");
            require(await(3, done).state == State::Failed, "partial marked completed");
            require(d.request(3, std::string(url) + "/ok", "retry.txt"), "retry failed");
            require(await(3, done).state == State::Completed, "retry did not complete");
            d.shutdown();
            require(std::distance(std::filesystem::directory_iterator(path / "QQ"),
                                  std::filesystem::directory_iterator{}) == 3,
                    "stale partial files");
            std::filesystem::remove_all(path);
        }
        std::cout << "file downloader tests passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "file downloader tests failed: " << error.what() << '\n';
        return 1;
    }
}
