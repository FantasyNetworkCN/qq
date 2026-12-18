#include "x11composer.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>

#include <algorithm>
#include <array>
#include <cstdlib>

namespace qq::ui {
namespace {
constexpr auto units = PANGO_SCALE;
constexpr int selectionColor = 0x004a77;
constexpr int inactiveSelectionColor = 0x2b3948;
constexpr int menuSelectionColor = 0x394857;
constexpr int accentColor = 0xa8c7fa;
constexpr int menuSurfaceColor = 0x252a31;
constexpr int menuOutlineColor = 0x41474d;
constexpr auto pasteTimeout = std::chrono::seconds(3);
constexpr std::array menuLabels{
    "撤销          Ctrl+Z", "重做          Ctrl+Y", "剪切          Ctrl+X",
    "复制          Ctrl+C", "粘贴          Ctrl+V", "全选          Ctrl+A",
};

void fill(Display *display, Drawable surface, GC gc, unsigned long color,
          int x, int y, int width, int height)
{
    if (width <= 0 || height <= 0) return;
    XSetForeground(display, gc, color);
    XFillRectangle(display, surface, gc, x, y, width, height);
}

void fillRounded(Display *display, Drawable surface, GC gc, unsigned long color,
                 int x, int y, int width, int height, int radius)
{
    radius = std::clamp(radius, 0, std::min(width, height) / 2);
    fill(display, surface, gc, color, x + radius, y, width - radius * 2, height);
    fill(display, surface, gc, color, x, y + radius, width, height - radius * 2);
    if (radius <= 0) return;
    XSetForeground(display, gc, color);
    XFillArc(display, surface, gc, x, y,
             radius * 2, radius * 2, 90 * 64, 90 * 64);
    XFillArc(display, surface, gc, x + width - radius * 2, y,
             radius * 2, radius * 2, 0, 90 * 64);
    XFillArc(display, surface, gc, x + width - radius * 2, y + height - radius * 2,
             radius * 2, radius * 2, 270 * 64, 90 * 64);
    XFillArc(display, surface, gc, x, y + height - radius * 2,
             radius * 2, radius * 2, 180 * 64, 90 * 64);
}

std::string fromLatin1(std::string_view text)
{
    gsize size = 0;
    char *utf8 = g_convert(text.data(), text.size(), "UTF-8", "ISO-8859-1",
                           nullptr, &size, nullptr);
    std::string result = utf8 ? std::string(utf8, size) : std::string{};
    g_free(utf8);
    return result;
}

struct KeyInput
{
    KeySym symbol = NoSymbol;
    std::string text;
    bool commit = false;
};

KeyInput lookup(XIC context, XKeyEvent &event)
{
    KeyInput result;
    char buffer[128];
    if (!context) {
        const int size = XLookupString(&event, buffer, sizeof(buffer), &result.symbol,
                                       nullptr);
        if (size > 0) result.text = fromLatin1({buffer, static_cast<std::size_t>(size)});
        return result;
    }

    Status status = XLookupNone;
    int size = Xutf8LookupString(context, &event, buffer, sizeof(buffer),
                                 &result.symbol, &status);
    if (status == XBufferOverflow && size > 0
        && static_cast<std::size_t>(size) <= Composer::maxBytes * 4) {
        result.text.resize(size);
        size = Xutf8LookupString(context, &event, result.text.data(), size,
                                 &result.symbol, &status);
    } else if (size > 0 && (status == XLookupChars || status == XLookupBoth)) {
        result.text.assign(buffer, size);
    }
    if (status != XLookupKeySym && status != XLookupBoth) result.symbol = NoSymbol;
    if (size <= 0 || (status != XLookupChars && status != XLookupBoth)) {
        result.text.clear();
    } else {
        result.text.resize(size);
    }
    // Some XIM servers use a synthetic key event to deliver committed text.
    result.commit = status == XLookupChars || (event.keycode == 0 && !result.text.empty());
    return result;
}
} // namespace

bool ComposerBox::contains(int px, int py) const
{
    return px >= x && px < x + width && py >= y && py < y + height;
}

void X11Composer::init(Display *display, Window window)
{
    display_ = display;
    window_ = window;
    inputMethod_ = XOpenIM(display_, nullptr, nullptr, nullptr);
    if (!inputMethod_ && XSetLocaleModifiers("@im=none")) {
        // Local Compose works even if the configured input method is offline.
        inputMethod_ = XOpenIM(display_, nullptr, nullptr, nullptr);
        XSetLocaleModifiers("");
    }
    if (inputMethod_) {
        inputContext_ = XCreateIC(inputMethod_, XNInputStyle,
                                  XIMPreeditNothing | XIMStatusNothing,
                                  XNClientWindow, window_, XNFocusWindow, window_, nullptr);
    }

    auto *context = pango_font_map_create_context(
        pango_xft_get_font_map(display_, DefaultScreen(display_)));
    layout_ = pango_layout_new(context);
    menuLayout_ = pango_layout_new(context);
    g_object_unref(context);
    auto *font = pango_font_description_from_string("sans 11");
    pango_layout_set_font_description(layout_, font);
    pango_layout_set_font_description(menuLayout_, font);
    pango_font_description_free(font);
    pango_layout_set_wrap(layout_, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_spacing(layout_, units);
    textCursor_ = XCreateFontCursor(display_, XC_xterm);

    clipboard_ = XInternAtom(display_, "CLIPBOARD", False);
    utf8_ = XInternAtom(display_, "UTF8_STRING", False);
    targets_ = XInternAtom(display_, "TARGETS", False);
    property_ = XInternAtom(display_, "QQ_COMPOSER_SELECTION", False);
    incr_ = XInternAtom(display_, "INCR", False);
    textTarget_ = XInternAtom(display_, "TEXT", False);
}

void X11Composer::shutdown()
{
    if (inputContext_) XDestroyIC(inputContext_);
    if (inputMethod_) XCloseIM(inputMethod_);
    g_object_unref(menuLayout_);
    g_object_unref(layout_);
    pango_xft_shutdown_display(display_, DefaultScreen(display_));
    XFreeCursor(display_, textCursor_);
}

long X11Composer::eventMask() const
{
    unsigned long ximEvents = 0;
    if (inputContext_) XGetICValues(inputContext_, XNFilterEvents, &ximEvents, nullptr);
    return ximEvents | KeyPressMask | KeyReleaseMask | FocusChangeMask
        | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | LeaveWindowMask
        | PropertyChangeMask;
}

void X11Composer::syncInputFocus()
{
    const bool active = focused() && !menuOpen_;
    if (active == inputFocused_) return;
    inputFocused_ = active;
    if (inputContext_) {
        if (active) XSetICFocus(inputContext_);
        else XUnsetICFocus(inputContext_);
    }
}

void X11Composer::setWindowFocused(bool focused)
{
    windowFocused_ = focused;
    if (!focused) {
        dragging_ = false;
        editor_.breakUndoGroup();
        closeMenu();
    }
    syncInputFocus();
}

void X11Composer::setFocused(bool focused)
{
    focused_ = focused;
    if (!focused) {
        dragging_ = false;
        editor_.breakUndoGroup();
        closeMenu();
    } else {
        revealCaret_ = true;
    }
    syncInputFocus();
}

void X11Composer::setText(std::string_view text)
{
    if (inputContext_) XFree(Xutf8ResetIC(inputContext_));
    if (paste_.selection != None) paste_.discard = true;
    editor_.reset(text);
    desiredX_ = -1;
    scroll_ = 0;
    revealCaret_ = true;
}

void X11Composer::replaceRange(std::size_t start, std::size_t end,
                               std::string_view text)
{
    start = std::min(start, editor_.text().size());
    end = std::clamp(end, start, editor_.text().size());
    editor_.select({start, end});
    editor_.replace(text, Composer::Edit::Typing);
    desiredX_ = -1;
    revealCaret_ = true;
}

void X11Composer::updateLayout()
{
    if (layoutText_ == editor_.text()) return;
    layoutText_ = editor_.text();
    pango_layout_set_text(layout_, layoutText_.data(), static_cast<int>(layoutText_.size()));
}

int X11Composer::preferredHeight(int width)
{
    updateLayout();
    pango_layout_set_width(layout_, std::max(1, width - 2 * horizontalPadding) * units);
    int height = 0;
    pango_layout_get_pixel_size(layout_, nullptr, &height);
    return std::clamp(height + 2 * verticalPadding, 52, maxHeight);
}

PangoRectangle X11Composer::caretPosition() const
{
    PangoRectangle position{};
    pango_layout_get_cursor_pos(layout_, static_cast<int>(editor_.caret()), &position, nullptr);
    return position;
}

void X11Composer::scrollBy(int delta)
{
    int height = 0;
    pango_layout_get_pixel_size(layout_, nullptr, &height);
    scroll_ = std::clamp(scroll_ + delta, 0, std::max(0, height - viewportHeight()));
}

void X11Composer::ensureCaretVisible()
{
    const auto position = caretPosition();
    const int top = position.y / units;
    const int bottom = (position.y + position.height + units - 1) / units;
    if (top < scroll_) scrollBy(top - scroll_);
    else if (bottom > scroll_ + viewportHeight()) scrollBy(bottom - scroll_ - viewportHeight());
}

void X11Composer::draw(ComposerBox bounds, Drawable surface, XftDraw *draw, GC gc,
                       XftColor text, XftColor muted, bool showCaret)
{
    bounds_ = bounds;
    scrollBy(0);
    if (revealCaret_) ensureCaretVisible();
    revealCaret_ = false;

    const int x = bounds.x + horizontalPadding;
    int contentHeight = 0;
    pango_layout_get_pixel_size(layout_, nullptr, &contentHeight);
    const int y = bounds.y + verticalPadding - scroll_
        + std::max(0, (viewportHeight() - contentHeight) / 2);
    XRectangle clip{static_cast<short>(x - 1), static_cast<short>(bounds.y + verticalPadding),
                    static_cast<unsigned short>(bounds.width - 2 * horizontalPadding + 3),
                    static_cast<unsigned short>(viewportHeight())};
    XftDrawSetClipRectangles(draw, 0, 0, &clip, 1);
    XSetClipRectangles(display_, gc, 0, 0, &clip, 1, Unsorted);

    const auto [start, end] = editor_.selection();
    const auto selection = focused() ? selectionColor : inactiveSelectionColor;
    if (start != end) {
        auto *iter = pango_layout_get_iter(layout_);
        do {
            auto *line = pango_layout_iter_get_line_readonly(iter);
            const auto lineStart = static_cast<std::size_t>(line->start_index);
            const auto lineEnd = lineStart + line->length;
            if (end <= lineStart) break;
            if (start > lineEnd) continue;
            int top = 0, bottom = 0;
            pango_layout_iter_get_line_yrange(iter, &top, &bottom);
            const int sy = y + top / units;
            const int height = y + (bottom + units - 1) / units - sy;
            if (sy >= bounds.y + bounds.height) break;
            if (sy + height <= bounds.y) continue;

            int *ranges = nullptr, count = 0;
            if (std::max(start, lineStart) < std::min(end, lineEnd)) {
                pango_layout_line_get_x_ranges(line, static_cast<int>(std::max(start, lineStart)),
                                               static_cast<int>(std::min(end, lineEnd)),
                                               &ranges, &count);
                for (int i = 0; i < count; ++i) {
                    const int left = ranges[2 * i] / units;
                    const int right = (ranges[2 * i + 1] + units - 1) / units;
                    fill(display_, surface, gc, selection, x + left, sy, right - left, height);
                }
                g_free(ranges);
            }
            if (end > lineEnd && lineEnd < editor_.text().size()
                && editor_.text()[lineEnd] == '\n') {
                int edge = 0;
                pango_layout_line_index_to_x(line, static_cast<int>(lineEnd), FALSE, &edge);
                fill(display_, surface, gc, selection, x + edge / units, sy, 6, height);
            }
        } while (pango_layout_iter_next_line(iter));
        pango_layout_iter_free(iter);
    }

    if (editor_.text().empty()) {
        pango_layout_set_text(menuLayout_, "输入消息", -1);
        pango_xft_render_layout(draw, &muted, menuLayout_, x * units, y * units);
    } else {
        pango_xft_render_layout(draw, &text, layout_, x * units, y * units);
    }
    if (showCaret && focused() && !menuOpen_) {
        const auto caret = caretPosition();
        fill(display_, surface, gc, accentColor, x + caret.x / units, y + caret.y / units,
             2, std::max(1, caret.height / units));
    }
    XftDrawSetClip(draw, nullptr);
    XSetClipMask(display_, gc, None);

    if (!menuOpen_) return;
    fillRounded(display_, surface, gc, menuOutlineColor,
                menu_.x - 1, menu_.y - 1, menu_.width + 2, menu_.height + 2, 15);
    fillRounded(display_, surface, gc, menuSurfaceColor,
                menu_.x, menu_.y, menu_.width, menu_.height, 14);
    for (int i = 0; i < actionCount; ++i) {
        const bool enabled = actionEnabled(static_cast<Action>(i));
        const int rowY = menu_.y + menuPadding + i * menuRow;
        if (enabled && i == menuSelected_) {
            fillRounded(display_, surface, gc, menuSelectionColor,
                        menu_.x + 5, rowY, menu_.width - 10, menuRow - 2, 9);
        }
        pango_layout_set_text(menuLayout_, menuLabels[i], -1);
        pango_xft_render_layout(draw, enabled ? &text : &muted, menuLayout_,
                                 (menu_.x + 14) * units, (rowY + 7) * units);
    }
}

std::size_t X11Composer::layoutIndex(int index, int trailing) const
{
    if (index < 0) return 0;
    const auto &text = editor_.text();
    if (static_cast<std::size_t>(index) >= text.size()) return text.size();
    return g_utf8_offset_to_pointer(text.data() + index, trailing) - text.data();
}

std::size_t X11Composer::hit(int x, int y, bool useTrailing) const
{
    int height = 0, index = 0, trailing = 0;
    pango_layout_get_pixel_size(layout_, nullptr, &height);
    const int textY = bounds_.y + verticalPadding - scroll_
        + std::max(0, (viewportHeight() - height) / 2);
    pango_layout_xy_to_index(layout_, (x - bounds_.x - horizontalPadding) * units,
                             (y - textY) * units, &index, &trailing);
    return layoutIndex(index, useTrailing ? trailing : 0);
}

void X11Composer::updatePointer(bool overText)
{
    if (overText == pointerOverText_) return;
    pointerOverText_ = overText;
    if (overText) XDefineCursor(display_, window_, textCursor_);
    else XUndefineCursor(display_, window_);
}

void X11Composer::pointerLeft() { updatePointer(false); }

void X11Composer::openMenu(int x, int y)
{
    menu_ = {std::clamp(x, bounds_.x, bounds_.x + bounds_.width - menuWidth),
             std::min(y, bounds_.y) - menuHeight - 4, menuWidth, menuHeight};
    menuOpen_ = true;
    menuSelected_ = -1;
    updatePointer(false);
    syncInputFocus();
}

void X11Composer::closeMenu()
{
    if (!menuOpen_) return;
    menuOpen_ = false;
    syncInputFocus();
}

bool X11Composer::actionEnabled(Action action) const
{
    switch (action) {
    case Action::Undo: return editor_.canUndo();
    case Action::Redo: return editor_.canRedo();
    case Action::Copy:
    case Action::Cut: return editor_.hasSelection();
    case Action::Paste: return true;
    case Action::SelectAll: return !editor_.text().empty();
    }
    return false;
}

void X11Composer::perform(Action action, Time time)
{
    if (!actionEnabled(action)) return;
    switch (action) {
    case Action::Undo: editor_.undo(); break;
    case Action::Redo: editor_.redo(); break;
    case Action::Copy:
    case Action::Cut:
        clipboardText_ = editor_.selectedText();
        XSetSelectionOwner(display_, clipboard_, window_, time);
        if (action == Action::Cut) editor_.erase(true);
        break;
    case Action::Paste: requestPaste(clipboard_, time); break;
    case Action::SelectAll: editor_.selectAll(); break;
    }
    if (action != Action::Copy) desiredX_ = -1;
    revealCaret_ = true;
    publishPrimary(time);
}

void X11Composer::copyTextToClipboard(const std::string &text, Time time)
{
    if (text.empty()) return;
    clipboardText_ = text;
    XSetSelectionOwner(display_, clipboard_, window_, time);
}

bool X11Composer::buttonPress(const XButtonEvent &event)
{
    const auto [x, y] = std::pair{event.x, event.y};
    if (menuOpen_) {
        const int row = (y - menu_.y - menuPadding) / menuRow;
        const bool activate = event.button == Button1 && menu_.contains(x, y)
            && y >= menu_.y + menuPadding && row < actionCount;
        closeMenu();
        if (activate) perform(static_cast<Action>(row), event.time);
        return true;
    }
    if (!bounds_.contains(x, y)) return false;
    if (event.button == Button4 || event.button == Button5) {
        scrollBy(event.button == Button4 ? -48 : 48);
        revealCaret_ = false;
        return true;
    }
    setFocused(true);
    updatePointer(true);
    const auto position = hit(x, y);
    desiredX_ = -1;
    if (event.button == Button3) {
        const auto [start, end] = editor_.selection();
        if (start == end || position < start || position > end) editor_.moveTo(position);
        openMenu(x, y);
        return true;
    }
    if (event.button == Button2) {
        editor_.moveTo(position);
        requestPaste(XA_PRIMARY, event.time);
        return true;
    }
    if (event.button != Button1) return false;

    const bool extend = (event.state & ShiftMask) != 0;
    if (!extend && lastClick_ != 0 && event.time - lastClick_ <= 400
        && std::abs(x - lastClickX_) <= 5 && std::abs(y - lastClickY_) <= 5) {
        clickCount_ = clickCount_ < 3 ? clickCount_ + 1 : 1;
    } else {
        clickCount_ = 1;
    }
    lastClick_ = extend ? 0 : event.time;
    lastClickX_ = x;
    lastClickY_ = y;
    if (clickCount_ == 2) {
        dragWord_ = editor_.wordAt(hit(x, y, false));
        editor_.select(dragWord_);
    } else if (clickCount_ == 3) {
        const auto &text = editor_.text();
        const auto previousLine = position ? text.rfind('\n', position - 1) : std::string::npos;
        const auto nextLine = text.find('\n', position);
        dragWord_ = {previousLine == std::string::npos ? 0 : previousLine + 1,
                     nextLine == std::string::npos ? text.size() : nextLine + 1};
        editor_.select(dragWord_);
    } else {
        editor_.moveTo(position, extend);
    }
    dragging_ = true;
    dragX_ = x;
    dragY_ = y;
    return true;
}

void X11Composer::selectDrag(int x, int y)
{
    const auto position = hit(x, std::clamp(y, bounds_.y, bounds_.y + bounds_.height - 1));
    if (clickCount_ >= 2) {
        const auto [start, end] = dragWord_;
        if (position < start) editor_.select({end, position});
        else if (position > end) editor_.select({start, position});
        else editor_.select(dragWord_);
    } else {
        editor_.moveTo(position, true);
    }
    revealCaret_ = false;
}

bool X11Composer::buttonRelease(const XButtonEvent &event)
{
    if (event.button != Button1 || !dragging_) return false;
    if (event.x != dragX_ || event.y != dragY_) selectDrag(event.x, event.y);
    dragging_ = false;
    publishPrimary(event.time);
    return true;
}

bool X11Composer::motion(const XMotionEvent &event)
{
    updatePointer(!menuOpen_ && (dragging_ || bounds_.contains(event.x, event.y)));
    if (menuOpen_) {
        const int row = (event.y - menu_.y - menuPadding) / menuRow;
        const int next = menu_.contains(event.x, event.y) && event.y >= menu_.y + menuPadding
            && row < actionCount ? row : -1;
        if (menuSelected_ == next) return false;
        menuSelected_ = next;
        return true;
    }
    if (!dragging_ || (event.state & Button1Mask) == 0) return false;
    dragX_ = event.x;
    dragY_ = event.y;
    selectDrag(dragX_, dragY_);
    return true;
}

bool X11Composer::dragOutside() const
{
    return dragging_ && (dragY_ < bounds_.y || dragY_ >= bounds_.y + bounds_.height);
}

bool X11Composer::scrollDrag()
{
    if (!dragOutside()) return false;
    const int before = scroll_;
    scrollBy(dragY_ < bounds_.y ? -20 : 20);
    if (before == scroll_) return false;
    selectDrag(dragX_, dragY_);
    return true;
}

void X11Composer::moveHorizontal(int direction, bool extend, bool word)
{
    const auto position = editor_.caret();
    if (editor_.hasSelection() && !extend && !word) {
        const auto [start, end] = editor_.selection();
        editor_.moveTo(direction < 0 ? start : end);
    } else if (word) {
        editor_.moveTo(direction < 0 ? editor_.previous(position, true)
                                     : editor_.next(position, true), extend);
    } else {
        int index = 0, trailing = 0;
        pango_layout_move_cursor_visually(layout_, TRUE, static_cast<int>(position), 0,
                                          direction, &index, &trailing);
        if (index >= 0 && index != G_MAXINT) {
            auto target = layoutIndex(index, trailing);
            if (target == position) {
                // The two visual sides of a soft wrap share one byte offset.
                target = direction < 0 ? editor_.previous(position) : editor_.next(position);
            }
            editor_.moveTo(target, extend);
        }
    }
}

void X11Composer::moveVertical(int direction, bool extend)
{
    const auto caret = caretPosition();
    if (desiredX_ < 0) desiredX_ = caret.x;
    int height = 0;
    pango_layout_get_size(layout_, nullptr, &height);
    const int y = direction < 0 ? caret.y - units : caret.y + caret.height + units;
    if (y < 0 || y >= height) {
        editor_.moveTo(direction < 0 ? 0 : editor_.text().size(), extend);
        return;
    }
    int index = 0, trailing = 0;
    pango_layout_xy_to_index(layout_, desiredX_, y, &index, &trailing);
    editor_.moveTo(layoutIndex(index, trailing), extend);
}

std::string X11Composer::committedText(XKeyEvent &event)
{
    return lookup(inputFocused_ ? inputContext_ : nullptr, event).text;
}

X11Composer::KeyResult X11Composer::keyPress(XKeyEvent &event)
{
    const bool ctrl = (event.state & ControlMask) != 0;
    const bool shift = (event.state & ShiftMask) != 0;
    const bool alt = (event.state & Mod1Mask) != 0;
    const auto input = lookup(inputFocused_ ? inputContext_ : nullptr, event);
    const auto key = input.symbol;
    const bool enter = key == XK_Return || key == XK_KP_Enter;
    if (ctrl && (key == XK_q || key == XK_Q)) return KeyResult::Quit;
    if (menuOpen_) {
        if (key == XK_Escape) closeMenu();
        else if (key == XK_Up || key == XK_Down) {
            const int direction = key == XK_Up ? -1 : 1;
            if (menuSelected_ < 0) menuSelected_ = direction < 0 ? 0 : actionCount - 1;
            do {
                menuSelected_ = (menuSelected_ + direction + actionCount) % actionCount;
            } while (!actionEnabled(static_cast<Action>(menuSelected_)));
        } else if (enter) {
            const int row = menuSelected_;
            closeMenu();
            if (row >= 0) perform(static_cast<Action>(row), event.time);
        }
        return KeyResult::Redraw;
    }
    if (key == XK_Tab || key == XK_ISO_Left_Tab) {
        setFocused(true);
        return KeyResult::Redraw;
    }
    if (!focused_) return KeyResult::Ignored;
    if (input.commit && !input.text.empty()) {
        if (!editor_.replace(input.text)) return KeyResult::Ignored;
        desiredX_ = -1;
        revealCaret_ = true;
        return KeyResult::Redraw;
    }
    if (enter && !shift && !ctrl && !alt) return KeyResult::Submit;

    if (key != XK_Up && key != XK_KP_Up && key != XK_Down && key != XK_KP_Down) desiredX_ = -1;
    if (key == XK_Menu || (shift && key == XK_F10)) {
        const auto caret = caretPosition();
        openMenu(bounds_.x + horizontalPadding + caret.x / units, bounds_.y);
    } else if ((ctrl && (key == XK_v || key == XK_V)) || (shift && key == XK_Insert)) {
        perform(Action::Paste, event.time);
    } else if (ctrl && (key == XK_c || key == XK_C || key == XK_Insert)) {
        perform(Action::Copy, event.time);
    } else if ((ctrl && (key == XK_x || key == XK_X)) || (shift && key == XK_Delete)) {
        perform(Action::Cut, event.time);
    } else if (ctrl && (key == XK_a || key == XK_A)) {
        perform(Action::SelectAll, event.time);
    } else if (ctrl && (key == XK_z || key == XK_Z)) {
        perform(shift ? Action::Redo : Action::Undo, event.time);
    } else if (ctrl && (key == XK_y || key == XK_Y)) {
        perform(Action::Redo, event.time);
    } else if (enter && shift && !ctrl && !alt) {
        editor_.replace("\n");
    } else if (key == XK_BackSpace || key == XK_Delete || key == XK_KP_Delete) {
        editor_.erase(key == XK_BackSpace, ctrl);
    } else if (key == XK_Left || key == XK_KP_Left || key == XK_Right || key == XK_KP_Right) {
        moveHorizontal(key == XK_Left || key == XK_KP_Left ? -1 : 1, shift, ctrl);
    } else if (key == XK_Up || key == XK_KP_Up || key == XK_Down || key == XK_KP_Down) {
        moveVertical(key == XK_Up || key == XK_KP_Up ? -1 : 1, shift);
    } else if (key == XK_Home || key == XK_KP_Home || key == XK_End || key == XK_KP_End) {
        const auto &text = editor_.text();
        const auto position = editor_.caret();
        if (key == XK_Home || key == XK_KP_Home) {
            const auto newline = ctrl || position == 0 ? std::string::npos
                                                      : text.rfind('\n', position - 1);
            editor_.moveTo(newline == std::string::npos ? 0 : newline + 1, shift);
        } else {
            const auto newline = ctrl ? std::string::npos : text.find('\n', position);
            editor_.moveTo(newline == std::string::npos ? text.size() : newline, shift);
        }
    } else if (key == XK_Escape) {
        editor_.moveTo(editor_.caret());
    } else if (!ctrl && !alt && !input.text.empty()) {
        if (!editor_.replace(input.text, Composer::Edit::Typing)) return KeyResult::Ignored;
    } else {
        return KeyResult::Ignored;
    }
    revealCaret_ = true;
    publishPrimary(event.time);
    return KeyResult::Redraw;
}

void X11Composer::publishPrimary(Time time)
{
    if (!editor_.hasSelection()) return;
    primaryText_ = editor_.selectedText();
    XSetSelectionOwner(display_, XA_PRIMARY, window_, time);
}

void X11Composer::requestPaste(Atom selection, Time time)
{
    const auto now = std::chrono::steady_clock::now();
    if (paste_.selection != None && now < paste_.deadline) return;
    paste_ = {selection, utf8_, time, now + pasteTimeout, false, false, {}};
    XDeleteProperty(display_, window_, property_);
    XConvertSelection(display_, selection, utf8_, property_, window_, time);
}

void X11Composer::handleSelectionRequest(const XSelectionRequestEvent &event)
{
    if (event.owner != window_ || (event.selection != XA_PRIMARY && event.selection != clipboard_)) return;
    const auto &text = event.selection == clipboard_ ? clipboardText_ : primaryText_;
    XEvent response{};
    auto &reply = response.xselection;
    reply.type = SelectionNotify;
    reply.display = display_;
    reply.requestor = event.requestor;
    reply.selection = event.selection;
    reply.target = event.target;
    reply.time = event.time;
    reply.property = None;
    const Atom property = event.property == None ? event.target : event.property;

    if (event.target == targets_) {
        const Atom supported[] = {targets_, utf8_, textTarget_, XA_STRING};
        XChangeProperty(display_, event.requestor, property, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(supported), 4);
        reply.property = property;
    } else if (event.target == utf8_ || event.target == textTarget_) {
        XChangeProperty(display_, event.requestor, property, utf8_, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(text.data()), text.size());
        reply.property = property;
    } else if (event.target == XA_STRING) {
        gsize size = 0;
        char *latin1 = g_convert_with_fallback(text.data(), text.size(), "ISO-8859-1", "UTF-8",
                                                "?", nullptr, &size, nullptr);
        if (latin1) {
            XChangeProperty(display_, event.requestor, property, XA_STRING, 8, PropModeReplace,
                            reinterpret_cast<unsigned char *>(latin1), size);
            reply.property = property;
        }
        g_free(latin1);
    }
    XSendEvent(display_, event.requestor, False, NoEventMask, &response);
}

bool X11Composer::handleSelectionNotify(const XSelectionEvent &event)
{
    if (paste_.selection == None || event.requestor != window_
        || event.selection != paste_.selection || event.target != paste_.target
        || event.time != paste_.time || paste_.incremental) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= paste_.deadline) paste_.discard = true;
    if (event.property == None && paste_.target == utf8_ && !paste_.discard) {
        paste_.target = XA_STRING;
        paste_.deadline = now + pasteTimeout;
        XConvertSelection(display_, paste_.selection, paste_.target, property_, window_, paste_.time);
        return false;
    }
    if (event.property != property_) {
        paste_ = {};
        return false;
    }
    return readPasteProperty(false);
}

bool X11Composer::readPasteProperty(bool incremental)
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= paste_.deadline) paste_.discard = true;
    if (!paste_.discard) paste_.deadline = now + pasteTimeout;
    Atom type = None;
    int format = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char *data = nullptr;
    const int status = XGetWindowProperty(display_, window_, property_, 0, (maxPaste + 3) / 4,
                                          False, AnyPropertyType, &type, &format,
                                          &count, &remaining, &data);
    const auto freeData = [data] { if (data) XFree(data); };
    if (status != Success || type == None) {
        freeData();
        if (!incremental) paste_ = {};
        return false;
    }
    // Deleting the property also acknowledges each INCR chunk to the owner.
    XDeleteProperty(display_, window_, property_);
    if (!incremental && type == incr_ && format == 32) {
        paste_.incremental = true;
        freeData();
        return false;
    }
    if (format != 8 || (type != utf8_ && type != XA_STRING) || remaining != 0) {
        paste_.discard = true;
    } else if (count > 0 && !paste_.discard) {
        const std::string_view chunk{reinterpret_cast<const char *>(data), count};
        if (paste_.data.size() + chunk.size() > maxPaste) {
            paste_.discard = true;
        } else if (type == XA_STRING) {
            paste_.data += fromLatin1(chunk);
            if (paste_.data.size() > maxPaste) paste_.discard = true;
        } else {
            paste_.data.append(chunk);
        }
    }
    freeData();
    return (!incremental || count == 0) ? finishPaste() : false;
}

bool X11Composer::finishPaste()
{
    const bool changed = !paste_.discard && !paste_.data.empty() && editor_.replace(paste_.data);
    paste_ = {};
    if (changed) {
        desiredX_ = -1;
        revealCaret_ = true;
    }
    return changed;
}

bool X11Composer::selectionEvent(const XEvent &event)
{
    switch (event.type) {
    case SelectionRequest:
        handleSelectionRequest(event.xselectionrequest);
        break;
    case SelectionClear:
        if (event.xselectionclear.window == window_) {
            if (event.xselectionclear.selection == clipboard_) clipboardText_.clear();
            if (event.xselectionclear.selection == XA_PRIMARY) primaryText_.clear();
        }
        break;
    case SelectionNotify:
        return handleSelectionNotify(event.xselection);
    case PropertyNotify:
        if (paste_.incremental && event.xproperty.window == window_
            && event.xproperty.atom == property_ && event.xproperty.state == PropertyNewValue) {
            return readPasteProperty(true);
        }
        break;
    }
    return false;
}

} // namespace qq::ui
