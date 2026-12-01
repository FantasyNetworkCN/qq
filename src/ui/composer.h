#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qq::ui {

class Composer
{
public:
    static constexpr std::size_t maxBytes = 64 * 1024;
    using Range = std::pair<std::size_t, std::size_t>;
    enum class Edit { Separate, Typing, Backspace, Delete };

    const std::string &text() const { return state_.text; }
    std::size_t caret() const { return state_.caret; }
    Range selection() const { return std::minmax(state_.anchor, state_.caret); }
    bool hasSelection() const { return state_.anchor != state_.caret; }
    std::string_view selectedText() const;
    bool canUndo() const { return !undo_.empty(); }
    bool canRedo() const { return !redo_.empty(); }

    void reset(std::string_view text = {});
    void moveTo(std::size_t offset, bool extend = false);
    void select(Range range);
    void selectAll() { select({0, text().size()}); }
    Range wordAt(std::size_t offset) const;
    std::size_t previous(std::size_t offset, bool word = false) const;
    std::size_t next(std::size_t offset, bool word = false) const;
    bool replace(std::string_view text, Edit edit = Edit::Separate);
    bool erase(bool backward, bool word = false);
    bool undo();
    bool redo();
    void breakUndoGroup() { group_ = Edit::Separate; }

private:
    struct State
    {
        std::string text;
        std::size_t caret = 0;
        std::size_t anchor = 0;
    };
    struct Boundary
    {
        std::size_t offset;
        bool wordStart;
        bool wordEnd;
    };

    void updateBoundaries();
    std::size_t snapForward(std::size_t offset) const;
    void remember(Edit edit, bool forceNewGroup = false);
    bool restore(std::deque<State> &from, std::deque<State> &to);

    State state_;
    std::vector<Boundary> boundaries_{{0, false, false}};
    std::deque<State> undo_;
    std::deque<State> redo_;
    Edit group_ = Edit::Separate;
};

} // namespace qq::ui
