#pragma once

#include <cstdint>

namespace qq {

struct HistoryCursor
{
    // Inclusive ending sequence for a group, or the roam timestamp for a DM.
    std::uint64_t position = 0;
    std::uint32_t random = 0;

    bool operator==(const HistoryCursor &) const = default;
};

struct VoiceMessageKey
{
    std::uint64_t sender = 0;
    std::int64_t time = 0;
    std::uint64_t sequence = 0;
    std::uint64_t messageId = 0;
    std::uint64_t random = 0;
    std::uint64_t ntSequence = 0; // Conversation-wide C2C sequence, if supplied.
};

inline bool sameVoiceMessage(const VoiceMessageKey &left, const VoiceMessageKey &right)
{
    if (!left.sender || left.sender != right.sender) return false;
    if (left.messageId && left.messageId == right.messageId) return true;
    if (left.ntSequence && left.ntSequence == right.ntSequence) return true;
    if (!left.time || left.time != right.time) return false;
    if (left.random && right.random) return left.random == right.random;
    return left.sequence && left.sequence == right.sequence;
}

} // namespace qq
