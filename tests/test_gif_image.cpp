#include "ui/gif_image.h"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

const std::vector<std::uint8_t> gif{
    0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x04, 0x00, 0x03, 0x00, 0xf0, 0x00,
    0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x21, 0xff, 0x0b, 0x4e, 0x45,
    0x54, 0x53, 0x43, 0x41, 0x50, 0x45, 0x32, 0x2e, 0x30, 0x03, 0x01, 0x00,
    0x00, 0x00, 0x21, 0xf9, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2c, 0x00,
    0x00, 0x00, 0x00, 0x04, 0x00, 0x03, 0x00, 0x00, 0x02, 0x03, 0x84, 0x8f,
    0x56, 0x00, 0x21, 0xf9, 0x04, 0x00, 0x14, 0x00, 0x00, 0x00, 0x2c, 0x00,
    0x00, 0x00, 0x00, 0x04, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0xff, 0x00,
    0x00, 0x00, 0x02, 0x03, 0x84, 0x8f, 0x56, 0x00, 0x3b,
};

void testAnimatedGif()
{
    require(qq::ui::isGif(gif), "GIF signature was not recognized");
    const auto image = qq::ui::decodeGif(gif, 8, 8);
    require(image.has_value(), "animated GIF did not decode");
    require(image->width == 4 && image->height == 3,
            "scaled GIF dimensions are wrong");
    require(image->frames.size() == 2, "GIF frame count is wrong");
    require(image->frames[0].pixels.size() == 12
                && image->frames[1].pixels.size() == 12,
            "GIF frame pixel count is wrong");
    require(image->frames[0].pixels.front() == 0xffff0000U,
            "first GIF frame color is wrong");
    require(image->frames[1].pixels.front() == 0xff0000ffU,
            "second GIF frame color is wrong");
    require(image->frames[1].delayMs == 200,
            "GIF frame delay is wrong");
}

void testScaledGif()
{
    const auto image = qq::ui::decodeGif(gif, 2, 2);
    require(image.has_value() && image->width == 2 && image->height == 1,
            "GIF did not fit inside the requested bounds");
}
} // namespace

int main()
{
    try {
        testAnimatedGif();
        testScaledGif();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "gif image tests failed: " << error.what() << '\n';
        return 1;
    }
}
