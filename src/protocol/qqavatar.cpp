#include "qqavatar.h"

#include "qqtcp.h"

#include <jpeglib.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <png.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using Bytes = std::vector<std::uint8_t>;

struct JpegError
{
    jpeg_error_mgr base;
    jmp_buf jump;
};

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

Bytes httpsGet(const std::string &host, const std::string &path,
              std::size_t maxResponse = 2 * 1024 * 1024)
{
    qq::TcpSocket socket;
    if (!socket.connect(host, 443, 8000)) return {};
    SSL_CTX *context = SSL_CTX_new(TLS_client_method());
    if (!context) return {};
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_default_verify_paths(context);
    SSL *connection = SSL_new(context);
    if (!connection) {
        SSL_CTX_free(context);
        return {};
    }
    SSL_set_tlsext_host_name(connection, host.c_str());
    SSL_set1_host(connection, host.c_str());
    SSL_set_fd(connection, socket.nativeHandle());
    if (SSL_connect(connection) != 1) {
        SSL_free(connection);
        SSL_CTX_free(context);
        return {};
    }

    const std::string request =
        "GET " + path + " HTTP/1.1\r\n"
        "Host: " + host + "\r\n"
        "User-Agent: QQ-Linux-Native/3.2.36\r\n"
        "Accept: image/jpeg,image/png\r\n"
        "Connection: close\r\n\r\n";
    std::size_t sent = 0;
    while (sent < request.size()) {
        const int count = SSL_write(connection, request.data() + sent,
                                    static_cast<int>(request.size() - sent));
        if (count <= 0) {
            SSL_free(connection);
            SSL_CTX_free(context);
            return {};
        }
        sent += static_cast<std::size_t>(count);
    }

    Bytes response;
    std::array<char, 8192> buffer{};
    for (;;) {
        const int count = SSL_read(connection, buffer.data(), buffer.size());
        if (count <= 0) break;
        response.insert(response.end(), buffer.begin(), buffer.begin() + count);
        if (response.size() > maxResponse) break;
    }
    SSL_shutdown(connection);
    SSL_free(connection);
    SSL_CTX_free(context);
    if (response.size() > maxResponse) return {};

    const std::string marker = "\r\n\r\n";
    const auto headerEnd = std::search(response.begin(), response.end(),
                                       marker.begin(), marker.end());
    if (headerEnd == response.end()) return {};
    const std::size_t bodyOffset =
        static_cast<std::size_t>(headerEnd - response.begin()) + marker.size();
    std::string headers(response.begin(), headerEnd);
    std::transform(headers.begin(), headers.end(), headers.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    if (headers.find(" 200 ") == std::string::npos) return {};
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
} // namespace

namespace qq::avatar {

std::vector<std::uint8_t> fetchPng(std::uint64_t uin, int size)
{
    if (uin == 0 || size <= 0 || size > 640) return {};
    const std::string path =
        "/g?b=qq&nk=" + std::to_string(uin) + "&s=" + std::to_string(size);
    const std::vector<std::uint8_t> response =
        httpsGet("q1.qlogo.cn", path);
    if (response.empty()) return {};

    try {
        if (response.size() >= 3 && response[0] == 0xff
            && response[1] == 0xd8 && response[2] == 0xff) {
            return decodeJpeg(response);
        }
        if (response.size() >= 8 && response[0] == 0x89
            && response[1] == 'P' && response[2] == 'N' && response[3] == 'G') {
            return response;
        }
    } catch (const std::exception &) {
    }
    return {};
}

std::vector<std::uint8_t> fetchGroupPng(std::uint64_t groupUin, int size)
{
    if (groupUin == 0 || size <= 0 || size > 640) return {};
    const std::string id = std::to_string(groupUin);
    const std::string path = "/gh/" + id + "/" + id + "/"
        + std::to_string(size);
    const std::vector<std::uint8_t> response =
        httpsGet("p.qlogo.cn", path);
    if (response.empty()) return {};

    try {
        if (response.size() >= 3 && response[0] == 0xff
            && response[1] == 0xd8 && response[2] == 0xff) {
            return decodeJpeg(response);
        }
        if (response.size() >= 8 && response[0] == 0x89
            && response[1] == 'P' && response[2] == 'N'
            && response[3] == 'G') {
            return response;
        }
    } catch (const std::exception &) {
    }
    return {};
}

std::vector<std::uint8_t> fetchMediaPng(const std::string &url, bool preview)
{
    constexpr std::string_view prefix = "https://";
    if (url.rfind(prefix, 0) != 0) return {};
    const std::string remainder = url.substr(prefix.size());
    const std::size_t slash = remainder.find('/');
    if (slash == std::string::npos || slash == 0) return {};
    const std::string host = remainder.substr(0, slash);
    std::string path = remainder.substr(slash);
    auto original = path;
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
    const auto decode = [](Bytes response) -> Bytes {
        try {
            if (response.size() >= 3 && response[0] == 0xff
                && response[1] == 0xd8 && response[2] == 0xff) {
                return decodeJpeg(response, 1600);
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
                if (fits) return response;
            }
        } catch (const std::exception &) {
        }
        return {};
    };
    if (original != path) {
        auto full = decode(httpsGet(host, original, previewLimit));
        if (!full.empty()) return full;
    }
    return decode(httpsGet(host, path, preview ? previewLimit : 2 * 1024 * 1024));
}

} // namespace qq::avatar
