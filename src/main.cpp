#include "qqloginapi.h"
#include "qqavatar.h"
#include "qqsign.h"
#include "ui/chat_history.h"
#include "ui/image_loader.h"
#include "ui/photo_viewer.h"
#include "ui/x11composer.h"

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
#include <cerrno>
#include <chrono>
#include <clocale>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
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
constexpr int kComposerLeft = kSidebarWidth + 28;
constexpr int kComposerWidth = kMainWidth - kSidebarWidth - 154;
constexpr int kComposerBottom = kMainHeight - 16;
constexpr int kPhotoCardSide = 136;
constexpr int kQuoteHeight = 54;
// Leave room under the application's 100 MiB budget for image caches and I/O.
constexpr std::size_t kMessageCacheBytes = 48 * 1024 * 1024;
constexpr qq::ui::ComposerBox kSendButton{kMainWidth - 112, kMainHeight - 58, 84, 42};
constexpr unsigned long kBackground = 0x17212b;
constexpr unsigned long kPanel = 0x242f3d;
constexpr unsigned long kAccent = 0x2aabee;
constexpr unsigned long kText = 0xf5f5f5;
constexpr unsigned long kMuted = 0xaeb9c4;
constexpr unsigned long kMainBackground = 0x0e1621;
constexpr unsigned long kMainPanel = 0x17212b;
constexpr unsigned long kDivider = 0x101a24;
constexpr unsigned long kPhotoBackdrop = 0x090f16;

enum class Page
{
    Login,
    Main,
};

struct AvatarImage
{
    std::vector<std::uint32_t> pixels;
    XImage *image = nullptr;

    ~AvatarImage()
    {
        if (image) {
            image->data = nullptr;
            XDestroyImage(image);
        }
    }
};

struct MediaImage : AvatarImage
{
    int width = 0;
    int height = 0;
};

template <typename Image, std::size_t Limit>
struct ImageCache
{
    using Clock = std::chrono::steady_clock;
    struct Entry
    {
        std::unique_ptr<Image> image;
        Clock::time_point retryAt = Clock::time_point::max();
    };

    Image *get(std::uint64_t id) const
    {
        const auto found = images.find(id);
        return found == images.end() ? nullptr : found->second.image.get();
    }

    void store(std::uint64_t id, std::unique_ptr<Image> image, bool retry = false)
    {
        const auto retryAt = !image && retry ? Clock::now() + std::chrono::seconds(30)
                                            : Clock::time_point::max();
        if (!images.insert_or_assign(id, Entry{std::move(image), retryAt}).second) return;
        order.push_back(id);
        if (order.size() > Limit) {
            images.erase(order.front());
            order.pop_front();
        }
    }

    std::unordered_map<std::uint64_t, Entry> images;
    std::deque<std::uint64_t> order;
};

using ImageLoader = qq::ui::ImageLoader;
using ImageKind = ImageLoader::Kind;
using ChatHistory = qq::ui::ChatHistory;
using Clock = std::chrono::steady_clock;
using qq::MediaKind;

struct ChatItem
{
    std::uint64_t uin = 0;
    std::string uid;
    std::string name;
    int type = 166;
    std::string preview;
    struct Message
    {
        bool outgoing = false;
        std::uint64_t fromUin = 0;
        std::string senderName;
        std::string text;
        std::int64_t time = 0;
        MediaKind mediaKind = MediaKind::NoMedia;
        std::uint64_t mediaId = 0;
        std::string mediaUrl;
        bool mediaOnly = false;
        std::uint64_t sequence = 0;
        std::vector<qq::FaceSpan> faces;
        std::optional<qq::ReplyQuote> reply;
        std::size_t storageSize() const
        {
            return 2 * sizeof(Message) + senderName.capacity()
                + text.capacity() + mediaUrl.capacity()
                + faces.capacity() * sizeof(qq::FaceSpan)
                + (reply ? reply->text.capacity() : 0);
        }
    };
    std::vector<Message> messages;
    std::int64_t lastActivity = 0;
    bool pinned = false;
    int pinnedRank = 0;
    std::string draft;
    std::uint64_t lastSequence = 0;
    ChatHistory history;
    bool historyLimitReached = false;
};

struct App
{
    Display *display = nullptr;
    Window window{};
    Drawable canvas{};
    Pixmap mainBuffer{};
    GC gc{};
    Visual *visual = nullptr;
    Colormap colormap{};
    XftDraw *textDraw = nullptr;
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
    ImageCache<AvatarImage, 128> userAvatars;
    ImageCache<AvatarImage, 128> groupAvatars;
    ImageCache<MediaImage, 96> thumbnails;
    struct PhotoCard
    {
        qq::ui::ComposerBox bounds;
        std::uint64_t id;
        std::string url;
    };
    std::vector<PhotoCard> photoCards;
    qq::ui::PhotoClick photoClick;
    struct PhotoViewer
    {
        enum class State { Loading, Ready, Failed };
        Window window = None;
        Pixmap buffer = None;
        int width;
        int height;
        std::uint64_t id;
        std::string url;
        State state;
        std::unique_ptr<MediaImage> image;
    };
    std::optional<PhotoViewer> photoViewer;
    std::unordered_map<std::uint32_t, std::unique_ptr<AvatarImage>> faces;
    std::uint64_t nextMediaId = 0;
    std::size_t messageBytes = 0;
    Clock::time_point nextAvatarRetry = Clock::time_point::max();
    std::unordered_map<int, Pixmap> avatarMasks;
    ImageLoader assetLoader{[](ImageLoader::Key key, const std::string &url) {
        if (key.kind == ImageKind::Thumbnail) return qq::avatar::fetchMediaPng(url);
        if (key.kind == ImageKind::Preview) return qq::avatar::fetchMediaPng(url, true);
        if (key.kind == ImageKind::GroupAvatar) return qq::avatar::fetchGroupPng(key.id);
        return qq::avatar::fetchPng(key.id);
    }};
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
    qq::ui::X11Composer composer;
    std::string title = "QQ 客户端扫码登录";
    std::string status = "正在加载客户端二维码…";
    std::string accountUin;
    std::uint64_t selfUin = 0;
    std::string deviceName;
    Atom wmDeleteWindow = None;
    Page page = Page::Login;
    bool mainDirty = false;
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

AvatarImage *avatarFor(App &app, std::uint64_t uin, int type, bool sender = false)
{
    const auto &avatars = type == 82 ? app.groupAvatars : app.userAvatars;
    const auto cached = avatars.images.find(uin);
    if (cached != avatars.images.end() && cached->second.image) {
        return cached->second.image.get();
    }
    if (uin == 0) return nullptr;
    if (cached == avatars.images.end() || cached->second.retryAt <= Clock::now()) {
        app.assetLoader.request(
            {type == 82 ? ImageKind::GroupAvatar : ImageKind::UserAvatar, uin}, {},
            sender ? ImageLoader::Priority::VisibleSender : ImageLoader::Priority::Normal);
    } else {
        app.nextAvatarRetry = std::min(app.nextAvatarRetry, cached->second.retryAt);
    }
    return nullptr;
}

void ensureHistoryLoaded(App &app, std::size_t index,
                         ChatHistory::Trigger trigger = ChatHistory::Trigger::Automatic)
{
    if (index >= app.chats.size()) return;
    auto &chat = app.chats[index];
    std::optional<qq::HistoryCursor> initial;
    if (chat.type == 82 && chat.lastSequence != 0) initial = {chat.lastSequence, 0};
    if (chat.type == 166 && !chat.uid.empty()) initial = qq::HistoryCursor{};
    if (const auto cursor = chat.history.begin(trigger, initial)) {
        app.api.loadHistory(chat.uin, chat.uid, chat.type, *cursor);
    }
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

int textWidth(App &app, XftFont *font, const std::string &text)
{
    XftFont *emojiFont =
        font == app.titleFont ? app.emojiTitleFont : app.emojiBodyFont;
    if (!emojiFont || text.empty()) {
        XGlyphInfo extents{};
        XftTextExtentsUtf8(app.display, font,
                           reinterpret_cast<const FcChar8 *>(text.c_str()),
                           static_cast<int>(text.size()), &extents);
        return extents.xOff;
    }
    int width = 0;
    std::size_t offset = 0;
    std::size_t runStart = 0;
    bool runEmoji = false;
    bool first = true;
    const auto flush = [&](std::size_t end) {
        if (end <= runStart) return;
        XftFont *runFont = runEmoji ? emojiFont : font;
        XGlyphInfo extents{};
        XftTextExtentsUtf8(
            app.display, runFont,
            reinterpret_cast<const FcChar8 *>(text.data() + runStart),
            static_cast<int>(end - runStart), &extents);
        width += extents.xOff;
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
    return width;
}

AvatarImage *faceFor(App &app, std::uint32_t id);

struct MessageRun
{
    std::string text;
    AvatarImage *face = nullptr;
    int width = 0;
};

using MessageLine = std::vector<MessageRun>;
constexpr int kFaceSide = 18;

std::vector<MessageLine> wrapMessageText(App &app, const ChatItem::Message &message,
                                         int maximumWidth)
{
    std::vector<MessageLine> lines(1);
    int lineWidth = 0;
    std::size_t nextFace = 0;
    std::size_t offset = 0;
    const auto &text = message.text;
    while (offset < text.size()) {
        const std::size_t start = offset;
        while (nextFace < message.faces.size() && message.faces[nextFace].offset < start) {
            ++nextFace;
        }
        if (nextFace < message.faces.size() && message.faces[nextFace].offset == start
            && std::string_view(text).substr(start).starts_with(qq::facePlaceholder)) {
            if (auto *face = faceFor(app, message.faces[nextFace].id)) {
                if (lineWidth + kFaceSide > maximumWidth && lineWidth != 0) {
                    lines.emplace_back();
                    lineWidth = 0;
                }
                lines.back().push_back({{}, face, kFaceSide});
                lineWidth += kFaceSide;
                offset += qq::facePlaceholder.size();
                ++nextFace;
                continue;
            }
            ++nextFace;
        }
        const std::uint32_t character = decodeUtf8(text, offset);
        if (character == '\n') {
            lines.emplace_back();
            lineWidth = 0;
            continue;
        }
        auto piece = text.substr(start, offset - start);
        auto &line = lines.back();
        if (!line.empty() && !line.back().face) {
            const auto combined = line.back().text + piece;
            const auto width = textWidth(app, app.bodyFont, combined);
            if (lineWidth - line.back().width + width <= maximumWidth) {
                lineWidth += width - line.back().width;
                line.back() = {combined, nullptr, width};
                continue;
            }
            lines.emplace_back();
            lineWidth = 0;
        }
        const auto width = textWidth(app, app.bodyFont, piece);
        if (lineWidth != 0 && lineWidth + width > maximumWidth) {
            lines.emplace_back();
            lineWidth = 0;
        }
        lines.back().push_back({std::move(piece), nullptr, width});
        lineWidth += width;
    }
    return lines;
}

std::string fitQuoteLine(App &app, const std::string &text, int width)
{
    if (textWidth(app, app.bodyFont, text) <= width) return text;
    std::size_t previous = 0;
    for (std::size_t offset = 0; offset < text.size();) {
        decodeUtf8(text, offset);
        const auto candidate = text.substr(0, offset) + "…";
        if (textWidth(app, app.bodyFont, candidate) > width) return text.substr(0, previous) + "…";
        previous = offset;
    }
    return text;
}

std::string quotedSender(const App &app, const ChatItem &chat, const qq::ReplyQuote &reply)
{
    if (!reply.sender) return "引用消息";
    if (reply.sender == app.selfUin) return "我";
    if (reply.sequence) {
        const auto quoted = std::find_if(chat.messages.rbegin(), chat.messages.rend(),
            [&](const auto &message) {
                return message.sequence == reply.sequence && message.fromUin == reply.sender
                    && !message.senderName.empty();
            });
        if (quoted != chat.messages.rend()) return quoted->senderName;
    }
    const auto contact = app.contacts.find(reply.sender);
    if (contact != app.contacts.end() && !contact->second.name.empty()) return contact->second.name;
    if (chat.type == 166 && chat.uin == reply.sender) return chat.name;
    return "QQ " + std::to_string(reply.sender);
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
    XFillRectangle(app.display, app.canvas, app.gc,
                   x + radius, y, width - radius * 2, height);
    XFillRectangle(app.display, app.canvas, app.gc,
                   x, y + radius, width, height - radius * 2);
    XFillArc(app.display, app.canvas, app.gc, x, y,
             radius * 2, radius * 2, 90 * 64, 90 * 64);
    XFillArc(app.display, app.canvas, app.gc, x + width - radius * 2, y,
             radius * 2, radius * 2, 0, 90 * 64);
    XFillArc(app.display, app.canvas, app.gc, x, y + height - radius * 2,
             radius * 2, radius * 2, 180 * 64, 90 * 64);
    XFillArc(app.display, app.canvas, app.gc,
             x + width - radius * 2, y + height - radius * 2,
             radius * 2, radius * 2, 270 * 64, 90 * 64);
}

void fillCircle(App &app, int centerX, int centerY, int radius,
                unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XFillArc(app.display, app.canvas, app.gc,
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

std::unique_ptr<AvatarImage> makeAvatar(
    App &app, const std::vector<std::uint8_t> &encoded, int side = 104)
{
    if (encoded.empty()) return nullptr;
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, encoded.data(), encoded.size())) {
        return nullptr;
    }
    if (image.width > 1024 || image.height > 1024) {
        png_image_free(&image);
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
                (static_cast<std::uint32_t>(rgba[source + 3]) << 24)
                | (red << 16) | (green << 8) | blue;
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
    return result;
}

AvatarImage *faceFor(App &app, std::uint32_t id)
{
    if (id > 4095) return nullptr;
    const auto [entry, inserted] = app.faces.try_emplace(id);
    if (!inserted) return entry->second.get();
    static const auto directory = [] {
        std::error_code error;
        const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
        return error ? std::filesystem::path{} : executable.parent_path() / "qq-faces";
    }();
    if (directory.empty()) return nullptr;
    const auto path = directory / (std::to_string(id) + ".png");
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > 64 * 1024) return nullptr;
    std::ifstream file(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (file.read(reinterpret_cast<char *>(bytes.data()), bytes.size())) {
        entry->second = makeAvatar(app, bytes, kFaceSide);
    }
    return entry->second.get();
}

void drawFace(App &app, const AvatarImage &face, int x, int y, unsigned long background)
{
    const auto bg = static_cast<std::uint32_t>(background);
    std::array<std::uint32_t, kFaceSide * kFaceSide> blended{};
    for (std::size_t i = 0; i < blended.size(); ++i) {
        const auto foreground = face.pixels[i];
        const auto factor = foreground >> 24;
        const auto rest = 255 - factor;
        for (const unsigned shift : {0, 8, 16}) {
            const auto value = (((foreground >> shift) & 255) * factor
                                + ((bg >> shift) & 255) * rest + 127) / 255;
            blended[i] |= value << shift;
        }
    }
    XImage image = *face.image;
    image.data = reinterpret_cast<char *>(blended.data());
    XPutImage(app.display, app.canvas, app.gc, &image, 0, 0, x, y, kFaceSide, kFaceSide);
}

std::unique_ptr<MediaImage> makeMediaImage(
    App &app, const std::vector<std::uint8_t> &encoded,
    int maximumWidth = 300, int maximumHeight = 190)
{
    if (encoded.empty()) return nullptr;
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, encoded.data(), encoded.size())) {
        return nullptr;
    }
    if (static_cast<std::uint64_t>(image.width) * image.height > 4 * 1024 * 1024) {
        png_image_free(&image);
        return nullptr;
    }
    image.format = PNG_FORMAT_RGBA;
    std::vector<std::uint8_t> rgba(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, nullptr, rgba.data(), 0, nullptr)) {
        png_image_free(&image);
        return nullptr;
    }

    const auto [width, height] =
        qq::ui::fitPhoto(image.width, image.height, maximumWidth, maximumHeight);
    auto result = std::make_unique<MediaImage>();
    result->width = width;
    result->height = height;
    result->pixels.assign(static_cast<std::size_t>(width) * height, 0xffffffU);
    for (int y = 0; y < height; ++y) {
        const int sourceY = y * static_cast<int>(image.height) / height;
        for (int x = 0; x < width; ++x) {
            const int sourceX = x * static_cast<int>(image.width) / width;
            const std::size_t source =
                (static_cast<std::size_t>(sourceY) * image.width + sourceX) * 4;
            const auto alpha = static_cast<std::uint32_t>(rgba[source + 3]);
            std::uint32_t pixel = 0;
            for (unsigned channel = 0; channel < 3; ++channel) {
                const unsigned shift = (2 - channel) * 8;
                const auto background = (kPhotoBackdrop >> shift) & 255;
                const auto color = (rgba[source + channel] * alpha
                                    + background * (255 - alpha) + 127) / 255;
                pixel |= static_cast<std::uint32_t>(color) << shift;
            }
            result->pixels[static_cast<std::size_t>(y) * width + x] = pixel;
        }
    }
    result->image = XCreateImage(
        app.display, app.visual, DefaultDepth(app.display, 0), ZPixmap, 0,
        reinterpret_cast<char *>(result->pixels.data()), width, height, 32, 0);
    if (!result->image) {
        png_image_free(&image);
        return nullptr;
    }
    result->image->red_mask = 0xff0000;
    result->image->green_mask = 0xff00;
    result->image->blue_mask = 0xff;
    png_image_free(&image);
    return result;
}

void drawFittedPhoto(App &app, const MediaImage &image, const qq::ui::ComposerBox &box)
{
    const auto [width, height] =
        qq::ui::fitPhoto(image.width, image.height, box.width, box.height);
    if (width == 0 || height == 0) return;
    const int x = box.x + (box.width - width) / 2;
    const int y = box.y + (box.height - height) / 2;
    if (width == image.width && height == image.height) {
        XPutImage(app.display, app.canvas, app.gc, image.image, 0, 0, x, y, width, height);
        return;
    }
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(width) * height);
    for (int row = 0; row < height; ++row) {
        const int sourceY = row * image.height / height;
        for (int col = 0; col < width; ++col) {
            const int sourceX = col * image.width / width;
            pixels[static_cast<std::size_t>(row) * width + col] =
                image.pixels[static_cast<std::size_t>(sourceY) * image.width + sourceX];
        }
    }
    XImage scaled = *image.image;
    scaled.width = width;
    scaled.height = height;
    scaled.bytes_per_line = width * sizeof(std::uint32_t);
    scaled.data = reinterpret_cast<char *>(pixels.data());
    XPutImage(app.display, app.canvas, app.gc, &scaled, 0, 0, x, y, width, height);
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
        XPutImage(app.display, app.canvas, app.gc, scaledImage,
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
        std::size_t length = 0;
        decodeUtf8(fallback, length);
        initial = fallback.substr(0, length);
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
    XFillRectangle(app.display, app.canvas, app.gc, 0, 0, kLoginWidth, kLoginHeight);

    XSetForeground(app.display, app.gc, rgb(kPanel));
    XFillRectangle(app.display, app.canvas, app.gc, 36, 84, 348, 352);
    drawCenteredText(app, app.titleFont, app.textColor, 52, app.title);

    if (app.qrImage) {
        XSetForeground(app.display, app.gc, 0xffffff);
        XFillRectangle(app.display, app.canvas, app.gc, 60, 100, 300, 300);
        XPutImage(app.display, app.canvas, app.gc, app.qrImage,
                  0, 0, 60, 100, 300, 300);
    } else {
        drawCenteredText(app, app.bodyFont, app.mutedColor, 255, "正在加载二维码…");
    }

    drawCenteredText(app, app.bodyFont, app.mutedColor, 428, app.status);

    XSetForeground(app.display, app.gc, rgb(kAccent));
    XFillRectangle(app.display, app.canvas, app.gc, 140, 458, 140, 38);
    drawCenteredText(app, app.bodyFont, app.buttonColor, 483, "刷新二维码");
    XFlush(app.display);
}

void renderMain(App &app)
{
    app.photoCards.clear();
    app.nextAvatarRetry = Clock::time_point::max();
    XSetForeground(app.display, app.gc, rgb(kMainBackground));
    XFillRectangle(app.display, app.canvas, app.gc, 0, 0, kMainWidth, kMainHeight);

    XSetForeground(app.display, app.gc, rgb(kMainPanel));
    XFillRectangle(app.display, app.canvas, app.gc, 0, 0, kSidebarWidth, kMainHeight);
    XSetForeground(app.display, app.gc, rgb(kDivider));
    XFillRectangle(app.display, app.canvas, app.gc,
                   kSidebarWidth - 1, 0, 1, kMainHeight);

    auto *selfAvatar = avatarFor(app, app.selfUin, 166);
    drawAvatar(app, selfAvatar, 34, 31, 20, "Q");
    drawText(app, app.titleFont, app.textColor, 64, 36, "消息");

    fillRoundedRect(app, 16, 76, kSidebarWidth - 32, 40, 20, kPanel);
    drawText(app, app.bodyFont, app.mutedColor, 36, 102, "搜索");
    XSetForeground(app.display, app.gc, rgb(kMuted));
    XDrawLine(app.display, app.canvas, app.gc, 24, 116, kSidebarWidth - 24, 116);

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
                XFillRectangle(app.display, app.canvas, app.gc, 8, y + 16, 3, 50);
            }
            const auto &chat = app.chats[index];
            drawAvatar(app, avatarFor(app, chat.uin, chat.type), 52, y + 41, 25, chat.name);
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
            XDrawLine(app.display, app.canvas, app.gc,
                      92, y + rowHeight - 1, kSidebarWidth - 16,
                      y + rowHeight - 1);
        }
    }

    XSetForeground(app.display, app.gc, rgb(kMainPanel));
    XFillRectangle(app.display, app.canvas, app.gc,
                   kSidebarWidth, 0, kMainWidth - kSidebarWidth, 64);
    XSetForeground(app.display, app.gc, rgb(kDivider));
    XFillRectangle(app.display, app.canvas, app.gc,
                   kSidebarWidth, 63, kMainWidth - kSidebarWidth, 1);
    ChatItem *selected =
        app.selectedChat >= 0
                && static_cast<std::size_t>(app.selectedChat) < app.chats.size()
            ? &app.chats[app.selectedChat]
            : nullptr;
    const bool historyFailed = selected && selected->history.state == ChatHistory::State::Failed;
    constexpr const char *historyRetry = "历史消息加载失败，向上滚动或点击会话重试";
    drawText(app, app.titleFont, app.textColor, kSidebarWidth + 28, 37,
             selected ? selected->name : "会话");
    drawText(app, app.bodyFont, app.mutedColor, kSidebarWidth + 28, 56,
             historyFailed && !selected->messages.empty() ? historyRetry
             : selected ? "QQ号 " + std::to_string(selected->uin) : app.syncMessage);

    if (selected) {
        if (selected->messages.empty()) {
            const int centerX = kSidebarWidth + (kMainWidth - kSidebarWidth) / 2;
            const int centerY = 280;
            drawAvatar(app, avatarFor(app, selected->uin, selected->type),
                       centerX, centerY, 52, selected->name);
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
            const char *historyStatus = "等待会话同步后加载历史消息";
            switch (selected->history.state) {
            case ChatHistory::State::Waiting: break;
            case ChatHistory::State::Loading: historyStatus = "正在加载历史消息…"; break;
            case ChatHistory::State::Ready: historyStatus = "向上滚动加载更早的消息"; break;
            case ChatHistory::State::Exhausted: historyStatus = "暂无消息"; break;
            case ChatHistory::State::Failed: historyStatus = historyRetry; break;
            case ChatHistory::State::Limited: historyStatus = "已达到本次运行的历史缓存上限"; break;
            }
            drawText(app, app.bodyFont, app.mutedColor,
                     centerX - textWidth(app, app.bodyFont, historyStatus) / 2,
                     centerY + 138, historyStatus);
        } else {
            struct BubbleLayout
            {
                const ChatItem::Message *message = nullptr;
                MediaImage *media = nullptr;
                bool photo = false;
                std::vector<MessageLine> lines;
                std::string sender;
                int width = 0;
                int height = 0;
            };
            const int composerHeight =
                app.composer.preferredHeight(kComposerWidth);
            const int messageBottom =
                kComposerBottom - composerHeight - 28;
            const int availableHeight = messageBottom - 112;
            std::vector<BubbleLayout> bubbles;
            int usedHeight = 0;
            const auto messageEnd =
                selected->messages.begin() + selected->history.end(selected->messages.size());
            for (auto iterator = messageEnd;
                 iterator != selected->messages.begin();) {
                --iterator;
                BubbleLayout bubble;
                bubble.message = &*iterator;
                bubble.photo = iterator->mediaKind == MediaKind::Image;
                bubble.media = app.thumbnails.get(iterator->mediaId);
                const bool visual = bubble.photo || bubble.media;
                if (!iterator->text.empty() && (!visual || !iterator->mediaOnly)) {
                    bubble.lines = wrapMessageText(app, *iterator, 390);
                }
                if (!iterator->outgoing) {
                    bubble.sender = iterator->senderName;
                    if (bubble.sender.empty()) {
                        const auto contact =
                            app.contacts.find(iterator->fromUin);
                        bubble.sender = contact == app.contacts.end()
                            ? "群成员" : contact->second.name;
                    }
                }
                int maximumLineWidth =
                    bubble.photo ? kPhotoCardSide - 16 : bubble.media ? bubble.media->width : 0;
                if (iterator->reply) {
                    const auto &quote = *iterator->reply;
                    const auto previewWidth = textWidth(app, app.bodyFont, quote.text);
                    maximumLineWidth = std::max(maximumLineWidth,
                                                std::clamp(previewWidth + 14, 150, 390));
                }
                for (const auto &line : bubble.lines) {
                    int lineWidth = 0;
                    for (const auto &run : line) lineWidth += run.width;
                    maximumLineWidth = std::max(maximumLineWidth, lineWidth);
                }
                bubble.width =
                    std::clamp(maximumLineWidth + 32, 120, 430);
                const int mediaHeight =
                    (bubble.photo ? kPhotoCardSide : bubble.media ? bubble.media->height : 0)
                    + (visual ? 16 : 0);
                bubble.height = static_cast<int>(bubble.lines.size()) * 20
                    + (bubble.lines.empty() ? 0 : visual ? 10 : 20)
                    + mediaHeight + (iterator->reply ? kQuoteHeight : 0)
                    + (bubble.sender.empty() ? 0 : 18);
                const int consumed = bubble.height + 10;
                if (!bubbles.empty()
                    && usedHeight + consumed > availableHeight) {
                    break;
                }
                usedHeight += consumed;
                bubbles.push_back(std::move(bubble));
                if (consumed > availableHeight) break;
            }
            selected->history.firstVisible = static_cast<std::size_t>(
                messageEnd - selected->messages.begin()) - bubbles.size();
            std::reverse(bubbles.begin(), bubbles.end());

            if (selected->history.firstVisible <= 2) {
                const char *status = nullptr;
                switch (selected->history.state) {
                case ChatHistory::State::Loading: status = "正在加载更早的消息…"; break;
                case ChatHistory::State::Exhausted: status = "没有更早的消息"; break;
                case ChatHistory::State::Limited: status = "已达到本次运行的历史缓存上限"; break;
                default: break;
                }
                if (status) {
                    drawText(app, app.bodyFont, app.mutedColor,
                             (kSidebarWidth + kMainWidth
                              - textWidth(app, app.bodyFont, status)) / 2, 92, status);
                }
            }
            int y = 112;
            for (const auto &bubble : bubbles) {
                const auto &message = *bubble.message;
                if (message.mediaId != 0 && !app.thumbnails.images.contains(message.mediaId)) {
                    app.assetLoader.request({ImageKind::Thumbnail, message.mediaId},
                                            message.mediaUrl);
                }
                const bool incoming = !message.outgoing;
                const int senderHeight = bubble.sender.empty() ? 0 : 18;
                const int bodyHeight = bubble.height - senderHeight;
                const int bubbleX = incoming
                    ? kSidebarWidth + 52
                    : kMainWidth - 52 - bubble.width;
                const int bubbleY = y + senderHeight;
                if (incoming) {
                    AvatarImage *avatar =
                        avatarFor(app, message.fromUin, 166, selected->type == 82);
                    drawAvatar(app, avatar, kSidebarWidth + 24,
                               bubbleY + 24, 18,
                               bubble.sender.empty() ? "Q" : bubble.sender);
                    if (!bubble.sender.empty()) {
                        drawText(app, app.bodyFont, app.mutedColor,
                                 bubbleX, y + 14, bubble.sender);
                    }
                } else {
                    drawAvatar(app, selfAvatar, kMainWidth - 24,
                               bubbleY + 24, 18, "我");
                }
                const auto bubbleColor = incoming ? kMainPanel : kAccent;
                fillRoundedRect(app, bubbleX, bubbleY, bubble.width,
                                bodyHeight, 14, bubbleColor);
                const int contentY = bubbleY + (message.reply ? kQuoteHeight : 0);
                if (message.reply) {
                    const auto &quote = *message.reply;
                    const int quoteX = bubbleX + 8;
                    const int quoteY = bubbleY + 8;
                    fillRoundedRect(app, quoteX, quoteY, bubble.width - 16,
                                    41, 7, incoming ? 0x223343 : 0x2179a5);
                    fillRoundedRect(app, quoteX + 3, quoteY + 4, 3, 33, 1,
                                    incoming ? kAccent : kText);
                    const auto name = quotedSender(app, *selected, quote);
                    const auto preview = quote.text.empty() ? "原消息内容不可用" : quote.text;
                    drawText(app, app.bodyFont, app.buttonColor, quoteX + 12, quoteY + 16,
                             fitQuoteLine(app, name, bubble.width - 36));
                    drawText(app, app.bodyFont, incoming ? app.mutedColor : app.buttonColor,
                             quoteX + 12, quoteY + 35,
                             fitQuoteLine(app, preview, bubble.width - 36));
                }
                if (bubble.photo) {
                    const int x = bubbleX + 8;
                    const int photoY = contentY + 8;
                    const qq::ui::ComposerBox card{x, photoY, kPhotoCardSide, kPhotoCardSide};
                    fillRoundedRect(app, x, photoY, kPhotoCardSide, kPhotoCardSide, 10,
                                    bubble.media ? kPhotoBackdrop : 0x253443);
                    const int centerX = x + kPhotoCardSide / 2;
                    const int centerY = photoY + kPhotoCardSide / 2;
                    if (bubble.media) {
                        drawFittedPhoto(app, *bubble.media,
                            {card.x + 3, card.y + 3, card.width - 6, card.height - 6});
                    } else {
                        fillCircle(app, centerX, centerY, 20, 0x344859);
                        XSetForeground(app.display, app.gc, rgb(message.mediaId ? kText : kMuted));
                        XDrawLine(app.display, app.canvas, app.gc, centerX, centerY - 8,
                                  centerX, centerY + 6);
                        XDrawLine(app.display, app.canvas, app.gc, centerX - 5, centerY + 1,
                                  centerX, centerY + 6);
                        XDrawLine(app.display, app.canvas, app.gc, centerX, centerY + 6,
                                  centerX + 5, centerY + 1);
                        const bool failed = !message.mediaId
                            || app.thumbnails.images.contains(message.mediaId);
                        const std::string hint = !message.mediaId ? "图片不可用"
                            : failed ? "双击重试" : "正在加载…";
                        drawText(app, app.bodyFont, app.mutedColor,
                                 centerX - textWidth(app, app.bodyFont, hint) / 2,
                                 centerY + 43, hint);
                    }
                    if (message.mediaId && photoY < messageBottom) {
                        app.photoCards.push_back({
                            {x, photoY, kPhotoCardSide,
                             std::min(kPhotoCardSide, messageBottom - photoY)},
                            message.mediaId, message.mediaUrl});
                    }
                } else if (bubble.media && bubble.media->image) {
                    XPutImage(app.display, app.canvas, app.gc,
                              bubble.media->image, 0, 0,
                              bubbleX + 8, contentY + 8,
                              bubble.media->width, bubble.media->height);
                    if (message.mediaKind == MediaKind::Video) {
                        const int centerX =
                            bubbleX + 8 + bubble.media->width / 2;
                        const int centerY =
                            contentY + 8 + bubble.media->height / 2;
                        XPoint triangle[] = {
                            {static_cast<short>(centerX - 8),
                             static_cast<short>(centerY - 12)},
                            {static_cast<short>(centerX - 8),
                             static_cast<short>(centerY + 12)},
                            {static_cast<short>(centerX + 12),
                             static_cast<short>(centerY)},
                        };
                        XSetForeground(app.display, app.gc, 0xffffff);
                        XFillPolygon(app.display, app.canvas, app.gc,
                                     triangle, 3, Convex, CoordModeOrigin);
                    }
                }
                int textY = contentY + (bubble.photo ? kPhotoCardSide + 34
                                       : bubble.media ? bubble.media->height + 34 : 24);
                for (const auto &line : bubble.lines) {
                    int textX = bubbleX + 16;
                    for (const auto &run : line) {
                        if (run.face) drawFace(app, *run.face, textX, textY - 15, bubbleColor);
                        else drawText(app, app.bodyFont,
                                      incoming ? app.textColor : app.buttonColor,
                                      textX, textY, run.text);
                        textX += run.width;
                    }
                    textY += 20;
                }
                y += bubble.height + 10;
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

    const int composerHeight = app.composer.preferredHeight(kComposerWidth);
    const qq::ui::ComposerBox box{kComposerLeft, kComposerBottom - composerHeight,
                                  kComposerWidth, composerHeight};
    XSetForeground(app.display, app.gc, rgb(kDivider));
    XFillRectangle(app.display, app.canvas, app.gc,
                   kSidebarWidth, box.y - 16,
                   kMainWidth - kSidebarWidth, 1);
    fillRoundedRect(app, box.x, box.y, box.width, box.height, 14,
                    app.composer.focused() ? 0x1b2936 : kMainPanel);
    const auto &send = kSendButton;
    fillRoundedRect(app, send.x, send.y, send.width, send.height, 21,
                    selected && !app.composer.text().empty() ? kAccent : kPanel);
    drawText(app, app.bodyFont, app.buttonColor, send.x + 20, send.y + 26, "发送");
    app.composer.draw(box, app.canvas, app.textDraw, app.gc, app.textColor, app.mutedColor);
    XCopyArea(app.display, app.canvas, app.window, app.gc,
              0, 0, kMainWidth, kMainHeight, 0, 0);
    XFlush(app.display);
}

qq::ui::ComposerBox photoCloseBox(const App::PhotoViewer &viewer)
{
    return {viewer.width - 60, 12, 44, 44};
}

qq::ui::ComposerBox photoRetryBox(const App::PhotoViewer &viewer)
{
    return {viewer.width / 2 - 56, viewer.height / 2 + 30, 112, 36};
}

void closePhotoViewer(App &app, bool destroyWindow = true)
{
    if (!app.photoViewer) return;
    auto &viewer = *app.photoViewer;
    if (viewer.buffer) XFreePixmap(app.display, viewer.buffer);
    if (destroyWindow) XDestroyWindow(app.display, viewer.window);
    app.photoViewer.reset();
}

void drawPhotoViewer(App &app)
{
    if (!app.photoViewer) return;
    auto &viewer = *app.photoViewer;
    if (!viewer.buffer) {
        viewer.buffer = XCreatePixmap(app.display, viewer.window, viewer.width, viewer.height,
                                      DefaultDepth(app.display, DefaultScreen(app.display)));
    }
    const Drawable savedCanvas = app.canvas;
    app.canvas = viewer.buffer;
    XftDrawChange(app.textDraw, app.canvas);
    XSetForeground(app.display, app.gc, rgb(kPhotoBackdrop));
    XFillRectangle(app.display, app.canvas, app.gc, 0, 0, viewer.width, viewer.height);
    drawText(app, app.titleFont, app.textColor, 24, 40, "图片预览");
    const auto close = photoCloseBox(viewer);
    const int x = close.x + 22;
    const int y = close.y + 22;
    fillCircle(app, x, y, 20, kPanel);
    XSetForeground(app.display, app.gc, rgb(kText));
    XDrawLine(app.display, app.canvas, app.gc, x - 6, y - 6, x + 6, y + 6);
    XDrawLine(app.display, app.canvas, app.gc, x - 6, y + 6, x + 6, y - 6);
    const int centerX = viewer.width / 2;
    const int centerY = viewer.height / 2;
    const auto *image = viewer.image ? viewer.image.get() : app.thumbnails.get(viewer.id);
    if (image && viewer.state != App::PhotoViewer::State::Loading) {
        drawFittedPhoto(app, *image, {24, 64, viewer.width - 48, viewer.height - 112});
        if (!viewer.image) {
            const std::string label = "原图不可用 · 当前显示缩略图";
            drawText(app, app.bodyFont, app.mutedColor,
                     centerX - textWidth(app, app.bodyFont, label) / 2, viewer.height - 40, label);
        }
    } else if (viewer.state == App::PhotoViewer::State::Failed) {
        const std::string label = "图片加载失败或链接已失效";
        drawText(app, app.bodyFont, app.textColor,
                 centerX - textWidth(app, app.bodyFont, label) / 2, centerY, label);
        const auto retryBox = photoRetryBox(viewer);
        fillRoundedRect(app, retryBox.x, retryBox.y, retryBox.width, retryBox.height, 18, kAccent);
        const std::string retry = "重试";
        drawText(app, app.bodyFont, app.buttonColor,
                 centerX - textWidth(app, app.bodyFont, retry) / 2,
                 retryBox.y + 24, retry);
    } else {
        constexpr int side = 32;
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
        const int angle = static_cast<int>((millis % 1000) * 360 / 1000);
        XSetForeground(app.display, app.gc, rgb(kAccent));
        XSetLineAttributes(app.display, app.gc, 3, LineSolid, CapRound, JoinRound);
        XDrawArc(app.display, app.canvas, app.gc, centerX - side / 2, centerY - side / 2,
                 side, side, angle * 64, 245 * 64);
        XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
        const std::string label = "正在加载图片…";
        drawText(app, app.bodyFont, app.mutedColor,
                 centerX - textWidth(app, app.bodyFont, label) / 2, centerY + 46, label);
    }
    const std::string hint = "Esc 关闭";
    drawText(app, app.bodyFont, app.mutedColor,
             centerX - textWidth(app, app.bodyFont, hint) / 2, viewer.height - 17, hint);
    XCopyArea(app.display, app.canvas, viewer.window, app.gc, 0, 0, viewer.width, viewer.height, 0, 0);
    app.canvas = savedCanvas;
    XftDrawChange(app.textDraw, app.canvas);
    XFlush(app.display);
}

void acceptPhotoResult(App &app, const ImageLoader::Result &result)
{
    if (!app.photoViewer || app.photoViewer->id != result.key.id) return;
    auto &viewer = *app.photoViewer;
    auto image = makeMediaImage(app, result.bytes, 1600, 1600);
    if (image) {
        viewer.image = std::move(image);
        if (!app.thumbnails.get(viewer.id)) {
            app.thumbnails.store(viewer.id, makeMediaImage(app, result.bytes));
        }
    }
    viewer.state = viewer.image ? App::PhotoViewer::State::Ready
                                : App::PhotoViewer::State::Failed;
    drawPhotoViewer(app);
}

void loadPhoto(App &app)
{
    auto &viewer = *app.photoViewer;
    viewer.state = app.assetLoader.eventFd() >= 0 ? App::PhotoViewer::State::Loading
                                                  : App::PhotoViewer::State::Failed;
    app.assetLoader.request({ImageKind::Preview, viewer.id}, viewer.url);
}

void openPhotoViewer(App &app, const App::PhotoCard &photo)
{
    if (app.photoViewer && app.photoViewer->id == photo.id) {
        XMapRaised(app.display, app.photoViewer->window);
        return;
    }
    closePhotoViewer(app);
    const int screen = DefaultScreen(app.display);
    const int screenWidth = DisplayWidth(app.display, screen);
    const int screenHeight = DisplayHeight(app.display, screen);
    const int width = std::clamp(screenWidth - 120, 360, 900);
    const int height = std::clamp(screenHeight - 120, 300, 660);
    const Window window = XCreateSimpleWindow(
        app.display, RootWindow(app.display, screen), (screenWidth - width) / 2,
        (screenHeight - height) / 2, width, height, 0, 0, rgb(kPhotoBackdrop));
    if (!window) return;
    XStoreName(app.display, window, "QQ 图片预览");
    XClassHint windowClass{};
    windowClass.res_name = const_cast<char *>("qq-photo");
    windowClass.res_class = const_cast<char *>("QQ");
    XSetClassHint(app.display, window, &windowClass);
    constexpr char title[] = "QQ 图片预览";
    XChangeProperty(app.display, window, XInternAtom(app.display, "_NET_WM_NAME", False),
                    XInternAtom(app.display, "UTF8_STRING", False), 8, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(title), sizeof(title) - 1);
    XSizeHints hints{};
    hints.flags = PMinSize | PMaxSize;
    hints.min_width = 360;
    hints.min_height = 300;
    hints.max_width = 1800;
    hints.max_height = 1200;
    XSetWMNormalHints(app.display, window, &hints);
    XSetWMProtocols(app.display, window, &app.wmDeleteWindow, 1);
    XSelectInput(app.display, window, ExposureMask | StructureNotifyMask | KeyPressMask | ButtonPressMask);
    app.photoViewer.emplace(App::PhotoViewer{window, None, width, height, photo.id,
        photo.url, App::PhotoViewer::State::Loading, nullptr});
    XMapRaised(app.display, window);
    loadPhoto(app);
    drawPhotoViewer(app);
}

bool handlePhotoWindowEvent(App &app, const XEvent &event)
{
    if (!app.photoViewer || event.xany.window != app.photoViewer->window) return false;
    auto &viewer = *app.photoViewer;
    if (event.type == Expose && event.xexpose.count == 0) {
        drawPhotoViewer(app);
    } else if (event.type == ConfigureNotify
               && (viewer.width != event.xconfigure.width || viewer.height != event.xconfigure.height)) {
        viewer.width = event.xconfigure.width;
        viewer.height = event.xconfigure.height;
        if (viewer.buffer) XFreePixmap(app.display, viewer.buffer);
        viewer.buffer = None;
        drawPhotoViewer(app);
    } else if (event.type == KeyPress) {
        auto keyEvent = event.xkey;
        const auto key = XLookupKeysym(&keyEvent, 0);
        if (key == XK_Escape) {
            closePhotoViewer(app);
        } else if ((key == XK_Return || key == XK_KP_Enter)
                   && viewer.state == App::PhotoViewer::State::Failed) {
            loadPhoto(app);
            drawPhotoViewer(app);
        }
    } else if (event.type == ButtonPress && event.xbutton.button == Button1) {
        const auto &mouse = event.xbutton;
        if (photoCloseBox(viewer).contains(mouse.x, mouse.y)) {
            closePhotoViewer(app);
        } else if (viewer.state == App::PhotoViewer::State::Failed
                   && photoRetryBox(viewer).contains(mouse.x, mouse.y)) {
            loadPhoto(app);
            drawPhotoViewer(app);
        }
    } else if (event.type == ClientMessage
               && event.xclient.message_type == XInternAtom(app.display, "WM_PROTOCOLS", False)
               && static_cast<Atom>(event.xclient.data.l[0]) == app.wmDeleteWindow) {
        closePhotoViewer(app);
    } else if (event.type == DestroyNotify) {
        closePhotoViewer(app, false);
    }
    return true;
}

bool handlePhotoClick(App &app, const XButtonEvent &mouse)
{
    if (mouse.button != Button1) {
        app.photoClick = {};
        return false;
    }
    for (const auto &photo : app.photoCards) {
        if (!photo.bounds.contains(mouse.x, mouse.y)) continue;
        if (app.photoClick.press(photo.id, mouse.time, mouse.x, mouse.y)) {
            openPhotoViewer(app, photo);
        }
        return true;
    }
    app.photoClick = {};
    return false;
}

void render(App &app)
{
    if (app.page == Page::Main) {
        renderMain(app);
    } else {
        renderLogin(app);
    }
}

void selectChat(App &app, int index)
{
    if (app.selectedChat != index) {
        if (app.selectedChat >= 0) app.chats[app.selectedChat].draft = app.composer.text();
        app.selectedChat = index;
        app.composer.setText(app.chats[index].draft);
        app.chats[index].draft.clear();
    }
    app.composer.setFocused(true);
    ensureHistoryLoaded(app, static_cast<std::size_t>(index), ChatHistory::Trigger::Reselect);
}

void sendComposer(App &app)
{
    if (app.selectedChat < 0 || static_cast<std::size_t>(app.selectedChat) >= app.chats.size()
        || app.composer.text().find_first_not_of(" \t\n") == std::string::npos) return;
    const auto &chat = app.chats[app.selectedChat];
    if (chat.type != 82 && (chat.type != 166 || chat.uid.empty())) return;
    app.api.sendMessage(chat.uin, chat.uid, app.composer.text(), chat.type);
    app.composer.setText();
    app.composer.setFocused(true);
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
    app.photoCards.clear();
    app.photoClick = {};
    closePhotoViewer(app);
    app.canvas = app.mainBuffer;
    XftDrawChange(app.textDraw, app.canvas);
    app.composer.setFocused(true);
    app.chats.clear();
    app.messageBytes = 0;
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
    XSetLocaleModifiers("");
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
    app.composer.init(app.display, app.window);
    XSelectInput(app.display, app.window,
                 ExposureMask | StructureNotifyMask | app.composer.eventMask());
    app.canvas = app.window;
    app.mainBuffer = XCreatePixmap(app.display, app.window, kMainWidth, kMainHeight,
                                    DefaultDepth(app.display, screen));
    app.gc = XCreateGC(app.display, app.window, 0, nullptr);
    XSetGraphicsExposures(app.display, app.gc, False);
    app.textDraw = XftDrawCreate(app.display, app.canvas, app.visual, app.colormap);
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
            if (chat.name.empty()
                || chat.name == (chat.type == 82 ? "群聊 " + std::to_string(uin)
                                                  : "QQ " + std::to_string(uin))) {
                chat.name = name;
            }
        }
        if (app.selectedChat >= 0) {
            ensureHistoryLoaded(app, static_cast<std::size_t>(app.selectedChat));
        }
    };
    app.api.onGroup = [&app](std::uint64_t uin, const std::string &name) {
        app.contacts[uin] = {"", name};
        for (auto &chat : app.chats) {
            if (chat.type == 82 && chat.uin == uin) {
                chat.name = name;
            }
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
        app.mainDirty = true;
    };
    app.api.onMessage = [&app](std::uint64_t chatUin, int type,
                               std::uint64_t fromUin, std::int64_t time,
                               const std::string &chatName,
                               const std::string &senderName,
                               const std::string &text, bool outgoing,
                               bool history, MediaKind mediaKind,
                               const std::string &mediaUrl, bool mediaOnly,
                               std::uint64_t sequence, std::vector<qq::FaceSpan> faces,
                               std::optional<qq::ReplyQuote> reply) {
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
                ChatItem{chatUin, uid, name, type, "", {}, time});
            iterator = std::prev(app.chats.end());
        }
        if (!chatName.empty()) iterator->name = chatName;
        iterator->type = type;
        if (!history && type == 82) {
            iterator->lastSequence = std::max(iterator->lastSequence, sequence);
        }
        if (iterator->uid.empty()) {
            const auto contact = app.contacts.find(chatUin);
            if (contact != app.contacts.end()) iterator->uid = contact->second.uid;
        }
        const auto near = std::lower_bound(
            iterator->messages.begin(), iterator->messages.end(), time - 15,
            [](const ChatItem::Message &message, std::int64_t earliest) {
                return message.time < earliest;
            });
        const auto until = std::upper_bound(
            near, iterator->messages.end(), time + 15,
            [](std::int64_t latest, const ChatItem::Message &message) {
                return latest < message.time;
            });
        const bool duplicate = std::any_of(
            near, until,
            [&](const ChatItem::Message &message) {
                if (message.outgoing != outgoing || message.fromUin != fromUin
                    || message.text != text || message.faces != faces || message.reply != reply
                    || message.mediaUrl != mediaUrl) return false;
                if (message.sequence && sequence) return message.sequence == sequence;
                return true;
            });
        if (!duplicate) {
            std::string sender = senderName;
            if (sender.empty()) {
                if (type == 166) {
                    sender = iterator->name;
                } else {
                    const auto contact = app.contacts.find(fromUin);
                    sender = contact == app.contacts.end()
                        ? std::to_string(fromUin) : contact->second.name;
                }
            }
            ChatItem::Message message{outgoing, fromUin, std::move(sender), text, time,
                 mediaKind, mediaUrl.empty() ? 0 : ++app.nextMediaId, mediaUrl,
                 mediaOnly, sequence, std::move(faces), std::move(reply)};
            const auto size = message.storageSize();
            if (app.messageBytes + size > kMessageCacheBytes) {
                if (history || iterator->history.scroll != 0) {
                    iterator->historyLimitReached = true;
                    return;
                }
                // Real-time messages may replace older cached messages while
                // viewing the newest end; never evict the viewport during paging.
                while (!iterator->messages.empty()
                       && app.messageBytes + size > kMessageCacheBytes) {
                    app.messageBytes -= iterator->messages.front().storageSize();
                    iterator->messages.erase(iterator->messages.begin());
                    iterator->historyLimitReached = true;
                }
                if (app.messageBytes + size > kMessageCacheBytes) return;
                iterator->history.state = ChatHistory::State::Limited;
            }
            const auto position = std::upper_bound(
                iterator->messages.begin(), iterator->messages.end(), message,
                [type](const ChatItem::Message &left, const ChatItem::Message &right) {
                    if (left.time != right.time) return left.time < right.time;
                    if (type != 82) return false;
                    const auto sequenceKey = [](std::uint64_t seq) {
                        return seq ? seq : std::numeric_limits<std::uint64_t>::max();
                    };
                    return sequenceKey(left.sequence) < sequenceKey(right.sequence);
                });
            iterator->history.inserted(iterator->messages.size(),
                                       position - iterator->messages.begin());
            const auto inserted = iterator->messages.insert(position, std::move(message));
            app.messageBytes += inserted->storageSize();
        }
        if (time >= iterator->lastActivity) {
            iterator->preview = text.empty() ? "[回复消息]" : text;
            iterator->lastActivity = time;
        }
        if (app.selectedChat < 0) {
            app.selectedChat =
                static_cast<int>(std::distance(app.chats.begin(), iterator));
        }
        if (!history) {
            reorderChats(app);
            if (app.selectedChat >= 0) {
                ensureHistoryLoaded(app, static_cast<std::size_t>(app.selectedChat));
            }
            app.mainDirty = true;
        }
    };
    app.api.onHistoryDone = [&app](std::uint64_t uin, int type,
                                   qq::HistoryCursor next,
                                   const std::string &error) {
        const auto chat = findChat(app, uin, type);
        if (chat == app.chats.end() || chat->history.state != ChatHistory::State::Loading) return;
        chat->history.finish(next, !error.empty(), chat->historyLimitReached);
        reorderChats(app);
        app.mainDirty = true;
    };
    app.api.onRecent = [&app](std::uint64_t uin, int type,
                              const std::string &name,
                              const std::string &lastText,
                              std::int64_t time,
                              std::uint64_t lastSequence) {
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
                ChatItem{uin, uid, display, type, "", {}, time});
            iterator = std::prev(app.chats.end());
        }
        if (iterator->uid.empty()) {
            const auto contact = app.contacts.find(uin);
            if (contact != app.contacts.end()) iterator->uid = contact->second.uid;
        }
        if (!name.empty()) iterator->name = name;
        iterator->type = type;
        iterator->lastActivity = std::max(iterator->lastActivity, time);
        iterator->lastSequence =
            std::max(iterator->lastSequence, lastSequence);
        if (!lastText.empty()) iterator->preview = lastText;
        if (app.selectedChat < 0) {
            app.selectedChat =
                static_cast<int>(std::distance(app.chats.begin(), iterator));
        }
        reorderChats(app);
        if (app.selectedChat >= 0) {
            ensureHistoryLoaded(
                app, static_cast<std::size_t>(app.selectedChat));
        }
        app.mainDirty = true;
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
                uin, resolvedUid, name, type, "", {}, 0, true, order});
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
        if (app.selectedChat >= 0) {
            ensureHistoryLoaded(app, static_cast<std::size_t>(app.selectedChat));
        }
        app.mainDirty = true;
    };
    app.assetLoader.start();
    app.api.start();
    render(app);

    int x11Fd = ConnectionNumber(app.display);
    int eventFd = app.api.eventFd();
    const int assetFd = app.assetLoader.eventFd();
    bool running = true;
    while (running) {
        pollfd fds[] = {
            {x11Fd, POLLIN, 0},
            {eventFd, POLLIN, 0},
            {assetFd, POLLIN, 0},
        };
        int timeout = XPending(app.display) ? 0 : app.composer.dragOutside() ? 65 : -1;
        if (app.page == Page::Main && app.nextAvatarRetry != Clock::time_point::max()) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                app.nextAvatarRetry - Clock::now()).count();
            const int retryDelay = static_cast<int>(std::max<std::int64_t>(0, left));
            timeout = timeout < 0 ? retryDelay : std::min(timeout, retryDelay);
        }
        if (app.photoViewer && app.photoViewer->state == App::PhotoViewer::State::Loading) {
            timeout = timeout < 0 ? 55 : std::min(timeout, 55);
        }
        const int ready = ::poll(fds, 3, timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0 && app.composer.scrollDrag()) render(app);
        if (ready == 0 && app.photoViewer
            && app.photoViewer->state == App::PhotoViewer::State::Loading) drawPhotoViewer(app);
        if (app.page == Page::Main && Clock::now() >= app.nextAvatarRetry) app.mainDirty = true;
        if (eventFd >= 0 && (fds[1].revents & POLLIN)) app.api.readEvents();
        if (app.mainDirty && app.page == Page::Main) {
            app.mainDirty = false;
            render(app);
        }
        if (assetFd >= 0 && (fds[2].revents & POLLIN)) {
            const auto results = app.assetLoader.takeResults();
            for (const auto &result : results) {
                switch (result.key.kind) {
                case ImageKind::Preview:
                    acceptPhotoResult(app, result);
                    break;
                case ImageKind::Thumbnail:
                    // A full preview can already have supplied a working thumbnail.
                    if (!app.thumbnails.get(result.key.id)) {
                        app.thumbnails.store(result.key.id, makeMediaImage(app, result.bytes));
                    }
                    break;
                case ImageKind::UserAvatar:
                    app.userAvatars.store(result.key.id, makeAvatar(app, result.bytes), true);
                    break;
                case ImageKind::GroupAvatar:
                    app.groupAvatars.store(result.key.id, makeAvatar(app, result.bytes), true);
                    break;
                }
            }
            if (!results.empty() && app.page == Page::Main) render(app);
        }
        while (XPending(app.display)) {
            XEvent event;
            XNextEvent(app.display, &event);
            if (handlePhotoWindowEvent(app, event)) continue;
            // XIM also receives protocol events on its own window.
            if (XFilterEvent(&event, None)) continue;
            if (event.type == Expose && event.xexpose.window == app.window && event.xexpose.count == 0) {
                render(app);
            } else if (event.type == MapNotify && event.xmap.window == app.window) {
                XSetInputFocus(app.display, app.window, RevertToParent,
                               CurrentTime);
            } else if (event.type == ButtonPress && event.xbutton.window == app.window) {
                const auto &mouse = event.xbutton;
                if (mouse.button == Button1 || mouse.button == Button2 || mouse.button == Button3) {
                    XSetInputFocus(app.display, app.window, RevertToParent, mouse.time);
                }
                if (app.page == Page::Login) {
                    if (mouse.button == Button1 && mouse.x >= 140 && mouse.x <= 280
                        && mouse.y >= 458 && mouse.y <= 496) app.api.refresh();
                    continue;
                }
                if (handlePhotoClick(app, mouse)) {
                    render(app);
                    continue;
                }
                if (app.composer.buttonPress(mouse)) {
                    render(app);
                    continue;
                }
                if (mouse.button == Button1 && kSendButton.contains(mouse.x, mouse.y)) {
                    sendComposer(app);
                } else if (mouse.x >= kSidebarWidth
                           && (mouse.button == Button4
                               || mouse.button == Button5)) {
                    if (app.selectedChat >= 0
                        && static_cast<std::size_t>(app.selectedChat)
                               < app.chats.size()) {
                        auto &chat = app.chats[app.selectedChat];
                        if (mouse.button == Button4) {
                            if (chat.history.scrollUp(chat.messages.size())) {
                                ensureHistoryLoaded(app, app.selectedChat,
                                                    ChatHistory::Trigger::Older);
                            }
                        } else {
                            chat.history.scrollDown();
                        }
                    }
                } else if (mouse.x < kSidebarWidth) {
                    constexpr int rowStart = 128;
                    constexpr int rowHeight = 82;
                    constexpr int visibleRows = 6;
                    if (mouse.button == Button4) {
                        app.chatScroll = std::max(0, app.chatScroll - 1);
                    } else if (mouse.button == Button5) {
                        const int maximum = std::max(
                            0, static_cast<int>(app.chats.size()) - visibleRows);
                        app.chatScroll = std::min(maximum, app.chatScroll + 1);
                    } else if (mouse.button == Button1) {
                        const int row = (mouse.y - rowStart) / rowHeight;
                        const int index = app.chatScroll + row;
                        if (mouse.y >= rowStart && row < visibleRows
                            && static_cast<std::size_t>(index) < app.chats.size()) {
                            selectChat(app, index);
                        } else {
                            app.composer.setFocused(false);
                        }
                    }
                } else if (mouse.button == Button1) {
                    app.composer.setFocused(false);
                }
                render(app);
            } else if (event.type == ButtonRelease && event.xbutton.window == app.window
                       && app.page == Page::Main) {
                if (app.composer.buttonRelease(event.xbutton)) render(app);
            } else if (event.type == MotionNotify && event.xmotion.window == app.window
                       && app.page == Page::Main) {
                if (app.composer.motion(event.xmotion)) render(app);
            } else if (event.type == LeaveNotify && event.xcrossing.window == app.window) {
                app.composer.pointerLeft();
            } else if ((event.type == FocusIn || event.type == FocusOut)
                       && event.xfocus.window == app.window && event.xfocus.detail != NotifyInferior
                       && event.xfocus.mode != NotifyGrab && event.xfocus.mode != NotifyUngrab) {
                app.composer.setWindowFocused(event.type == FocusIn);
                if (app.page == Page::Main) render(app);
            } else if (event.type == KeyPress && event.xkey.window == app.window) {
                if (app.page == Page::Login) {
                    if (XLookupKeysym(&event.xkey, 0) == XK_Escape) running = false;
                    continue;
                }
                using KeyResult = qq::ui::X11Composer::KeyResult;
                const auto result = app.composer.keyPress(event.xkey);
                if (result == KeyResult::Quit) running = false;
                else if (result == KeyResult::Submit) {
                    sendComposer(app);
                    render(app);
                } else if (result == KeyResult::Redraw) {
                    render(app);
                }
            } else if (event.type == ClientMessage
                       && event.xclient.window == app.window
                       && event.xclient.message_type
                              == XInternAtom(app.display, "WM_PROTOCOLS", False)
                       && static_cast<Atom>(event.xclient.data.l[0])
                              == app.wmDeleteWindow) {
                running = false;
            } else if (app.composer.selectionEvent(event) && app.page == Page::Main) {
                render(app);
            }
        }
    }
    app.api.shutdown();
    app.assetLoader.shutdown();
    closePhotoViewer(app);
    if (app.qrImage) {
        app.qrImage->data = nullptr;
        XDestroyImage(app.qrImage);
    }
    for (const auto &[side, mask] : app.avatarMasks) {
        (void)side;
        XFreePixmap(app.display, mask);
    }
    if (app.emojiTitleFont) XftFontClose(app.display, app.emojiTitleFont);
    if (app.emojiBodyFont) XftFontClose(app.display, app.emojiBodyFont);
    app.composer.shutdown();
    XftDrawDestroy(app.textDraw);
    XFreePixmap(app.display, app.mainBuffer);
    XFreeGC(app.display, app.gc);
    XDestroyWindow(app.display, app.window);
    XCloseDisplay(app.display);
    return 0;
}
