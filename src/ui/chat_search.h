#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace qq::ui {

// Keep the hit by identity rather than index: incoming messages and history
// pages can move an existing hit in either direction.
struct ChatSearch {
    bool open = false;
    std::string query;
    std::uint64_t hit = 0;
    int position = 0;
    int count = 0;

    static bool matches(std::string_view text, std::string_view pattern)
    {
        auto fold = [](unsigned char ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : int(ch); };
        return !pattern.empty() && std::search(text.begin(), text.end(), pattern.begin(), pattern.end(),
            [&](char a, char b) { return fold(a) == fold(b); }) != text.end();
    }

    template <typename Messages>
    std::size_t find(const Messages &messages, int step = 0)
    {
        int current = 0;
        count = 0;
        for (auto i = messages.rbegin(); i != messages.rend(); ++i) {
            if (!i->recalled && matches(i->text, query)) {
                ++count;
                if (i->uiId == hit) current = count;
            }
        }
        position = !count ? 0 : !current ? 1 : 1 + (current - 1 + step + count) % count;
        hit = 0;
        if (position) {
            int n = 0;
            for (auto i = messages.rbegin(); i != messages.rend(); ++i) {
                if (!i->recalled && matches(i->text, query) && ++n == position) {
                    hit = i->uiId;
                    return static_cast<std::size_t>(i - messages.rbegin());
                }
            }
        }
        return 0;
    }
};

} // namespace qq::ui
