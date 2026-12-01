#pragma once

#include "protocol/qqhistory.h"

#include <algorithm>
#include <cstddef>
#include <optional>

namespace qq::ui {

struct ChatHistory
{
    enum class State { Waiting, Loading, Ready, Exhausted, Failed, Limited };
    enum class Trigger { Automatic, Reselect, Older };

    State state = State::Waiting;
    std::optional<HistoryCursor> cursor;
    std::size_t scroll = 0; // Number of newest messages below the viewport.
    std::size_t firstVisible = 0;

    std::optional<HistoryCursor> begin(Trigger trigger,
                                       std::optional<HistoryCursor> initial)
    {
        if (state == State::Loading || state == State::Exhausted
            || state == State::Limited
            || (state == State::Ready && trigger != Trigger::Older)
            || (state == State::Failed && trigger == Trigger::Automatic)) return {};
        if (!cursor) cursor = initial;
        if (!cursor) return {};
        state = State::Loading;
        return cursor;
    }

    void finish(HistoryCursor next, bool failed, bool limited)
    {
        if (limited) {
            state = State::Limited;
        } else if (failed) {
            state = State::Failed; // Preserve the requested cursor for retry.
        } else if (next.position == 0 || next == cursor) {
            state = State::Exhausted;
        } else {
            cursor = next;
            state = State::Ready;
        }
    }

    std::size_t end(std::size_t size) const
    {
        return size == 0 ? 0 : size - std::min(scroll, size - 1);
    }

    bool scrollUp(std::size_t size)
    {
        if (firstVisible != 0 && scroll + 1 < size) ++scroll;
        return firstVisible <= 2;
    }

    void scrollDown()
    {
        if (scroll != 0) --scroll;
    }

    void inserted(std::size_t previousSize, std::size_t position)
    {
        // Prepending older messages keeps the same bottom anchor. Newly
        // arriving messages below it must not jump a scrolled view to now.
        if (scroll != 0 && position >= end(previousSize)) ++scroll;
    }
};

} // namespace qq::ui
