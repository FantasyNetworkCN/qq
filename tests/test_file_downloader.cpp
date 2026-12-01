#include "ui/file_downloader.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}
} // namespace

int main()
{
    try {
        setenv("XDG_DOWNLOAD_DIR", "/tmp/qq-download-test", 1);
        const auto directory = qq::ui::FileDownloader::downloadDirectory();
        require(directory == "/tmp/qq-download-test/QQ",
                "download directory must use XDG downloads/QQ");
        require(qq::ui::FileDownloader::sanitizeFileName("../../a\tb.txt")
                    == ".._.._a_b.txt",
                "file name sanitization failed");
        require(qq::ui::FileDownloader::sanitizeFileName("")
                    == "QQ文件",
                "empty file name fallback failed");
        require(qq::ui::FileDownloader::sanitizeFileName(
                    std::string(300, 'x')).size() == 180,
                "download file names were not bounded");
        std::cout << "file downloader tests passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "file downloader tests failed: " << error.what() << '\n';
        return 1;
    }
}
