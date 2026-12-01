#pragma once

#include <algorithm>
#include <cstdint>

namespace qq::ui {

struct PhotoClick
{
    std::uint64_t id = 0;
    std::uint32_t time = 0;
    int x = 0;
    int y = 0;

    bool press(std::uint64_t target, std::uint32_t now, int atX, int atY)
    {
        constexpr int slop = 8;
        const bool doubleClick = target != 0 && target == id
            && now - time <= 400
            && atX >= x - slop && atX <= x + slop
            && atY >= y - slop && atY <= y + slop;
        *this = doubleClick ? PhotoClick{} : PhotoClick{target, now, atX, atY};
        return doubleClick;
    }
};

struct PhotoSize
{
    int width;
    int height;
    bool operator==(const PhotoSize &) const = default;
};

inline PhotoSize fitPhoto(int width, int height, int maxWidth, int maxHeight)
{
    if (width <= 0 || height <= 0 || maxWidth <= 0 || maxHeight <= 0) return {0, 0};
    const auto scale = std::min({1.0, static_cast<double>(maxWidth) / width,
                                static_cast<double>(maxHeight) / height});
    return {std::max(1, static_cast<int>(width * scale)),
            std::max(1, static_cast<int>(height * scale))};
}

} // namespace qq::ui
