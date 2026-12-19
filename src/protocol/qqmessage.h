#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace qq {

enum class MediaKind { NoMedia, Image, Sticker, Video, File, Voice };

inline constexpr std::string_view facePlaceholder = "[表情]";

// Byte offset of facePlaceholder in the UTF-8 display text.
struct FaceSpan
{
    std::size_t offset;
    std::uint32_t id;
    bool operator==(const FaceSpan &) const = default;
};

// Send and sync may use different sequence spaces, especially in C2C chats.
struct ImageReceipt
{
    std::uint64_t sequence = 0;
    std::uint64_t alternate = 0;

    bool matches(std::uint64_t seq, std::uint64_t clientSeq) const
    {
        return (seq && (seq == sequence || seq == alternate))
            || (clientSeq && (clientSeq == sequence || clientSeq == alternate));
    }
};

struct ReplyQuote
{
    std::uint64_t sequence = 0;
    std::uint64_t sender = 0;
    std::uint64_t messageId = 0;
    std::string senderUid;
    std::string text;
    bool operator==(const ReplyQuote &) const = default;
};

struct MentionTarget
{
    std::uint64_t uin = 0;
    std::string uid;
    std::string name;
};

} // namespace qq
