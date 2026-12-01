#include "qqqrcode.h"

#include <png.h>

#include <algorithm>
#include <stdexcept>

extern "C" {
struct QRcode
{
    int version;
    int width;
    unsigned char *data;
};

enum QRecLevel
{
    QR_ECLEVEL_L = 0,
    QR_ECLEVEL_M,
    QR_ECLEVEL_Q,
    QR_ECLEVEL_H,
};

enum QRencodeMode
{
    QR_MODE_NUM = 0,
    QR_MODE_AN,
    QR_MODE_8,
    QR_MODE_KANJI,
    QR_MODE_STRUCTURE,
    QR_MODE_ECI,
    QR_MODE_FNC1FIRST,
    QR_MODE_FNC1SECOND,
};

QRcode *QRcode_encodeString(const char *string, int version, QRecLevel level,
                            QRencodeMode hint, int casesensitive);
void QRcode_free(QRcode *qrcode);
}

namespace qq::qrcode {

std::vector<std::uint8_t> encodePng(const std::string &text, int scale)
{
    if (scale < 1) scale = 1;
    QRcode *code = QRcode_encodeString(text.c_str(), 0, QR_ECLEVEL_M, QR_MODE_8, 1);
    if (!code) throw std::runtime_error("QR code generation failed");

    constexpr int quietZone = 4;
    const int modules = code->width + quietZone * 2;
    const int side = modules * scale;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(side) * side * 3, 0xff);
    for (int y = 0; y < code->width; ++y) {
        for (int x = 0; x < code->width; ++x) {
            if ((code->data[static_cast<std::size_t>(y) * code->width + x] & 1) == 0) {
                continue;
            }
            const int startX = (x + quietZone) * scale;
            const int startY = (y + quietZone) * scale;
            for (int dy = 0; dy < scale; ++dy) {
                for (int dx = 0; dx < scale; ++dx) {
                    const std::size_t offset =
                        (static_cast<std::size_t>(startY + dy) * side + startX + dx) * 3;
                    pixels[offset] = 0;
                    pixels[offset + 1] = 0;
                    pixels[offset + 2] = 0;
                }
            }
        }
    }
    QRcode_free(code);

    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    image.width = static_cast<png_uint_32>(side);
    image.height = static_cast<png_uint_32>(side);
    image.format = PNG_FORMAT_RGB;
    png_alloc_size_t size = 0;
    if (!png_image_write_to_memory(&image, nullptr, &size, 0, pixels.data(), 0, nullptr)) {
        throw std::runtime_error("QR code PNG sizing failed");
    }
    std::vector<std::uint8_t> output(size);
    if (!png_image_write_to_memory(&image, output.data(), &size, 0,
                                   pixels.data(), 0, nullptr)) {
        throw std::runtime_error("QR code PNG encoding failed");
    }
    output.resize(size);
    return output;
}

} // namespace qq::qrcode
