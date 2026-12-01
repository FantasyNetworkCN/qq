#include "ui/chat_history.h"

#include <iostream>
#include <stdexcept>

using qq::HistoryCursor;
using qq::ui::ChatHistory;

namespace {
void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

void testHistoryState()
{
    using State = ChatHistory::State;
    using Trigger = ChatHistory::Trigger;
    ChatHistory history;
    require(!history.begin(Trigger::Automatic, {}), "group fetched before sync");
    require(history.begin(Trigger::Automatic, HistoryCursor{250, 0}) == HistoryCursor{250, 0},
            "initial group history request lost latest sequence");
    require(!history.begin(Trigger::Older, {}), "duplicate page while loading");
    history.finish({220, 0}, false, false);
    require(history.state == State::Ready && !history.begin(Trigger::Automatic, {}),
            "ordinary redraw should not fetch more history");

    history.firstVisible = 0;
    history.scroll = 22;
    require(history.scrollUp(30) && history.end(30) == 8,
            "top of history did not request a page or discarded visible messages");
    require(history.begin(Trigger::Older, {}) == HistoryCursor{220, 0},
            "scrolling did not continue from the previous page");
    history.finish({}, true, false);
    require(history.begin(Trigger::Older, {}) == HistoryCursor{220, 0},
            "retry after network failure changed the cursor");
    history.finish({}, false, false);
    require(history.state == State::Exhausted && !history.begin(Trigger::Older, {}),
            "exhausted history kept requesting pages");

    ChatHistory dm;
    require(dm.begin(Trigger::Automatic, HistoryCursor{}).has_value(),
            "DM history needs an initial request without a server cursor");
    dm.finish({144, 88}, false, false);
    require(dm.begin(Trigger::Older, {}) == HistoryCursor{144, 88},
            "DM history lost the random part of its cursor");
    dm.finish({144, 88}, false, false);
    require(dm.state == State::Exhausted, "unchanged cursor caused a paging loop");
}

void testScrollAnchor()
{
    ChatHistory history;
    history.scroll = 22; // The currently visible end is old index 8.
    history.inserted(30, 0);
    require(history.end(31) == 9, "prepending should preserve the visible bottom message");
    history.inserted(31, 31);
    require(history.end(32) == 9, "live arrivals should not move the scrolled viewport");
    history.firstVisible = 7;
    require(!history.scrollUp(32) && history.end(32) == 8,
            "after prepending, the view should scroll into older messages");
    history.scrollDown();
    require(history.end(32) == 9, "scrolling down did not return to the same anchor");
}
} // namespace

int main()
{
    try {
        testHistoryState();
        testScrollAnchor();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "chat history tests failed: " << error.what() << '\n';
        return 1;
    }
}
