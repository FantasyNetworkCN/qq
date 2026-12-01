#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace qq {

enum class MediaKind { NoMedia, Image, Sticker, Video };

inline constexpr std::string_view facePlaceholder = "[表情]";

// Byte offset of facePlaceholder in the UTF-8 display text.
struct FaceSpan
{
    std::size_t offset;
    std::uint32_t id;
    bool operator==(const FaceSpan &) const = default;
};

} // namespace qq
