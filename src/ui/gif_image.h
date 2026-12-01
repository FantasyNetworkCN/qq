#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace qq::ui {

struct GifFrame
{
    std::vector<std::uint32_t> pixels;
    int delayMs = 100;
};

struct GifImage
{
    int width = 0;
    int height = 0;
    std::vector<GifFrame> frames;
};

bool isGif(const std::vector<std::uint8_t> &bytes);
std::optional<GifImage> decodeGif(const std::vector<std::uint8_t> &bytes,
                                  int maximumWidth, int maximumHeight);

} // namespace qq::ui
