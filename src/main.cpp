#include "qqloginapi.h"
#include "qqsign.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/Xft/Xft.h>
#include <X11/Xlocale.h>
#include <png.h>

#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <clocale>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {
constexpr int kLoginWidth = 420;
constexpr int kLoginHeight = 540;
constexpr int kMainWidth = 960;
constexpr int kMainHeight = 640;
constexpr int kSidebarWidth = 360;
constexpr unsigned long kBackground = 0x17212b;
constexpr unsigned long kPanel = 0x242f3d;
constexpr unsigned long kAccent = 0x2aabee;
constexpr unsigned long kText = 0xf5f5f5;
constexpr unsigned long kMuted = 0xaeb9c4;
constexpr unsigned long kMainBackground = 0x0e1621;
constexpr unsigned long kMainPanel = 0x17212b;
constexpr unsigned long kDivider = 0x101a24;

enum class Page
{
    Login,
    Main,
};

struct AvatarImage
{
    std::vector<std::uint32_t> pixels;
    XImage *image = nullptr;
};

struct ChatItem
{
    std::uint64_t uin = 0;
    std::string uid;
    std::string name;
    AvatarImage *avatar = nullptr;
    int type = 166;
    std::string preview;
    struct Message
    {
        bool outgoing = false;
        std::uint64_t fromUin = 0;
        std::string text;
        std::int64_t time = 0;
    };
    std::vector<Message> messages;
    std::int64_t lastActivity = 0;
    bool pinned = false;
    int pinnedRank = 0;
};

struct App
{
    Display *display = nullptr;
    Window window{};
    GC gc{};
    Visual *visual = nullptr;
    Colormap colormap{};
    XftDraw *textDraw = nullptr;
    XIM inputMethod = nullptr;
    XIC inputContext = nullptr;
    XftFont *titleFont = nullptr;
    XftFont *bodyFont = nullptr;
    XftFont *emojiTitleFont = nullptr;
    XftFont *emojiBodyFont = nullptr;
    XftColor textColor{};
    XftColor mutedColor{};
    XftColor buttonColor{};
    XftColor successColor{};
    XImage *qrImage = nullptr;
    std::vector<uint32_t> qrPixels;
    std::vector<std::unique_ptr<AvatarImage>> avatarStorage;
    std::unordered_map<std::uint64_t, AvatarImage *> userAvatars;
    std::unordered_map<std::uint64_t, AvatarImage *> groupAvatars;
    std::unordered_map<int, Pixmap> avatarMasks;
    AvatarImage *selfAvatar = nullptr;
    struct ContactInfo
    {
        std::string uid;
        std::string name;
    };
    std::unordered_map<std::uint64_t, ContactInfo> contacts;
    std::unordered_map<std::string, std::uint64_t> uidToUin;
    std::vector<ChatItem> chats;
    int selectedChat = -1;
    int chatScroll = 0;
    bool contactsLoaded = false;
    std::string syncMessage = "正在同步会话…";
    std::string composer;
    std::string clipboardText;
    bool clipboardPasteFallback = false;
    std::string title = "QQ 客户端扫码登录";
    std::string status = "正在加载客户端二维码…";
    std::string accountUin;
    std::uint64_t selfUin = 0;
    std::string deviceName;
    Atom wmDeleteWindow = None;
    Atom clipboardAtom = None;
    Atom primaryAtom = None;
    Atom utf8StringAtom = None;
    Atom selectionProperty = None;
    Page page = Page::Login;
    QqLoginApi api;
};

std::vector<ChatItem>::iterator findChat(App &app, std::uint64_t uin, int type)
{
    return std::find_if(
        app.chats.begin(), app.chats.end(),
        [uin, type](const ChatItem &chat) {
            return chat.uin == uin && chat.type == type;
        });
}

AvatarImage *avatarFor(App &app, std::uint64_t uin, int type)
{
    const auto &avatars = type == 82 ? app.groupAvatars : app.userAvatars;
    const auto iterator = avatars.find(uin);
    return iterator == avatars.end() ? nullptr : iterator->second;
}

void reorderChats(App &app)
{
    std::uint64_t selectedUin = 0;
    int selectedType = 0;
    if (app.selectedChat >= 0
        && static_cast<std::size_t>(app.selectedChat) < app.chats.size()) {
        selectedUin = app.chats[app.selectedChat].uin;
        selectedType = app.chats[app.selectedChat].type;
    }
    std::stable_sort(app.chats.begin(), app.chats.end(),
                     [](const ChatItem &left, const ChatItem &right) {
                         if (left.pinned != right.pinned) {
                             return left.pinned;
                         }
                         if (left.lastActivity != right.lastActivity) {
                             return left.lastActivity > right.lastActivity;
                         }
                         if (left.pinned && left.pinnedRank != right.pinnedRank) {
                             return left.pinnedRank < right.pinnedRank;
                         }
                         return false;
                     });
    if (selectedUin != 0) {
        for (std::size_t i = 0; i < app.chats.size(); ++i) {
            if (app.chats[i].uin == selectedUin
                && app.chats[i].type == selectedType) {
                app.selectedChat = static_cast<int>(i);
                break;
            }
        }
    }
}

unsigned long rgb(unsigned long value)
{
    return value;
}

std::uint32_t decodeUtf8(const std::string &text, std::size_t &offset)
{
    const auto byte = [&](std::size_t index) {
        return static_cast<std::uint8_t>(text[index]);
    };
    const std::uint8_t first = byte(offset++);
    if (first < 0x80) return first;
    int continuation = 0;
    std::uint32_t value = 0;
    if ((first & 0xe0) == 0xc0) {
        continuation = 1;
        value = first & 0x1f;
    } else if ((first & 0xf0) == 0xe0) {
        continuation = 2;
        value = first & 0x0f;
    } else if ((first & 0xf8) == 0xf0) {
        continuation = 3;
        value = first & 0x07;
    } else {
        return 0xfffd;
    }
    if (offset + continuation > text.size()) {
        offset = text.size();
        return 0xfffd;
    }
    for (int i = 0; i < continuation; ++i) {
        const std::uint8_t next = byte(offset++);
        if ((next & 0xc0) != 0x80) return 0xfffd;
        value = (value << 6) | (next & 0x3f);
    }
    return value;
}

bool isEmojiCodePoint(std::uint32_t character)
{
    return (character >= 0x1f000 && character <= 0x1faff)
        || (character >= 0x2600 && character <= 0x27bf)
        || (character >= 0x2300 && character <= 0x23ff)
        || (character >= 0x2b00 && character <= 0x2bff)
        || character == 0x00a9 || character == 0x00ae
        || character == 0x203c || character == 0x2049
        || character == 0x2122 || character == 0x2139
        || character == 0x2640 || character == 0x2642
        || character == 0x200d || character == 0x20e3
        || character == 0xfe0f;
}

void drawText(App &app, XftFont *font, XftColor &color, int x, int y, const std::string &text)
{
    XftFont *emojiFont =
        font == app.titleFont ? app.emojiTitleFont : app.emojiBodyFont;
    if (!emojiFont || text.empty()) {
        XftDrawStringUtf8(app.textDraw, &color, font, x, y,
                          reinterpret_cast<const FcChar8 *>(text.c_str()),
                          static_cast<int>(text.size()));
        return;
    }

    std::size_t offset = 0;
    std::size_t runStart = 0;
    bool runEmoji = false;
    bool first = true;
    const auto flush = [&](std::size_t end) {
        if (end <= runStart) return;
        XftFont *runFont = runEmoji ? emojiFont : font;
        const std::string run = text.substr(runStart, end - runStart);
        XGlyphInfo extents{};
        XftTextExtentsUtf8(app.display, runFont,
                           reinterpret_cast<const FcChar8 *>(run.c_str()),
                           static_cast<int>(run.size()), &extents);
        XftDrawStringUtf8(app.textDraw, &color, runFont, x, y,
                          reinterpret_cast<const FcChar8 *>(run.c_str()),
                          static_cast<int>(run.size()));
        x += extents.xOff;
    };
    while (offset < text.size()) {
        const std::size_t characterStart = offset;
        const bool emoji = isEmojiCodePoint(decodeUtf8(text, offset));
        if (first) {
            runEmoji = emoji;
            first = false;
        } else if (emoji != runEmoji) {
            flush(characterStart);
            runStart = characterStart;
            runEmoji = emoji;
        }
    }
    flush(text.size());
}

void eraseLastUtf8(std::string &text)
{
    if (text.empty()) return;
    std::size_t offset = text.size() - 1;
    while (offset > 0
           && (static_cast<std::uint8_t>(text[offset]) & 0xc0) == 0x80) {
        --offset;
    }
    text.erase(offset);
}

void copyComposerToClipboard(App &app)
{
    if (app.composer.empty()) return;
    app.clipboardText = app.composer;
    XSetSelectionOwner(app.display, app.clipboardAtom, app.window, CurrentTime);
}

void handleSelectionRequest(App &app, const XSelectionRequestEvent &request)
{
    XSelectionEvent response{};
    response.type = SelectionNotify;
    response.display = request.display;
    response.requestor = request.requestor;
    response.selection = request.selection;
    response.target = request.target;
    response.property = None;
    response.time = request.time;

    Atom property = request.property;
    if (property == None) property = request.target;
    if (request.target == XA_STRING || request.target == app.utf8StringAtom) {
        const Atom type =
            request.target == app.utf8StringAtom ? app.utf8StringAtom : XA_STRING;
        XChangeProperty(app.display, request.requestor, property, type, 8,
                        PropModeReplace,
                        reinterpret_cast<const unsigned char *>(
                            app.clipboardText.data()),
                        static_cast<int>(app.clipboardText.size()));
        response.property = property;
    } else {
        const Atom supported[] = {app.utf8StringAtom, XA_STRING};
        XChangeProperty(app.display, request.requestor, property, XA_ATOM, 32,
                        PropModeReplace,
                        reinterpret_cast<const unsigned char *>(supported), 2);
        response.property = property;
    }
    XSendEvent(app.display, request.requestor, False, NoEventMask,
               reinterpret_cast<XEvent *>(&response));
    XFlush(app.display);
}

void requestClipboardPaste(App &app)
{
    app.clipboardPasteFallback = false;
    XConvertSelection(app.display, app.clipboardAtom, app.utf8StringAtom,
                      app.selectionProperty, app.window, CurrentTime);
    XFlush(app.display);
}

void drawCenteredText(App &app, XftFont *font, XftColor &color, int y, const std::string &text)
{
    XGlyphInfo extents{};
    XftTextExtentsUtf8(app.display, font,
                       reinterpret_cast<const FcChar8 *>(text.c_str()),
                       static_cast<int>(text.size()), &extents);
    drawText(app, font, color, (kLoginWidth - extents.xOff) / 2, y, text);
}

void fillRoundedRect(App &app, int x, int y, int width, int height,
                     int radius, unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XFillRectangle(app.display, app.window, app.gc,
                   x + radius, y, width - radius * 2, height);
    XFillRectangle(app.display, app.window, app.gc,
                   x, y + radius, width, height - radius * 2);
    XFillArc(app.display, app.window, app.gc, x, y,
             radius * 2, radius * 2, 90 * 64, 90 * 64);
    XFillArc(app.display, app.window, app.gc, x + width - radius * 2, y,
             radius * 2, radius * 2, 0, 90 * 64);
    XFillArc(app.display, app.window, app.gc, x, y + height - radius * 2,
             radius * 2, radius * 2, 180 * 64, 90 * 64);
    XFillArc(app.display, app.window, app.gc,
             x + width - radius * 2, y + height - radius * 2,
             radius * 2, radius * 2, 270 * 64, 90 * 64);
}

void fillCircle(App &app, int centerX, int centerY, int radius,
                unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XFillArc(app.display, app.window, app.gc,
             centerX - radius, centerY - radius,
             radius * 2, radius * 2, 0, 360 * 64);
}

XImage *makeScaledQr(App &app, const std::vector<std::uint8_t> &encoded)
{
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, encoded.data(), encoded.size())) {
        return nullptr;
    }
    image.format = PNG_FORMAT_RGBA;
    std::vector<std::uint8_t> rgba(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, nullptr, rgba.data(), 0, nullptr)) {
        png_image_free(&image);
        return nullptr;
    }

    constexpr int side = 300;
    app.qrPixels.assign(side * side, 0xffffffffU);
    for (int y = 0; y < side; ++y) {
        const int sy = y * static_cast<int>(image.height) / side;
        for (int x = 0; x < side; ++x) {
            const int sx = x * static_cast<int>(image.width) / side;
            const std::size_t source =
                (static_cast<std::size_t>(sy) * image.width + sx) * 4;
            const std::uint32_t red = rgba[source];
            const std::uint32_t green = rgba[source + 1];
            const std::uint32_t blue = rgba[source + 2];
            app.qrPixels[static_cast<std::size_t>(y) * side + x] =
                (red << 16) | (green << 8) | blue;
        }
    }

    XImage *result = XCreateImage(app.display, app.visual, DefaultDepth(app.display, 0),
                                  ZPixmap, 0,
                                  reinterpret_cast<char *>(app.qrPixels.data()),
                                  side, side, 32, 0);
    if (result) {
        result->red_mask = 0xff0000;
        result->green_mask = 0xff00;
        result->blue_mask = 0xff;
    }
    png_image_free(&image);
    return result;
}

AvatarImage *makeAvatar(App &app, const std::vector<std::uint8_t> &encoded,
                        int side = 104)
{
    if (encoded.empty()) return nullptr;
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, encoded.data(), encoded.size())) {
        return nullptr;
    }
    image.format = PNG_FORMAT_RGBA;
    std::vector<std::uint8_t> rgba(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, nullptr, rgba.data(), 0, nullptr)) {
        png_image_free(&image);
        return nullptr;
    }

    auto result = std::make_unique<AvatarImage>();
    result->pixels.assign(static_cast<std::size_t>(side) * side, 0xffffffU);
    for (int y = 0; y < side; ++y) {
        const int sy = y * static_cast<int>(image.height) / side;
        for (int x = 0; x < side; ++x) {
            const int sx = x * static_cast<int>(image.width) / side;
            const std::size_t source =
                (static_cast<std::size_t>(sy) * image.width + sx) * 4;
            const std::uint32_t red = rgba[source];
            const std::uint32_t green = rgba[source + 1];
            const std::uint32_t blue = rgba[source + 2];
            result->pixels[static_cast<std::size_t>(y) * side + x] =
                (red << 16) | (green << 8) | blue;
        }
    }
    result->image = XCreateImage(app.display, app.visual,
                                 DefaultDepth(app.display, 0), ZPixmap, 0,
                                 reinterpret_cast<char *>(result->pixels.data()),
                                 side, side, 32, 0);
    if (!result->image) {
        png_image_free(&image);
        return nullptr;
    }
    result->image->red_mask = 0xff0000;
    result->image->green_mask = 0xff00;
    result->image->blue_mask = 0xff;
    png_image_free(&image);
    AvatarImage *pointer = result.get();
    app.avatarStorage.push_back(std::move(result));
    return pointer;
}

void drawAvatar(App &app, AvatarImage *avatar, int centerX, int centerY,
                int radius, const std::string &fallback)
{
    if (avatar && avatar->image) {
        const int side = radius * 2;
        const int sourceWidth = avatar->image->width;
        const int sourceHeight = avatar->image->height;
        std::vector<std::uint32_t> scaled(
            static_cast<std::size_t>(side) * side);
        for (int y = 0; y < side; ++y) {
            const int sourceY = y * sourceHeight / side;
            for (int x = 0; x < side; ++x) {
                const int sourceX = x * sourceWidth / side;
                scaled[static_cast<std::size_t>(y) * side + x] =
                    avatar->pixels[
                        static_cast<std::size_t>(sourceY) * sourceWidth
                        + sourceX];
            }
        }
        XImage *scaledImage = XCreateImage(
            app.display, app.visual, DefaultDepth(app.display, 0), ZPixmap, 0,
            reinterpret_cast<char *>(scaled.data()), side, side, 32, 0);
        if (!scaledImage) {
            fillCircle(app, centerX, centerY, radius, kAccent);
            return;
        }
        scaledImage->red_mask = 0xff0000;
        scaledImage->green_mask = 0xff00;
        scaledImage->blue_mask = 0xff;
        const int x = centerX - side / 2;
        const int y = centerY - side / 2;
        auto maskEntry = app.avatarMasks.find(side);
        if (maskEntry == app.avatarMasks.end()) {
            const Pixmap mask =
                XCreatePixmap(app.display, app.window, side, side, 1);
            GC maskGc = XCreateGC(app.display, mask, 0, nullptr);
            XSetForeground(app.display, maskGc, 0);
            XFillRectangle(app.display, mask, maskGc, 0, 0, side, side);
            XSetForeground(app.display, maskGc, 1);
            XFillArc(app.display, mask, maskGc, 0, 0, side, side, 0, 360 * 64);
            XFreeGC(app.display, maskGc);
            maskEntry = app.avatarMasks.emplace(side, mask).first;
        }
        XSetClipMask(app.display, app.gc, maskEntry->second);
        XSetClipOrigin(app.display, app.gc, x, y);
        XPutImage(app.display, app.window, app.gc, scaledImage,
                  0, 0, x, y, side, side);
        XSetClipMask(app.display, app.gc, None);
        XSetClipOrigin(app.display, app.gc, 0, 0);
        scaledImage->data = nullptr;
        XDestroyImage(scaledImage);
        return;
    }
    fillCircle(app, centerX, centerY, radius, kAccent);
    std::string initial = "Q";
    if (!fallback.empty()) {
        initial = fallback.substr(0, std::min<std::size_t>(fallback.size(), 3));
    }
    XGlyphInfo extents{};
    XftTextExtentsUtf8(app.display, app.titleFont,
                       reinterpret_cast<const FcChar8 *>(initial.c_str()),
                       static_cast<int>(initial.size()), &extents);
    drawText(app, app.titleFont, app.buttonColor,
             centerX - extents.xOff / 2, centerY + 7, initial);
}

void renderLogin(App &app)
{
    XSetForeground(app.display, app.gc, rgb(kBackground));
    XFillRectangle(app.display, app.window, app.gc, 0, 0, kLoginWidth, kLoginHeight);

    XSetForeground(app.display, app.gc, rgb(kPanel));
    XFillRectangle(app.display, app.window, app.gc, 36, 84, 348, 352);
    drawCenteredText(app, app.titleFont, app.textColor, 52, app.title);

    if (app.qrImage) {
        XSetForeground(app.display, app.gc, 0xffffff);
        XFillRectangle(app.display, app.window, app.gc, 60, 100, 300, 300);
        XPutImage(app.display, app.window, app.gc, app.qrImage,
                  0, 0, 60, 100, 300, 300);
    } else {
        drawCenteredText(app, app.bodyFont, app.mutedColor, 255, "正在加载二维码…");
    }

    drawCenteredText(app, app.bodyFont, app.mutedColor, 428, app.status);

    XSetForeground(app.display, app.gc, rgb(kAccent));
    XFillRectangle(app.display, app.window, app.gc, 140, 458, 140, 38);
    drawCenteredText(app, app.bodyFont, app.buttonColor, 483, "刷新二维码");
    XFlush(app.display);
}

void renderMain(App &app)
{
    XSetForeground(app.display, app.gc, rgb(kMainBackground));
    XFillRectangle(app.display, app.window, app.gc, 0, 0, kMainWidth, kMainHeight);

    XSetForeground(app.display, app.gc, rgb(kMainPanel));
    XFillRectangle(app.display, app.window, app.gc, 0, 0, kSidebarWidth, kMainHeight);
    XSetForeground(app.display, app.gc, rgb(kDivider));
    XFillRectangle(app.display, app.window, app.gc,
                   kSidebarWidth - 1, 0, 1, kMainHeight);

    drawAvatar(app, app.selfAvatar, 34, 31, 20, "Q");
    drawText(app, app.titleFont, app.textColor, 64, 36, "消息");

    fillRoundedRect(app, 16, 76, kSidebarWidth - 32, 40, 20, kPanel);
    drawText(app, app.bodyFont, app.mutedColor, 36, 102, "搜索");
    XSetForeground(app.display, app.gc, rgb(kMuted));
    XDrawLine(app.display, app.window, app.gc, 24, 116, kSidebarWidth - 24, 116);

    constexpr int rowStart = 128;
    constexpr int rowHeight = 82;
    constexpr int visibleRows = 6;
    if (app.chats.empty()) {
        drawText(app, app.bodyFont, app.mutedColor, 24, 170, app.syncMessage);
    } else {
        const int end = std::min<int>(app.chats.size(),
                                      app.chatScroll + visibleRows);
        for (int index = app.chatScroll; index < end; ++index) {
            const int row = index - app.chatScroll;
            const int y = rowStart + row * rowHeight;
            if (index == app.selectedChat) {
                fillRoundedRect(app, 8, y, kSidebarWidth - 16, rowHeight - 2,
                                12, 0x213140);
                XSetForeground(app.display, app.gc, rgb(kAccent));
                XFillRectangle(app.display, app.window, app.gc, 8, y + 16, 3, 50);
            }
            const auto &chat = app.chats[index];
            drawAvatar(app, chat.avatar, 52, y + 41, 25, chat.name);
            drawText(app, app.titleFont, app.textColor, 92, y + 30,
                     chat.name.size() > 20 ? chat.name.substr(0, 20) + "…"
                                           : chat.name);
            if (chat.pinned) {
                drawText(app, app.bodyFont, app.mutedColor,
                         kSidebarWidth - 54, y + 30, "置顶");
            }
            drawText(app, app.bodyFont, app.mutedColor, 92, y + 53,
                     !chat.preview.empty()
                         ? chat.preview.substr(
                               0, std::min<std::size_t>(chat.preview.size(), 28))
                         : (chat.type == 82 ? "群号 " : "QQ号 ")
                               + std::to_string(chat.uin));
            XSetForeground(app.display, app.gc, rgb(kDivider));
            XDrawLine(app.display, app.window, app.gc,
                      92, y + rowHeight - 1, kSidebarWidth - 16,
                      y + rowHeight - 1);
        }
    }

    XSetForeground(app.display, app.gc, rgb(kMainPanel));
    XFillRectangle(app.display, app.window, app.gc,
                   kSidebarWidth, 0, kMainWidth - kSidebarWidth, 64);
    XSetForeground(app.display, app.gc, rgb(kDivider));
    XFillRectangle(app.display, app.window, app.gc,
                   kSidebarWidth, 63, kMainWidth - kSidebarWidth, 1);
    const ChatItem *selected =
        app.selectedChat >= 0
                && static_cast<std::size_t>(app.selectedChat) < app.chats.size()
            ? &app.chats[app.selectedChat]
            : nullptr;
    drawText(app, app.titleFont, app.textColor, kSidebarWidth + 28, 37,
             selected ? selected->name : "会话");
    drawText(app, app.bodyFont, app.mutedColor, kSidebarWidth + 28, 56,
             selected ? "QQ号 " + std::to_string(selected->uin) : app.syncMessage);

    if (selected) {
        if (selected->messages.empty()) {
            const int centerX = kSidebarWidth + (kMainWidth - kSidebarWidth) / 2;
            const int centerY = 280;
            drawAvatar(app, selected->avatar, centerX, centerY, 52, selected->name);
            XGlyphInfo extents{};
            XftTextExtentsUtf8(app.display, app.titleFont,
                               reinterpret_cast<const FcChar8 *>(selected->name.c_str()),
                               static_cast<int>(selected->name.size()), &extents);
            drawText(app, app.titleFont, app.textColor,
                     centerX - extents.xOff / 2, centerY + 82, selected->name);
            const std::string account =
                (selected->type == 82 ? "群号 " : "QQ号 ")
                + std::to_string(selected->uin);
            XftTextExtentsUtf8(app.display, app.bodyFont,
                               reinterpret_cast<const FcChar8 *>(account.c_str()),
                               static_cast<int>(account.size()), &extents);
            drawText(app, app.bodyFont, app.mutedColor,
                     centerX - extents.xOff / 2, centerY + 108, account);
            drawText(app, app.bodyFont, app.mutedColor,
                     centerX - 76, centerY + 138, "暂无消息");
        } else {
            int y = 112;
            const std::size_t begin =
                selected->messages.size() > 5
                    ? selected->messages.size() - 5 : 0;
            for (std::size_t index = begin;
                 index < selected->messages.size(); ++index) {
                const auto &message = selected->messages[index];
                const std::string display =
                    message.text.size() > 48
                        ? message.text.substr(0, 48) + "…" : message.text;
                XGlyphInfo extents{};
                XftTextExtentsUtf8(app.display, app.bodyFont,
                                   reinterpret_cast<const FcChar8 *>(display.c_str()),
                                   static_cast<int>(display.size()), &extents);
                const int width = std::clamp(extents.xOff + 32, 100, 430);
                const int x = message.outgoing
                    ? kMainWidth - 32 - width : kSidebarWidth + 32;
                fillRoundedRect(app, x, y, width, 54, 14,
                                message.outgoing ? kAccent : kMainPanel);
                drawText(app, app.bodyFont,
                         message.outgoing ? app.buttonColor : app.textColor,
                         x + 16, y + 33, display);
                if (!message.outgoing && selected->type == 82
                    && message.fromUin != 0) {
                    drawText(app, app.bodyFont, app.mutedColor, x + 16, y + 15,
                             std::to_string(message.fromUin));
                }
                y += 64;
                if (y > kMainHeight - 160) break;
            }
        }
    } else {
        const std::string empty = app.contactsLoaded
            ? "暂无聊天会话"
            : "正在获取真实会话与头像…";
        XGlyphInfo extents{};
        XftTextExtentsUtf8(app.display, app.titleFont,
                           reinterpret_cast<const FcChar8 *>(empty.c_str()),
                           static_cast<int>(empty.size()), &extents);
        drawText(app, app.titleFont, app.mutedColor,
                 (kSidebarWidth + kMainWidth - extents.xOff) / 2, 300, empty);
    }

    XSetForeground(app.display, app.gc, rgb(kDivider));
    XFillRectangle(app.display, app.window, app.gc,
                   kSidebarWidth, kMainHeight - 74,
                   kMainWidth - kSidebarWidth, 1);
    fillRoundedRect(app, kSidebarWidth + 28, kMainHeight - 58,
                    kMainWidth - kSidebarWidth - 154, 42, 21, kMainPanel);
    drawText(app, app.bodyFont, app.mutedColor, kSidebarWidth + 48,
             kMainHeight - 32,
             app.composer.empty() ? "输入消息" : app.composer);
    fillRoundedRect(app, kMainWidth - 112, kMainHeight - 58, 84, 42, 21, kAccent);
    drawText(app, app.bodyFont, app.buttonColor, kMainWidth - 92,
             kMainHeight - 32, "发送");
    XFlush(app.display);
}

void render(App &app)
{
    if (app.page == Page::Main) {
        renderMain(app);
    } else {
        renderLogin(app);
    }
}

void setWindowTitle(App &app, const std::string &title)
{
    XStoreName(app.display, app.window, title.c_str());
    XChangeProperty(app.display, app.window,
                    XInternAtom(app.display, "_NET_WM_NAME", False),
                    XInternAtom(app.display, "UTF8_STRING", False),
                    8, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(title.c_str()),
                    static_cast<int>(title.size()));
}

void showMainPage(App &app, const std::string &loginPayload)
{
    constexpr std::string_view prefix = "uin=";
    if (loginPayload.rfind(prefix, 0) == 0) {
        const std::size_t end = loginPayload.find('\t', prefix.size());
        app.accountUin = loginPayload.substr(prefix.size(), end - prefix.size());
        try {
            app.selfUin = std::stoull(app.accountUin);
        } catch (const std::exception &) {
            app.selfUin = 0;
        }
    }
    constexpr std::string_view devicePrefix = "\tdevice=";
    const std::size_t device = loginPayload.find(devicePrefix);
    if (device != std::string::npos) {
        app.deviceName = loginPayload.substr(device + devicePrefix.size());
    }
    app.page = Page::Main;
    app.chats.clear();
    app.contacts.clear();
    app.uidToUin.clear();
    app.selectedChat = -1;
    app.chatScroll = 0;
    app.contactsLoaded = false;
    app.syncMessage = "正在获取真实会话与头像…";
    if (app.qrImage) {
        app.qrImage->data = nullptr;
        XDestroyImage(app.qrImage);
        app.qrImage = nullptr;
    }
    const int screen = DefaultScreen(app.display);
    const int x = std::max(0, (DisplayWidth(app.display, screen) - kMainWidth) / 2);
    const int y = std::max(0, (DisplayHeight(app.display, screen) - kMainHeight) / 2);
    XMoveResizeWindow(app.display, app.window, x, y, kMainWidth, kMainHeight);
    setWindowTitle(app, "QQ");
    render(app);
}

bool initX11(App &app)
{
    std::setlocale(LC_ALL, "");
    const char *inputModifiers = std::getenv("XMODIFIERS");
    XSetLocaleModifiers(inputModifiers && *inputModifiers ? inputModifiers : "");
    app.display = XOpenDisplay(nullptr);
    if (!app.display) {
        return false;
    }
    const int screen = DefaultScreen(app.display);
    app.visual = DefaultVisual(app.display, screen);
    app.colormap = DefaultColormap(app.display, screen);
    app.window = XCreateSimpleWindow(app.display, RootWindow(app.display, screen),
                                     0, 0, kLoginWidth, kLoginHeight, 0,
                                     BlackPixel(app.display, screen),
                                     rgb(kBackground));
    setWindowTitle(app, "QQ 客户端登录");

    XClassHint classHint{};
    classHint.res_name = const_cast<char *>("qq");
    classHint.res_class = const_cast<char *>("QQ");
    XSetClassHint(app.display, app.window, &classHint);

    constexpr int iconSide = 64;
    std::vector<unsigned long> icon(2 + iconSide * iconSide, 0);
    icon[0] = iconSide;
    icon[1] = iconSide;
    for (int y = 4; y < 60; ++y) {
        for (int x = 4; x < 60; ++x) {
            const int cornerX = std::min(x - 4, 59 - x);
            const int cornerY = std::min(y - 4, 59 - y);
            if (cornerX < 12 && cornerY < 12
                && (12 - cornerX) * (12 - cornerX) + (12 - cornerY) * (12 - cornerY) > 144) {
                continue;
            }
            icon[2 + y * iconSide + x] = 0xff2aabeeUL;
        }
    }
    auto strokeCircle = [&](int centerX, int centerY, int radius) {
        for (int y = centerY - radius - 4; y <= centerY + radius + 4; ++y) {
            for (int x = centerX - radius - 4; x <= centerX + radius + 4; ++x) {
                const int dx = x - centerX;
                const int dy = y - centerY;
                const int distance = dx * dx + dy * dy;
                if (x >= 0 && x < iconSide && y >= 0 && y < iconSide
                    && distance >= (radius - 2) * (radius - 2)
                    && distance <= (radius + 2) * (radius + 2)) {
                    icon[2 + y * iconSide + x] = 0xffffffffUL;
                }
            }
        }
    };
    strokeCircle(23, 26, 10);
    strokeCircle(41, 37, 10);
    for (int i = 0; i < 9; ++i) {
        icon[2 + (49 + i) * iconSide + (49 + i)] = 0xffffffffUL;
        icon[2 + (49 + i) * iconSide + (50 + i)] = 0xffffffffUL;
    }
    XChangeProperty(app.display, app.window,
                    XInternAtom(app.display, "_NET_WM_ICON", False),
                    XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<unsigned char *>(icon.data()),
                    static_cast<int>(icon.size()));
    app.clipboardAtom = XInternAtom(app.display, "CLIPBOARD", False);
    app.primaryAtom = XInternAtom(app.display, "PRIMARY", False);
    app.utf8StringAtom = XInternAtom(app.display, "UTF8_STRING", False);
    app.selectionProperty =
        XInternAtom(app.display, "QQ_SELECTION", False);
    app.inputMethod = XOpenIM(app.display, nullptr, nullptr, nullptr);
    unsigned long inputMethodEvents = 0;
    if (app.inputMethod) {
        app.inputContext = XCreateIC(
            app.inputMethod, XNInputStyle,
            XIMPreeditNothing | XIMStatusNothing, XNClientWindow,
            app.window, XNFocusWindow, app.window, nullptr);
        if (app.inputContext) {
            XGetICValues(app.inputContext, XNFilterEvents, &inputMethodEvents,
                         nullptr);
            XSetICFocus(app.inputContext);
        }
    }
    XSelectInput(app.display, app.window,
                 ExposureMask | ButtonPressMask | FocusChangeMask
                     | StructureNotifyMask | KeyPressMask | KeyReleaseMask
                     | inputMethodEvents);
    app.gc = XCreateGC(app.display, app.window, 0, nullptr);
    app.textDraw = XftDrawCreate(app.display, app.window, app.visual, app.colormap);
    app.titleFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=18:weight=bold");
    app.bodyFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=11");
    if (!app.titleFont) {
        app.titleFont = XftFontOpenName(app.display, screen, "sans:size=18:weight=bold");
    }
    if (!app.bodyFont) {
        app.bodyFont = XftFontOpenName(app.display, screen, "sans:size=11");
    }
    app.emojiTitleFont =
        XftFontOpenName(app.display, screen, "Noto Color Emoji:size=16");
    if (!app.emojiTitleFont) {
        app.emojiTitleFont =
            XftFontOpenName(app.display, screen, "Noto Emoji:size=16");
    }
    app.emojiBodyFont =
        XftFontOpenName(app.display, screen, "Noto Color Emoji:size=12");
    if (!app.emojiBodyFont) {
        app.emojiBodyFont =
            XftFontOpenName(app.display, screen, "Noto Emoji:size=12");
    }
    XftColorAllocName(app.display, app.visual, app.colormap, "#f5f5f5", &app.textColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#aeb9c4", &app.mutedColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#ffffff", &app.buttonColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#4dcd5e", &app.successColor);

    app.wmDeleteWindow =
        XInternAtom(app.display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(app.display, app.window, &app.wmDeleteWindow, 1);
    XMapWindow(app.display, app.window);
    return true;
}
} // namespace

int main()
{
    const char *home = std::getenv("HOME");
    std::string cache = std::string(home ? home : "/tmp") + "/.cache/qq-login-api";
    ::mkdir(cache.c_str(), 0700);
    ::chdir(cache.c_str());

    App app;
    if (!initX11(app)) return 1;
    std::fprintf(stderr, "安全签名: %s\n",
                 qq::security::signingAvailable() ? "使用本机官方模块"
                                                  : "未启用（扫码授权将被服务器拒绝）");
    app.api.onState = [&app](QqLoginApi::State, const std::string &message) {
        app.status = message;
        render(app);
    };
    app.api.onQrCode = [&app](std::vector<std::uint8_t> bytes, const std::string &) {
        if (app.qrImage) {
            app.qrImage->data = nullptr;
            XDestroyImage(app.qrImage);
            app.qrImage = nullptr;
        }
        app.qrImage = makeScaledQr(app, bytes);
        render(app);
    };
    app.api.onLogin = [&app](const std::string &payload) {
        app.status = "QQ 客户端登录成功，已获取登录票据";
        showMainPage(app, payload);
    };
    app.api.onContact = [&app](std::uint64_t uin, const std::string &name,
                               const std::string &uid) {
        app.contacts[uin] = {uid, name};
        if (!uid.empty()) app.uidToUin[uid] = uin;
        for (auto &chat : app.chats) {
            if (chat.uin != uin || chat.type != 166) continue;
            if (chat.uid.empty()) chat.uid = uid;
            if (!chat.avatar) chat.avatar = avatarFor(app, uin, 166);
            if (chat.name.empty()
                || chat.name == (chat.type == 82 ? "群聊 " + std::to_string(uin)
                                                  : "QQ " + std::to_string(uin))) {
                chat.name = name;
            }
        }
    };
    app.api.onGroup = [&app](std::uint64_t uin, const std::string &name) {
        app.contacts[uin] = {"", name};
        for (auto &chat : app.chats) {
            if (chat.type == 82 && chat.uin == uin) {
                chat.name = name;
                if (!chat.avatar) chat.avatar = avatarFor(app, uin, 82);
            }
        }
    };
    app.api.onAvatar = [&app](std::uint64_t uin, int type,
                              std::vector<std::uint8_t> encoded) {
        AvatarImage *avatar = makeAvatar(app, encoded);
        if (!avatar) return;
        (type == 82 ? app.groupAvatars : app.userAvatars)[uin] = avatar;
        if (type == 166 && !app.accountUin.empty()
            && std::to_string(uin) == app.accountUin) {
            app.selfAvatar = avatar;
        }
        for (auto &chat : app.chats) {
            if (chat.uin == uin && chat.type == type) chat.avatar = avatar;
        }
    };
    app.api.onContactsDone = [&app](std::size_t count,
                                    const std::string &message) {
        app.contactsLoaded = true;
        app.syncMessage = message.empty()
            ? "已同步 " + std::to_string(count) + " 项资料"
            : message + "，" + std::to_string(count) + " 项资料";
        if (!app.chats.empty()) {
            constexpr int visibleRows = 6;
            if (app.selectedChat < app.chatScroll) {
                app.chatScroll = app.selectedChat;
            } else if (app.selectedChat >= app.chatScroll + visibleRows) {
                app.chatScroll =
                    std::max(0, app.selectedChat - visibleRows + 1);
            }
        }
        if (app.page == Page::Main) render(app);
    };
    app.api.onMessage = [&app](std::uint64_t chatUin, int type,
                               std::uint64_t fromUin, std::int64_t time,
                               const std::string &chatName,
                               const std::string &text, bool outgoing) {
        if (chatUin == 0) return;
        if (time <= 0) time = static_cast<std::int64_t>(std::time(nullptr));
        auto iterator = findChat(app, chatUin, type);
        if (iterator == app.chats.end()) {
            std::string name = chatName;
            std::string uid;
            const auto contact = app.contacts.find(chatUin);
            if (contact != app.contacts.end()) {
                uid = contact->second.uid;
                if (name.empty()) name = contact->second.name;
            }
            if (name.empty()) {
                name = (type == 82 ? "群聊 " : "QQ ") + std::to_string(chatUin);
            }
            app.chats.push_back(
                ChatItem{chatUin, uid, name, avatarFor(app, chatUin, type),
                         type, "", {}, time});
            iterator = std::prev(app.chats.end());
        }
        if (!chatName.empty()) iterator->name = chatName;
        iterator->type = type;
        if (iterator->uid.empty()) {
            const auto contact = app.contacts.find(chatUin);
            if (contact != app.contacts.end()) iterator->uid = contact->second.uid;
        }
        const bool duplicate = std::any_of(
            iterator->messages.rbegin(), iterator->messages.rend(),
            [&](const ChatItem::Message &message) {
                if (message.outgoing != outgoing || message.text != text) {
                    return false;
                }
                return std::llabs(message.time - time) <= 15;
            });
        if (!duplicate) {
            iterator->messages.push_back({outgoing, fromUin, text, time});
        }
        iterator->preview = text;
        iterator->lastActivity = std::max(iterator->lastActivity, time);
        if (app.selectedChat < 0) {
            app.selectedChat =
                static_cast<int>(std::distance(app.chats.begin(), iterator));
        }
        reorderChats(app);
        if (app.page == Page::Main) render(app);
    };
    app.api.onRecent = [&app](std::uint64_t uin, int type,
                              const std::string &name,
                              const std::string &lastText,
                              std::int64_t time) {
        if (uin == 0) return;
        auto iterator = findChat(app, uin, type);
        if (iterator == app.chats.end()) {
            std::string display = name;
            std::string uid;
            const auto contact = app.contacts.find(uin);
            if (contact != app.contacts.end()) {
                uid = contact->second.uid;
                if (display.empty()) display = contact->second.name;
            }
            if (display.empty()) {
                display = (type == 82 ? "群聊 " : "QQ ")
                    + std::to_string(uin);
            }
            app.chats.push_back(
                ChatItem{uin, uid, display, avatarFor(app, uin, type),
                         type, "", {}, time});
            iterator = std::prev(app.chats.end());
        }
        if (iterator->uid.empty()) {
            const auto contact = app.contacts.find(uin);
            if (contact != app.contacts.end()) iterator->uid = contact->second.uid;
        }
        if (!name.empty()) iterator->name = name;
        iterator->type = type;
        iterator->lastActivity = std::max(iterator->lastActivity, time);
        if (!lastText.empty()) iterator->preview = lastText;
        if (app.selectedChat < 0) {
            app.selectedChat =
                static_cast<int>(std::distance(app.chats.begin(), iterator));
        }
        reorderChats(app);
        if (app.page == Page::Main) render(app);
    };
    app.api.onPinned = [&app](int order, int type, std::uint64_t uin,
                              const std::string &uid) {
        std::string resolvedUid = uid;
        if (uin == 0 && !resolvedUid.empty()) {
            const auto resolved = app.uidToUin.find(resolvedUid);
            if (resolved == app.uidToUin.end()) return;
            uin = resolved->second;
        }
        if (uin == 0) return;

        auto iterator = findChat(app, uin, type);
        if (iterator == app.chats.end()) {
            std::string name;
            const auto contact = app.contacts.find(uin);
            if (contact != app.contacts.end()) {
                name = contact->second.name;
                if (resolvedUid.empty()) resolvedUid = contact->second.uid;
            }
            if (name.empty()) {
                name = (type == 82 ? "群聊 " : "QQ ") + std::to_string(uin);
            }
            app.chats.push_back(ChatItem{
                uin, resolvedUid, name, avatarFor(app, uin, type),
                type, "", {}, 0, true, order});
            iterator = std::prev(app.chats.end());
        } else {
            iterator->pinned = true;
            iterator->pinnedRank = order;
            if (iterator->uid.empty()) iterator->uid = resolvedUid;
        }
        if (app.selectedChat < 0) {
            app.selectedChat =
                static_cast<int>(std::distance(app.chats.begin(), iterator));
        }
        reorderChats(app);
        if (app.page == Page::Main) render(app);
    };
    app.api.start();
    render(app);

    int x11Fd = ConnectionNumber(app.display);
    int eventFd = app.api.eventFd();
    bool running = true;
    while (running) {
        pollfd fds[2] = {
            {x11Fd, POLLIN, 0},
            {eventFd, POLLIN, 0},
        };
        if (::poll(fds, 2, -1) < 0) break;
        if (eventFd >= 0 && (fds[1].revents & POLLIN)) app.api.readEvents();
        while (XPending(app.display)) {
            XEvent event;
            XNextEvent(app.display, &event);
            // XIM also receives protocol events on its own window.
            if (XFilterEvent(&event, None)) continue;
            if (event.type == Expose && event.xexpose.count == 0) {
                render(app);
            } else if (event.type == MapNotify) {
                XSetInputFocus(app.display, app.window, RevertToParent,
                               CurrentTime);
                if (app.inputContext) XSetICFocus(app.inputContext);
            } else if (event.type == ButtonPress) {
                XSetInputFocus(app.display, app.window, RevertToParent,
                               CurrentTime);
                if (app.inputContext) XSetICFocus(app.inputContext);
                if (app.page == Page::Login) {
                    if (event.xbutton.x >= 140 && event.xbutton.x <= 280
                        && event.xbutton.y >= 458 && event.xbutton.y <= 496) {
                        app.api.refresh();
                    }
                } else if (event.xbutton.x < kSidebarWidth) {
                    constexpr int rowStart = 128;
                    constexpr int rowHeight = 82;
                    constexpr int visibleRows = 6;
                    if (event.xbutton.button == Button4) {
                        app.chatScroll = std::max(0, app.chatScroll - 1);
                        render(app);
                    } else if (event.xbutton.button == Button5) {
                        const int maximum = std::max(
                            0, static_cast<int>(app.chats.size()) - visibleRows);
                        app.chatScroll = std::min(maximum, app.chatScroll + 1);
                        render(app);
                    } else if (event.xbutton.button == Button1
                               && event.xbutton.y >= rowStart) {
                        const int row = (event.xbutton.y - rowStart) / rowHeight;
                        const int index = app.chatScroll + row;
                        if (row >= 0 && row < visibleRows
                            && index >= 0
                            && static_cast<std::size_t>(index) < app.chats.size()) {
                            app.selectedChat = index;
                            render(app);
                        }
                    }
                } else if (event.xbutton.button == Button1
                           && event.xbutton.x >= kMainWidth - 112
                           && event.xbutton.x <= kMainWidth - 28
                           && event.xbutton.y >= kMainHeight - 58
                           && event.xbutton.y <= kMainHeight - 16) {
                    if (!app.composer.empty() && app.selectedChat >= 0
                        && static_cast<std::size_t>(app.selectedChat)
                               < app.chats.size()) {
                        auto &chat = app.chats[app.selectedChat];
                        if ((chat.type == 166 && !chat.uid.empty())
                            || chat.type == 82) {
                            app.api.sendMessage(chat.uin, chat.uid,
                                                app.composer, chat.type);
                            app.composer.clear();
                        }
                    }
                    render(app);
                }
            } else if (event.type == FocusIn) {
                if (app.inputContext) XSetICFocus(app.inputContext);
            } else if (event.type == FocusOut) {
                if (app.inputContext) XUnsetICFocus(app.inputContext);
            } else if (event.type == SelectionRequest) {
                handleSelectionRequest(app, event.xselectionrequest);
            } else if (event.type == SelectionNotify) {
                if (event.xselection.requestor == app.window) {
                    Atom type = None;
                    int format = 0;
                    unsigned long count = 0;
                    unsigned long remaining = 0;
                    unsigned char *data = nullptr;
                    if (event.xselection.property != None
                        && XGetWindowProperty(
                               app.display, app.window,
                               event.xselection.property, 0,
                               1024 * 1024, False, AnyPropertyType, &type,
                               &format, &count, &remaining, &data)
                               == Success
                        && data) {
                        if (format == 8
                            && (type == app.utf8StringAtom
                                || type == XA_STRING)) {
                            app.composer.append(
                                reinterpret_cast<char *>(data), count);
                            app.composer.erase(
                                std::remove(app.composer.begin(),
                                            app.composer.end(), '\0'),
                                app.composer.end());
                            render(app);
                        }
                        XFree(data);
                        XDeleteProperty(app.display, app.window,
                                        event.xselection.property);
                    } else if (!app.clipboardPasteFallback) {
                        app.clipboardPasteFallback = true;
                        XConvertSelection(app.display, app.primaryAtom,
                                          app.utf8StringAtom,
                                          app.selectionProperty, app.window,
                                          CurrentTime);
                        XFlush(app.display);
                    }
                }
            } else if (event.type == KeyPress) {
                KeySym key = XLookupKeysym(&event.xkey, 0);
                const bool control =
                    (event.xkey.state & ControlMask) != 0;
                const bool alt = (event.xkey.state & Mod1Mask) != 0;
                if (app.page == Page::Main && control
                    && (key == XK_q || key == XK_Q)) {
                    running = false;
                } else if (app.page == Page::Main && control
                    && (key == XK_v || key == XK_V)) {
                    requestClipboardPaste(app);
                } else if (app.page == Page::Main && control
                           && (key == XK_c || key == XK_C)) {
                    copyComposerToClipboard(app);
                } else if (key == XK_Escape) {
                    if (app.page == Page::Main) {
                        app.composer.clear();
                        render(app);
                    } else {
                        running = false;
                    }
                } else if (app.page == Page::Main) {
                    if (key == XK_Return || key == XK_KP_Enter) {
                        if (!app.composer.empty() && app.selectedChat >= 0
                            && static_cast<std::size_t>(app.selectedChat)
                                   < app.chats.size()) {
                            auto &chat = app.chats[app.selectedChat];
                            if ((chat.type == 166 && !chat.uid.empty())
                                || chat.type == 82) {
                                app.api.sendMessage(chat.uin, chat.uid,
                                                    app.composer, chat.type);
                                app.composer.clear();
                            }
                        }
                        render(app);
                    } else if (key == XK_BackSpace) {
                        eraseLastUtf8(app.composer);
                        render(app);
                    } else if (!control && !alt) {
                        char text[256]{};
                        KeySym ignored = NoSymbol;
                        Status status = 0;
                        int length = app.inputContext
                            ? Xutf8LookupString(app.inputContext, &event.xkey,
                                                text, sizeof(text) - 1,
                                                &ignored, &status)
                            : XLookupString(&event.xkey, text,
                                            sizeof(text) - 1, &ignored,
                                            nullptr);
                        std::string dynamicText;
                        if (status == XBufferOverflow && length > 0) {
                            dynamicText.resize(static_cast<std::size_t>(length) + 1);
                            length = Xutf8LookupString(
                                app.inputContext, &event.xkey,
                                dynamicText.data(),
                                static_cast<int>(dynamicText.size()), &ignored,
                                &status);
                        }
                        const char *committed = dynamicText.empty()
                            ? text : dynamicText.data();
                        if (length > 0 && status != XBufferOverflow
                            && status != XLookupNone
                            && status != XLookupKeySym) {
                            app.composer.append(
                                committed, static_cast<std::size_t>(length));
                            render(app);
                        }
                    }
                }
            } else if (event.type == ClientMessage
                       && event.xclient.window == app.window
                       && event.xclient.message_type
                              == XInternAtom(app.display, "WM_PROTOCOLS", False)
                       && static_cast<Atom>(event.xclient.data.l[0])
                              == app.wmDeleteWindow) {
                running = false;
            }
        }
    }
    app.api.shutdown();
    if (app.qrImage) {
        app.qrImage->data = nullptr;
        XDestroyImage(app.qrImage);
    }
    for (auto &avatar : app.avatarStorage) {
        if (avatar && avatar->image) {
            avatar->image->data = nullptr;
            XDestroyImage(avatar->image);
            avatar->image = nullptr;
        }
    }
    for (const auto &[side, mask] : app.avatarMasks) {
        (void)side;
        XFreePixmap(app.display, mask);
    }
    if (app.emojiTitleFont) XftFontClose(app.display, app.emojiTitleFont);
    if (app.emojiBodyFont) XftFontClose(app.display, app.emojiBodyFont);
    if (app.inputContext) XDestroyIC(app.inputContext);
    if (app.inputMethod) XCloseIM(app.inputMethod);
    XftDrawDestroy(app.textDraw);
    XFreeGC(app.display, app.gc);
    XDestroyWindow(app.display, app.window);
    XCloseDisplay(app.display);
    return 0;
}
