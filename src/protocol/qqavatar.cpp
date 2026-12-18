#include "qqavatar.h"

#include "qqhttp.h"
#include "qqtcp.h"

#include <jpeglib.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <png.h>
#include <json-c/json.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using Bytes = std::vector<std::uint8_t>;
constexpr std::size_t kAvatarCacheLimit = 24 * 1024 * 1024;
constexpr std::size_t kAvatarFileLimit = 64 * 1024;
constexpr std::size_t kMediaCacheLimit = 32 * 1024 * 1024;
constexpr std::size_t kMediaFileLimit = 4 * 1024 * 1024;
std::mutex avatarCacheMutex;
std::atomic_uint avatarCacheWrites{0};
std::atomic_uint mediaCacheWrites{0};

struct JpegError
{
    jpeg_error_mgr base;
    jmp_buf jump;
};

SSL_CTX *sharedTlsContext()
{
    static SSL_CTX *context = [] {
        SSL_CTX *value = SSL_CTX_new(TLS_client_method());
        if (!value) return static_cast<SSL_CTX *>(nullptr);
        SSL_CTX_set_verify(value, SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_default_verify_paths(value);
        SSL_CTX_set_session_cache_mode(value, SSL_SESS_CACHE_CLIENT);
        SSL_CTX_set_options(value, SSL_OP_NO_COMPRESSION);
        return value;
    }();
    return context;
}

std::filesystem::path avatarCachePath(const std::string &key)
{
    const char *home = std::getenv("HOME");
    if (!home || !*home) return {};
    return std::filesystem::path(home) / ".cache" / "qq-login-api"
        / "image-cache" / (key + ".png");
}

Bytes readAvatarCache(const std::string &key)
{
    const auto path = avatarCachePath(key);
    if (path.empty()) return {};
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > kAvatarFileLimit) return {};
    const auto modified = std::filesystem::last_write_time(path, error);
    if (error || std::filesystem::file_time_type::clock::now() - modified
                     > std::chrono::hours(24 * 7)) {
        return {};
    }
    std::ifstream stream(path, std::ios::binary);
    Bytes bytes(static_cast<std::size_t>(size));
    if (!stream.read(reinterpret_cast<char *>(bytes.data()), size)) return {};
    if (bytes.size() < 8 || bytes[0] != 0x89 || bytes[1] != 'P'
        || bytes[2] != 'N' || bytes[3] != 'G') return {};
    return bytes;
}

void pruneImageCache(const std::filesystem::path &directory,
                     std::size_t limit)
{
    std::vector<std::filesystem::directory_entry> entries;
    std::uintmax_t total = 0;
    std::error_code error;
    for (const auto &entry :
         std::filesystem::directory_iterator(directory, error)) {
        if (error || !entry.is_regular_file()) continue;
        const auto size = entry.file_size(error);
        if (!error) {
            total += size;
            entries.push_back(entry);
        }
    }
    if (total <= limit) return;
    std::sort(entries.begin(), entries.end(), [](const auto &left,
                                                 const auto &right) {
        return left.last_write_time() < right.last_write_time();
    });
    for (const auto &entry : entries) {
        if (total <= limit) break;
        const auto size = entry.file_size(error);
        if (!error && std::filesystem::remove(entry.path(), error)) {
            total -= std::min<std::uintmax_t>(total, size);
        }
    }
}

void writeAvatarCache(const std::string &key, const Bytes &bytes)
{
    if (bytes.size() <= 8 || bytes.size() > kAvatarFileLimit) return;
    const auto path = avatarCachePath(key);
    if (path.empty()) return;
    std::lock_guard lock(avatarCacheMutex);
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) return;
    const auto temporary = path.string() + ".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream.write(reinterpret_cast<const char *>(bytes.data()),
                          static_cast<std::streamsize>(bytes.size()))) {
            return;
        }
    }
    std::filesystem::rename(temporary, path, error);
    if (error) {
        std::filesystem::remove(temporary, error);
        return;
    }
    if (++avatarCacheWrites % 32 == 0) {
        pruneImageCache(path.parent_path(), kAvatarCacheLimit);
    }
}

std::uint64_t stableHash(std::string_view value)
{
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char byte : value) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::filesystem::path mediaCachePath(const std::string &key)
{
    const char *home = std::getenv("HOME");
    if (!home || !*home) return {};
    char suffix[17]{};
    std::snprintf(suffix, sizeof(suffix), "%016llx",
                  static_cast<unsigned long long>(stableHash(key)));
    return std::filesystem::path(home) / ".cache" / "qq-login-api"
        / "image-cache" / "media-v2" / (std::string(suffix) + ".png");
}

std::string stableMediaCacheKey(const std::string &path)
{
    const std::size_t query = path.find('?');
    if (query == std::string::npos) return path;
    std::string result = path.substr(0, query);
    std::string_view values(path.data() + query + 1,
                            path.size() - query - 1);
    while (!values.empty()) {
        const std::size_t separator = values.find('&');
        const std::string_view parameter = values.substr(0, separator);
        const std::size_t equals = parameter.find('=');
        const std::string_view name = parameter.substr(0, equals);
        if (!parameter.empty() && name != "rkey" && name != "spec"
            && name != "term") {
            result += result.find('?') == std::string::npos ? "?" : "&";
            result += parameter;
        }
        if (separator == std::string_view::npos) break;
        values.remove_prefix(separator + 1);
    }
    return result;
}

Bytes readMediaCache(const std::string &key)
{
    const auto path = mediaCachePath(key);
    if (path.empty()) return {};
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > kMediaFileLimit) return {};
    std::ifstream stream(path, std::ios::binary);
    Bytes bytes(static_cast<std::size_t>(size));
    if (!stream.read(reinterpret_cast<char *>(bytes.data()), size)) return {};
    return bytes;
}

void writeMediaCache(const std::string &key, const Bytes &bytes)
{
    if (bytes.size() <= 8 || bytes.size() > kMediaFileLimit) return;
    const auto path = mediaCachePath(key);
    if (path.empty()) return;
    std::lock_guard lock(avatarCacheMutex);
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) return;
    const auto temporary = path.string() + ".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream.write(reinterpret_cast<const char *>(bytes.data()),
                          static_cast<std::streamsize>(bytes.size()))) {
            return;
        }
    }
    std::filesystem::rename(temporary, path, error);
    if (error) {
        std::filesystem::remove(temporary, error);
        return;
    }
    if (++mediaCacheWrites % 16 == 0) {
        pruneImageCache(path.parent_path(), kMediaCacheLimit);
    }
}

void onJpegError(j_common_ptr context)
{
    auto *error = reinterpret_cast<JpegError *>(context->err);
    longjmp(error->jump, 1);
}

Bytes decodeChunked(const Bytes &body)
{
    Bytes result;
    std::size_t offset = 0;
    while (offset < body.size()) {
        const std::size_t lineEnd = [&] {
            for (std::size_t i = offset; i + 1 < body.size(); ++i) {
                if (body[i] == '\r' && body[i + 1] == '\n') return i;
            }
            return body.size();
        }();
        if (lineEnd == body.size()) break;
        std::string lengthText(body.begin() + offset, body.begin() + lineEnd);
        const std::size_t extension = lengthText.find(';');
        if (extension != std::string::npos) lengthText.resize(extension);
        const std::size_t length =
            static_cast<std::size_t>(std::strtoull(lengthText.c_str(), nullptr, 16));
        offset = lineEnd + 2;
        if (length == 0) break;
        if (length > body.size() - offset) break;
        result.insert(result.end(), body.begin() + offset,
                      body.begin() + offset + length);
        offset += length;
        if (offset + 1 < body.size() && body[offset] == '\r'
            && body[offset + 1] == '\n') {
            offset += 2;
        }
    }
    return result;
}

std::string takeInternalCookie(std::string &url)
{
    constexpr std::string_view marker = "#qqcookie=";
    const std::size_t position = url.find(marker);
    if (position == std::string::npos) return {};
    std::string encoded = url.substr(position + marker.size());
    url.resize(position);
    if (encoded.size() % 2 != 0) return {};
    std::string cookie;
    cookie.reserve(encoded.size() / 2);
    const auto digit = [](char character) -> int {
        if (character >= '0' && character <= '9') return character - '0';
        if (character >= 'a' && character <= 'f') return character - 'a' + 10;
        if (character >= 'A' && character <= 'F') return character - 'A' + 10;
        return -1;
    };
    for (std::size_t offset = 0; offset < encoded.size(); offset += 2) {
        const int high = digit(encoded[offset]);
        const int low = digit(encoded[offset + 1]);
        if (high < 0 || low < 0) return {};
        cookie.push_back(static_cast<char>((high << 4) | low));
    }
    return cookie;
}

Bytes httpsGet(const std::string &host, const std::string &path,
              std::size_t maxResponse = 2 * 1024 * 1024,
              int redirectDepth = 0, const std::string &cookie = {})
{
    qq::TcpSocket socket;
    if (!socket.connect(host, 443, 8000)) return {};
    SSL_CTX *context = sharedTlsContext();
    if (!context) return {};
    SSL *connection = SSL_new(context);
    if (!connection) {
        return {};
    }
    SSL_set_mode(connection, SSL_MODE_AUTO_RETRY);
    SSL_set_tlsext_host_name(connection, host.c_str());
    SSL_set1_host(connection, host.c_str());
    SSL_set_fd(connection, socket.nativeHandle());
    if (SSL_connect(connection) != 1) {
        SSL_free(connection);
        return {};
    }

    const std::string cookieHeader = cookie.empty()
        ? std::string{} : "Cookie: " + cookie + "\r\n";
    const std::string request =
        "GET " + path + " HTTP/1.1\r\n"
        "Host: " + host + "\r\n"
        "User-Agent: Mozilla/4.0 (compatible; MSIE 6.0; Windows NT 5.1)\r\n"
        "Accept: */*\r\n"
        "Accept-Encoding: identity\r\n"
        + cookieHeader +
        "Referer: https://im.qq.com/\r\n"
        "Connection: close\r\n\r\n";
    std::size_t sent = 0;
    while (sent < request.size()) {
        const int count = SSL_write(connection, request.data() + sent,
                                    static_cast<int>(request.size() - sent));
        if (count <= 0) {
            SSL_free(connection);
            return {};
        }
        sent += static_cast<std::size_t>(count);
    }

    Bytes response;
    std::array<char, 8192> buffer{};
    bool headerParsed = false;
    std::size_t expectedBody = 0;
    std::size_t bodyStart = 0;
    for (;;) {
        const int count = SSL_read(connection, buffer.data(), buffer.size());
        if (count <= 0) break;
        response.insert(response.end(), buffer.begin(), buffer.begin() + count);
        if (!headerParsed) {
            constexpr std::string_view marker = "\r\n\r\n";
            const auto end = std::search(response.begin(), response.end(),
                                          marker.begin(), marker.end());
            if (end != response.end()) {
                headerParsed = true;
                bodyStart =
                    static_cast<std::size_t>(end - response.begin())
                    + marker.size();
                std::string headers(response.begin(), end);
                std::transform(headers.begin(), headers.end(), headers.begin(),
                               [](unsigned char character) {
                                   return static_cast<char>(
                                       std::tolower(character));
                               });
                if (headers.find("transfer-encoding:") == std::string::npos
                    || headers.find("chunked") == std::string::npos) {
                    constexpr std::string_view key = "content-length:";
                    const std::size_t keyOffset = headers.find(key);
                    if (keyOffset != std::string::npos) {
                        const std::size_t valueStart = keyOffset + key.size();
                        const std::size_t valueEnd =
                            headers.find('\r', valueStart);
                        expectedBody = static_cast<std::size_t>(
                            std::strtoull(
                                headers.c_str() + valueStart, nullptr, 10));
                        (void)valueEnd;
                    }
                }
            }
        }
        if (expectedBody != 0 && response.size() >= bodyStart + expectedBody) {
            break;
        }
        if (response.size() > maxResponse) break;
    }
    SSL_set_quiet_shutdown(connection, 1);
    SSL_shutdown(connection);
    SSL_free(connection);
    if (response.size() > maxResponse) return {};

    const std::string marker = "\r\n\r\n";
    const auto headerEnd = std::search(response.begin(), response.end(),
                                       marker.begin(), marker.end());
    if (headerEnd == response.end()) return {};
    const std::size_t bodyOffset =
        static_cast<std::size_t>(headerEnd - response.begin()) + marker.size();
    const std::string originalHeaders(response.begin(), headerEnd);
    std::string headers = originalHeaders;
    std::transform(headers.begin(), headers.end(), headers.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    if (headers.find(" 200 ") == std::string::npos) {
        if (std::getenv("QQ_MEDIA_DEBUG")) {
            const auto status = headers.find(' ');
            std::fprintf(stderr, "media download http_status=%d redirect_depth=%d\n",
                         status == std::string::npos ? 0
                             : std::atoi(headers.c_str() + status + 1),
                         redirectDepth);
            if (response.size() > bodyOffset && response.size() - bodyOffset <= 4096) {
                const std::string body(response.begin() + bodyOffset, response.end());
                json_object *error = json_tokener_parse(body.c_str());
                json_object *code = nullptr;
                if (error && json_object_is_type(error, json_type_object)
                    && json_object_object_get_ex(error, "retcode", &code)
                    && json_object_is_type(code, json_type_int)) {
                    std::fprintf(stderr, "media download retcode=%lld\n",
                                 static_cast<long long>(json_object_get_int64(code)));
                }
                json_object *message = nullptr;
                if (error && json_object_is_type(error, json_type_object)
                    && json_object_object_get_ex(error, "retmsg", &message)
                    && json_object_is_type(message, json_type_string)) {
                    const std::string text = json_object_get_string(message);
                    if (text.size() <= 96
                        && std::all_of(text.begin(), text.end(), [](unsigned char c) {
                            return std::isalnum(c) || c == ' ' || c == '-' || c == '_';
                        })) {
                        std::fprintf(stderr, "media download retmsg=%s\n", text.c_str());
                    }
                }
                if (error) json_object_put(error);
            }
        }
        const bool redirect =
            headers.find(" 301 ") != std::string::npos
            || headers.find(" 302 ") != std::string::npos
            || headers.find(" 303 ") != std::string::npos
            || headers.find(" 307 ") != std::string::npos
            || headers.find(" 308 ") != std::string::npos;
        if (!redirect || redirectDepth >= 3) return {};
        const std::string location = qq::http::headerValue(originalHeaders, "location");
        if (location.rfind("https://", 0) == 0) {
            const std::string remainder = location.substr(8);
            const std::size_t slash = remainder.find('/');
            if (slash != std::string::npos) {
                return httpsGet(remainder.substr(0, slash),
                                remainder.substr(slash), maxResponse,
                                redirectDepth + 1, cookie);
            }
        } else if (location.starts_with('/')) {
            return httpsGet(host, location, maxResponse,
                            redirectDepth + 1, cookie);
        }
        return {};
    }
    Bytes body(response.begin() + bodyOffset, response.end());
    if (headers.find("transfer-encoding: chunked") != std::string::npos) {
        body = decodeChunked(body);
    }
    return body;
}

std::vector<std::uint8_t> decodeJpeg(const std::vector<std::uint8_t> &jpeg,
                                       unsigned side = 1024)
{
    jpeg_decompress_struct decoder{};
    JpegError error{};
    decoder.err = jpeg_std_error(&error.base);
    error.base.error_exit = onJpegError;
    if (setjmp(error.jump)) {
        jpeg_destroy_decompress(&decoder);
        throw std::runtime_error("avatar JPEG decode failed");
    }

    jpeg_create_decompress(&decoder);
    jpeg_mem_src(&decoder, jpeg.data(), static_cast<unsigned long>(jpeg.size()));
    jpeg_read_header(&decoder, TRUE);
    if (side > 1024) {
        // Downsample large photos in the JPEG decoder instead of expanding
        // every source pixel just to fit it into the in-app viewer.
        while (decoder.scale_denom < 8
               && std::max(decoder.image_width, decoder.image_height)
                    > side * decoder.scale_denom) decoder.scale_denom *= 2;
    }
    decoder.out_color_space = JCS_RGB;
    jpeg_calc_output_dimensions(&decoder);
    if (decoder.output_width == 0 || decoder.output_height == 0
        || decoder.output_width > side || decoder.output_height > side) {
        jpeg_destroy_decompress(&decoder);
        throw std::runtime_error("invalid JPEG dimensions");
    }
    jpeg_start_decompress(&decoder);
    const unsigned width = decoder.output_width;
    const unsigned height = decoder.output_height;

    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(width) * height * 3);
    while (decoder.output_scanline < height) {
        JSAMPROW row = rgb.data()
            + static_cast<std::size_t>(decoder.output_scanline) * width * 3;
        jpeg_read_scanlines(&decoder, &row, 1);
    }
    jpeg_finish_decompress(&decoder);
    const unsigned resultWidth = width;
    const unsigned resultHeight = height;
    jpeg_destroy_decompress(&decoder);

    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    image.width = resultWidth;
    image.height = resultHeight;
    image.format = PNG_FORMAT_RGB;
    png_alloc_size_t size = 0;
    if (!png_image_write_to_memory(&image, nullptr, &size, 0, rgb.data(), 0, nullptr)) {
        throw std::runtime_error("avatar PNG sizing failed");
    }
    std::vector<std::uint8_t> png(size);
    if (!png_image_write_to_memory(&image, png.data(), &size, 0,
                                   rgb.data(), 0, nullptr)) {
        throw std::runtime_error("avatar PNG encoding failed");
    }
    png.resize(size);
    return png;
}

Bytes encodeRgbaPng(int width, int height,
                    const std::vector<std::uint8_t> &rgba)
{
    if (width <= 0 || height <= 0
        || rgba.size() != static_cast<std::size_t>(width) * height * 4) {
        return {};
    }
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    image.width = static_cast<png_uint_32>(width);
    image.height = static_cast<png_uint_32>(height);
    image.format = PNG_FORMAT_RGBA;
    png_alloc_size_t size = 0;
    if (!png_image_write_to_memory(
            &image, nullptr, &size, 0, rgba.data(), 0, nullptr)) {
        return {};
    }
    Bytes png(size);
    if (!png_image_write_to_memory(
            &image, png.data(), &size, 0, rgba.data(), 0, nullptr)) {
        return {};
    }
    png.resize(size);
    return png;
}
} // namespace

namespace qq::avatar {

std::vector<std::uint8_t> fetchPng(std::uint64_t uin, int size)
{
    if (uin == 0 || size <= 0 || size > 640) return {};
    const std::string cacheKey =
        "user-" + std::to_string(uin) + "-" + std::to_string(size);
    if (auto cached = readAvatarCache(cacheKey); !cached.empty()) {
        return cached;
    }
    const std::string path =
        "/g?b=qq&nk=" + std::to_string(uin) + "&s=" + std::to_string(size);
    const std::vector<std::uint8_t> response =
        httpsGet("q1.qlogo.cn", path);
    if (response.empty()) return {};

    try {
        Bytes png;
        if (response.size() >= 3 && response[0] == 0xff
            && response[1] == 0xd8 && response[2] == 0xff) {
            png = decodeJpeg(response);
        }
        if (response.size() >= 8 && response[0] == 0x89
            && response[1] == 'P' && response[2] == 'N' && response[3] == 'G') {
            png = response;
        }
        if (!png.empty()) {
            writeAvatarCache(cacheKey, png);
            return png;
        }
    } catch (const std::exception &) {
    }
    return {};
}

std::vector<std::uint8_t> fetchGroupPng(std::uint64_t groupUin, int size)
{
    if (groupUin == 0 || size <= 0 || size > 640) return {};
    const std::string cacheKey =
        "group-" + std::to_string(groupUin) + "-" + std::to_string(size);
    if (auto cached = readAvatarCache(cacheKey); !cached.empty()) {
        return cached;
    }
    const std::string id = std::to_string(groupUin);
    const std::string path = "/gh/" + id + "/" + id + "/"
        + std::to_string(size);
    const std::vector<std::uint8_t> response =
        httpsGet("p.qlogo.cn", path);
    if (response.empty()) return {};

    try {
        Bytes png;
        if (response.size() >= 3 && response[0] == 0xff
            && response[1] == 0xd8 && response[2] == 0xff) {
            png = decodeJpeg(response);
        }
        if (response.size() >= 8 && response[0] == 0x89
            && response[1] == 'P' && response[2] == 'N'
            && response[3] == 'G') {
            png = response;
        }
        if (!png.empty()) {
            writeAvatarCache(cacheKey, png);
            return png;
        }
    } catch (const std::exception &) {
    }
    return {};
}

std::vector<std::uint8_t> fetchMediaPng(const std::string &url, bool preview)
{
    constexpr std::string_view prefix = "https://";
    if (url.rfind(prefix, 0) != 0) return {};
    std::string remaining = url.substr(prefix.size());
    const std::string cookie = takeInternalCookie(remaining);
    const std::string remainder = remaining;
    const std::size_t slash = remainder.find('/');
    if (slash == std::string::npos || slash == 0) return {};
    const std::string host = remainder.substr(0, slash);
    std::string path = remainder.substr(slash);
    auto original = path;
    const std::string stablePath = stableMediaCacheKey(path);
    const std::string cacheKey =
        std::string(preview ? "full:" : "thumb:") + stablePath;
    if (auto cached = readMediaCache(cacheKey); !cached.empty()) {
        return cached;
    }
    if (preview) {
        // The NT media parser supplies a spec for the small cover. Let the
        // CDN select the full-size image first, retaining the signed query.
        for (auto pos = original.find_first_of("?&"); pos != std::string::npos;
             pos = original.find('&', pos + 1)) {
            constexpr std::string_view thumbnailSpec = "spec=";
            if (original.compare(pos + 1, thumbnailSpec.size(), thumbnailSpec) != 0) continue;
            auto end = original.find('&', pos + 1);
            if (end == std::string::npos) end = original.size();
            if (original[pos] == '?' && end < original.size()) {
                original.erase(pos + 1, end - pos);
            } else {
                original.erase(pos, end - pos);
            }
            break;
        }
    }
    constexpr std::size_t previewLimit = 8 * 1024 * 1024;
    const auto decode = [&](Bytes response) -> Bytes {
        try {
            if (response.size() >= 3 && response[0] == 0xff
                && response[1] == 0xd8 && response[2] == 0xff) {
                auto png = decodeJpeg(response, 1600);
                writeMediaCache(cacheKey, png);
                return png;
            }
            if (response.size() >= 8 && response[0] == 0x89
                && response[1] == 'P' && response[2] == 'N'
                && response[3] == 'G') {
                png_image png{};
                png.version = PNG_IMAGE_VERSION;
                if (!png_image_begin_read_from_memory(&png, response.data(), response.size())) return {};
                const bool fits =
                    static_cast<std::uint64_t>(png.width) * png.height <= 4 * 1024 * 1024;
                png_image_free(&png);
                if (fits) {
                    writeMediaCache(cacheKey, response);
                    return response;
                }
            }
            // Preserve the container: the Qt decoder needs all frames, not a PNG of frame 0.
            if (response.size() >= 12 && std::memcmp(response.data(), "RIFF", 4) == 0
                && std::memcmp(response.data() + 8, "WEBP", 4) == 0) {
                writeMediaCache(cacheKey, response);
                return response;
            }
            if (response.size() >= 10
                && ((std::memcmp(response.data(), "GIF87a", 6) == 0)
                    || (std::memcmp(response.data(), "GIF89a", 6) == 0))) {
                const std::uint32_t width =
                    response[6] | (response[7] << 8);
                const std::uint32_t height =
                    response[8] | (response[9] << 8);
                if (width > 0 && height > 0
                    && static_cast<std::uint64_t>(width) * height
                        <= 16ULL * 1024 * 1024) {
                    writeMediaCache(cacheKey, response);
                    return response;
                }
            }
        } catch (const std::exception &) {
        }
        if (std::getenv("QQ_MEDIA_DEBUG")) {
            const char *format = response.empty() ? "empty"
                : response.size() >= 12 && std::memcmp(response.data(), "RIFF", 4) == 0
                    && std::memcmp(response.data() + 8, "WEBP", 4) == 0 ? "webp"
                : response.size() >= 8 && response[0] == 0x89
                    && response[1] == 'P' ? "png" : "other";
            std::fprintf(stderr, "media decode failed format=%s bytes=%zu preview=%d\n",
                         format, response.size(), preview ? 1 : 0);
        }
        return {};
    };
    if (original != path) {
        auto full = decode(httpsGet(host, original, previewLimit, 0, cookie));
        if (!full.empty()) return full;
    }
    return decode(httpsGet(
        host, path, preview ? previewLimit : 2 * 1024 * 1024, 0, cookie));
}

std::vector<std::uint8_t> fetchVideoThumbnailPng(const std::string &url)
{
    constexpr std::string_view prefix = "https://";
    if (url.rfind(prefix, 0) != 0) return {};
    std::string remaining = url.substr(prefix.size());
    const std::string cookie = takeInternalCookie(remaining);
    const std::string remainder = remaining;
    const std::string cleanUrl = std::string(prefix) + remainder;
    const std::size_t slash = remainder.find('/');
    if (slash == std::string::npos || slash == 0) return {};
    const std::string stablePath =
        stableMediaCacheKey(remainder.substr(slash));
    const std::string cacheKey = "video-cover:" + stablePath;
    if (auto cached = readMediaCache(cacheKey); !cached.empty()) {
        return cached;
    }

    static std::once_flag networkInit;
    std::call_once(networkInit, [] { avformat_network_init(); });
    AVFormatContext *format = nullptr;
    AVCodecContext *decoder = nullptr;
    AVPacket *packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    SwsContext *scaler = nullptr;
    AVDictionary *options = nullptr;
    const auto cleanup = [&] {
        if (scaler) sws_freeContext(scaler);
        if (frame) av_frame_free(&frame);
        if (packet) av_packet_free(&packet);
        if (decoder) avcodec_free_context(&decoder);
        if (format) avformat_close_input(&format);
        av_dict_free(&options);
    };
    if (!packet || !frame) {
        cleanup();
        return {};
    }
    av_dict_set(&options, "user_agent",
                "Mozilla/4.0 (compatible; MSIE 6.0; Windows NT 5.1)", 0);
    av_dict_set(&options, "referer", "https://im.qq.com/", 0);
    if (!cookie.empty()) {
        av_dict_set(&options, "cookies", cookie.c_str(), 0);
        const std::string headers = "Cookie: " + cookie + "\r\n";
        av_dict_set(&options, "headers", headers.c_str(), 0);
    }
    av_dict_set(&options, "rw_timeout", "15000000", 0);
    if (avformat_open_input(&format, cleanUrl.c_str(), nullptr, &options) < 0
        || avformat_find_stream_info(format, nullptr) < 0) {
        cleanup();
        return {};
    }
    const int videoStream = av_find_best_stream(
        format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (videoStream < 0) {
        cleanup();
        return {};
    }
    const AVCodecParameters *parameters =
        format->streams[videoStream]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(parameters->codec_id);
    if (!codec) {
        cleanup();
        return {};
    }
    decoder = avcodec_alloc_context3(codec);
    if (!decoder
        || avcodec_parameters_to_context(decoder, parameters) < 0
        || avcodec_open2(decoder, codec, nullptr) < 0) {
        cleanup();
        return {};
    }

    bool decoded = false;
    for (int packets = 0; packets < 2000 && !decoded; ++packets) {
        const int read = av_read_frame(format, packet);
        if (read < 0) break;
        if (packet->stream_index != videoStream) {
            av_packet_unref(packet);
            continue;
        }
        if (avcodec_send_packet(decoder, packet) >= 0
            && avcodec_receive_frame(decoder, frame) >= 0) {
            decoded = true;
        }
        av_packet_unref(packet);
    }
    if (!decoded || frame->width <= 0 || frame->height <= 0) {
        cleanup();
        return {};
    }
    const double scale = std::min({
        1.0, 300.0 / frame->width, 190.0 / frame->height});
    const int width = std::max(1, static_cast<int>(frame->width * scale));
    const int height = std::max(1, static_cast<int>(frame->height * scale));
    std::vector<std::uint8_t> rgba(
        static_cast<std::size_t>(width) * height * 4);
    std::uint8_t *destination[4]{};
    int destinationLines[4]{};
    av_image_fill_arrays(destination, destinationLines, rgba.data(),
                         AV_PIX_FMT_RGBA, width, height, 1);
    scaler = sws_getContext(
        frame->width, frame->height,
        static_cast<AVPixelFormat>(frame->format), width, height,
        AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!scaler
        || sws_scale(scaler, frame->data, frame->linesize, 0, frame->height,
                     destination, destinationLines) <= 0) {
        cleanup();
        return {};
    }
    Bytes png = encodeRgbaPng(width, height, rgba);
    if (!png.empty()) writeMediaCache(cacheKey, png);
    cleanup();
    return png;
}

std::vector<std::uint8_t> fetchMediaBytes(const std::string &url,
                                          std::size_t maxBytes)
{
    constexpr std::string_view prefix = "https://";
    if (url.rfind(prefix, 0) != 0 || maxBytes == 0) return {};
    std::string remaining = url.substr(prefix.size());
    const std::string cookie = takeInternalCookie(remaining);
    const std::size_t slash = remaining.find('/');
    if (slash == std::string::npos || slash == 0) return {};
    return httpsGet(remaining.substr(0, slash), remaining.substr(slash),
                    maxBytes, 0, cookie);
}

} // namespace qq::avatar
