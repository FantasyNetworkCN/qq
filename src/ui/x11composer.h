#pragma once

#include "composer.h"

#include <chrono>

#include <X11/Xft/Xft.h>
#include <pango/pangoxft.h>

namespace qq::ui {

struct ComposerBox
{
    int x = 0, y = 0, width = 0, height = 0;
    bool contains(int px, int py) const;
};

class X11Composer
{
public:
    enum class KeyResult { Ignored, Redraw, Submit, Quit };

    void init(Display *display, Window window);
    void shutdown();
    long eventMask() const;
    bool focused() const { return focused_ && windowFocused_; }
    void setWindowFocused(bool focused);
    void setFocused(bool focused);
    const std::string &text() const { return editor_.text(); }
    void setText(std::string_view text = {});
    std::size_t cursorIndex() const { return editor_.caret(); }
    void replaceRange(std::size_t start, std::size_t end,
                      std::string_view text);

    int preferredHeight(int width);
    void draw(ComposerBox bounds, Drawable surface, XftDraw *draw, GC gc,
              XftColor text, XftColor muted, bool showCaret = true);
    bool buttonPress(const XButtonEvent &event);
    bool buttonRelease(const XButtonEvent &event);
    bool motion(const XMotionEvent &event);
    void pointerLeft();
    bool dragOutside() const;
    bool scrollDrag();
    std::string committedText(XKeyEvent &event);
    KeyResult keyPress(XKeyEvent &event);
    bool selectionEvent(const XEvent &event);
    void copyTextToClipboard(const std::string &text, Time time);

private:
    enum class Action { Undo, Redo, Cut, Copy, Paste, SelectAll };
    static constexpr int horizontalPadding = 20;
    static constexpr int verticalPadding = 11;
    static constexpr int maxHeight = 112;
    static constexpr int menuWidth = 210;
    static constexpr int menuRow = 32;
    static constexpr int menuPadding = 6;
    static constexpr int actionCount = 6;
    static constexpr int menuHeight = actionCount * menuRow + menuPadding * 2;
    static constexpr std::size_t maxPaste = Composer::maxBytes * 4;

    void syncInputFocus();
    void updateLayout();
    int viewportHeight() const { return bounds_.height - 2 * verticalPadding; }
    PangoRectangle caretPosition() const;
    void ensureCaretVisible();
    void scrollBy(int delta);
    std::size_t hit(int x, int y, bool trailing = true) const;
    std::size_t layoutIndex(int index, int trailing) const;
    void selectDrag(int x, int y);
    void moveHorizontal(int direction, bool extend, bool word);
    void moveVertical(int direction, bool extend);
    void openMenu(int x, int y);
    void closeMenu();
    bool actionEnabled(Action action) const;
    void perform(Action action, Time time);
    void updatePointer(bool overText);
    void publishPrimary(Time time);
    void requestPaste(Atom selection, Time time);
    bool handleSelectionNotify(const XSelectionEvent &event);
    bool readPasteProperty(bool incremental);
    void handleSelectionRequest(const XSelectionRequestEvent &event);
    bool finishPaste();

    Display *display_ = nullptr;
    Window window_ = None;
    XIM inputMethod_ = nullptr;
    XIC inputContext_ = nullptr;
    PangoLayout *layout_ = nullptr;
    PangoLayout *menuLayout_ = nullptr;
    Cursor textCursor_ = None;
    Composer editor_;
    ComposerBox bounds_;
    std::string layoutText_;
    bool focused_ = false;
    bool windowFocused_ = false;
    bool inputFocused_ = false;
    bool pointerOverText_ = false;
    int scroll_ = 0;
    int desiredX_ = -1;
    bool revealCaret_ = true;

    bool dragging_ = false;
    int dragX_ = 0, dragY_ = 0;
    Time lastClick_ = 0;
    int lastClickX_ = 0, lastClickY_ = 0, clickCount_ = 0;
    Composer::Range dragWord_{0, 0};

    bool menuOpen_ = false;
    ComposerBox menu_;
    int menuSelected_ = -1;

    Atom clipboard_ = None, utf8_ = None, targets_ = None, property_ = None;
    Atom incr_ = None, textTarget_ = None;
    std::string clipboardText_;
    std::string primaryText_;
    struct Paste
    {
        Atom selection = None, target = None;
        Time time = CurrentTime;
        std::chrono::steady_clock::time_point deadline;
        bool incremental = false;
        bool discard = false;
        std::string data;
    } paste_;
};

} // namespace qq::ui
