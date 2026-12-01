#include "composer.h"

#include <pango/pango.h>

#include <algorithm>

namespace qq::ui {
namespace {
constexpr std::size_t historyLimit = 64;

std::vector<PangoLogAttr> textAttributes(std::string_view text)
{
    std::vector<PangoLogAttr> attributes(g_utf8_strlen(text.data(), text.size()) + 1);
    pango_get_log_attrs(text.data(), static_cast<int>(text.size()), -1,
                        pango_language_get_default(), attributes.data(),
                        static_cast<int>(attributes.size()));
    return attributes;
}

std::string normalize(std::string_view input, std::size_t limit)
{
    std::string result;
    result.reserve(std::min(input.size(), limit));
    while (!input.empty()) {
        if (input.front() == '\0') {
            input.remove_prefix(1);
            continue;
        }
        const auto character = g_utf8_get_char_validated(input.data(), input.size());
        if (character == static_cast<gunichar>(-1)
            || character == static_cast<gunichar>(-2)) {
            input.remove_prefix(1);
            continue;
        }
        const auto length = static_cast<std::size_t>(g_utf8_next_char(input.data())
                                                     - input.data());
        if (character == '\r' || character == 0x85 || character == 0x2028
            || character == 0x2029) {
            result += '\n';
            input.remove_prefix(length);
            if (character == '\r' && input.starts_with('\n')) input.remove_prefix(1);
        } else {
            if (!g_unichar_iscntrl(character) || character == '\n'
                || character == '\t') result.append(input.substr(0, length));
            input.remove_prefix(length);
        }
        if (result.size() > limit) {
            // Include the first character beyond the limit when computing the
            // boundary so that a combining mark or joiner isn't cut in half.
            const auto attributes = textAttributes(result);
            std::size_t last = 0;
            const char *position = result.data();
            for (const auto &attribute : attributes) {
                const auto offset = static_cast<std::size_t>(position - result.data());
                if (offset > limit) break;
                if (attribute.is_cursor_position) last = offset;
                position = g_utf8_next_char(position);
            }
            result.resize(last);
            break;
        }
    }
    return result;
}
}

std::string_view Composer::selectedText() const
{
    const auto [start, end] = selection();
    return std::string_view(text()).substr(start, end - start);
}

void Composer::reset(std::string_view value)
{
    auto normalized = normalize(value, maxBytes);
    const auto end = normalized.size();
    state_ = {std::move(normalized), end, end};
    undo_.clear();
    redo_.clear();
    breakUndoGroup();
    updateBoundaries();
}

void Composer::updateBoundaries()
{
    boundaries_.clear();
    const auto attributes = textAttributes(text());
    const char *position = text().data();
    for (std::size_t i = 0; i < attributes.size(); ++i) {
        const auto &attribute = attributes[i];
        if (attribute.is_cursor_position) {
            boundaries_.push_back({static_cast<std::size_t>(position - text().data()),
                                   static_cast<bool>(attribute.is_word_start),
                                   static_cast<bool>(attribute.is_word_end)});
        }
        if (i + 1 < attributes.size()) position = g_utf8_next_char(position);
    }
}

std::size_t Composer::snapForward(std::size_t offset) const
{
    const auto it = std::lower_bound(boundaries_.begin(), boundaries_.end(), offset,
                                     [](const Boundary &b, std::size_t value) {
                                         return b.offset < value;
                                     });
    return it == boundaries_.end() ? text().size() : it->offset;
}

void Composer::moveTo(std::size_t offset, bool extend)
{
    state_.caret = snapForward(offset);
    if (!extend) state_.anchor = state_.caret;
    breakUndoGroup();
}

void Composer::select(Range range)
{
    state_.anchor = snapForward(range.first);
    state_.caret = snapForward(range.second);
    breakUndoGroup();
}

Composer::Range Composer::wordAt(std::size_t offset) const
{
    if (text().empty()) return {0, 0};
    if (offset >= text().size()) offset = previous(text().size());
    const auto end = std::upper_bound(boundaries_.begin(), boundaries_.end(), offset,
                                     [](std::size_t value, const Boundary &b) {
                                         return value < b.offset;
                                     });
    auto start = end - 1;
    // An unmatched boundary is whitespace or punctuation, not part of a word.
    while (!start->wordStart && !start->wordEnd && start != boundaries_.begin()) --start;
    if (start->wordStart) {
        for (auto it = end; it != boundaries_.end(); ++it) {
            if (it->wordEnd) return {start->offset, it->offset};
            if (it->wordStart) break;
        }
    }
    return {(end - 1)->offset, end->offset};
}

std::size_t Composer::previous(std::size_t offset, bool word) const
{
    auto it = std::lower_bound(boundaries_.begin(), boundaries_.end(), offset,
                               [](const Boundary &b, std::size_t value) {
                                   return b.offset < value;
                               });
    while (it != boundaries_.begin()) {
        --it;
        if (!word || it->wordStart) return it->offset;
    }
    return 0;
}

std::size_t Composer::next(std::size_t offset, bool word) const
{
    auto it = std::upper_bound(boundaries_.begin(), boundaries_.end(), offset,
                               [](std::size_t value, const Boundary &b) {
                                   return value < b.offset;
                               });
    for (; it != boundaries_.end(); ++it) {
        if (!word || it->wordEnd) return it->offset;
    }
    return text().size();
}

void Composer::remember(Edit edit, bool forceNewGroup)
{
    if (forceNewGroup || edit == Edit::Separate || edit != group_) {
        if (undo_.size() == historyLimit) undo_.pop_front();
        undo_.push_back(state_);
    }
    redo_.clear();
    group_ = edit;
}

bool Composer::replace(std::string_view input, Edit edit)
{
    const auto [start, end] = selection();
    auto insertion = normalize(input, maxBytes - (text().size() - (end - start)));
    if ((insertion.empty() && !input.empty()) || (start == end && insertion.empty())) {
        return false;
    }
    remember(edit, start != end);
    state_.text.replace(start, end - start, insertion);
    updateBoundaries();
    state_.caret = state_.anchor = snapForward(start + insertion.size());
    return true;
}

bool Composer::erase(bool backward, bool word)
{
    if (hasSelection()) return replace({});
    const auto end = backward ? previous(caret(), word) : next(caret(), word);
    if (end == caret()) return false;
    remember(word ? Edit::Separate : backward ? Edit::Backspace : Edit::Delete);
    state_.text.erase(std::min(caret(), end), std::max(caret(), end) - std::min(caret(), end));
    updateBoundaries();
    state_.caret = state_.anchor = snapForward(std::min(caret(), end));
    return true;
}

bool Composer::restore(std::deque<State> &from, std::deque<State> &to)
{
    if (from.empty()) return false;
    to.push_back(std::move(state_));
    state_ = std::move(from.back());
    from.pop_back();
    breakUndoGroup();
    updateBoundaries();
    return true;
}

bool Composer::undo() { return restore(undo_, redo_); }
bool Composer::redo() { return restore(redo_, undo_); }

} // namespace qq::ui
