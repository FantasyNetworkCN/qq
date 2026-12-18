#include "qqloginapi.h"
#include "qqwtlogin.h"
#include "qqavatar.h"
#include "qqsign.h"
#include "ui/chat_history.h"
#include "ui/desktop_notify.h"
#include "ui/file_downloader.h"
#include "ui/gif_image.h"
#include "ui/image_loader.h"
#include "ui/image_picker.h"
#include "ui/photo_viewer.h"
#include "ui/video_player.h"
#include "ui/voice_audio.h"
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
#include <cctype>
#include <chrono>
#include <clocale>
#include <cmath>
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
#include <unordered_set>
#include <vector>

namespace {
constexpr int kLoginWidth = 460;
constexpr int kLoginHeight = 620;
constexpr int kMainWidth = 1080;
constexpr int kMainHeight = 720;
constexpr int kSidebarWidth = 336;
constexpr int kTopBarHeight = 64;
constexpr int kChatRowStart = 108;
constexpr int kChatRowHeight = 70;
constexpr int kMessageMaxWidth = 480;
constexpr int kSendSide = 52;
constexpr int kAttachSide = 44;
constexpr int kPhotoCardSide = 148;
constexpr int kQuoteHeight = 58;
constexpr int kFileCardWidth = 340;
constexpr int kFileCardHeight = 78;
constexpr int kForwardCardWidth = 320;
constexpr int kForwardCardHeight = 84;
constexpr int kVoiceCardHeight = 46;
constexpr int kVoiceCardMinWidth = 150;
constexpr int kVoiceCardMaxWidth = 340;
// Leave room under the application's 100 MiB budget for image caches and I/O.
constexpr std::size_t kMessageCacheBytes = 48 * 1024 * 1024;

// Telegram-style night theme: dark canvas, blue selection and raised panels.
constexpr unsigned long kSurface = 0x0e1621;
constexpr unsigned long kSurfaceContainerLowest = 0x090d12;
constexpr unsigned long kSurfaceContainerLow = 0x17212b;
constexpr unsigned long kSurfaceContainer = 0x17212b;
constexpr unsigned long kSurfaceContainerHigh = 0x242f3d;
constexpr unsigned long kSurfaceContainerHighest = 0x35495c;
constexpr unsigned long kPrimary = 0x55ace8;
constexpr unsigned long kOnPrimary = 0x082237;
constexpr unsigned long kPrimaryContainer = 0x2b5278;
constexpr unsigned long kOnPrimaryContainer = 0xe1f1ff;
constexpr unsigned long kSecondaryContainer = 0x283d52;
constexpr unsigned long kOnSecondaryContainer = 0xd4e4f7;
constexpr unsigned long kOnSurface = 0xf2f6fa;
constexpr unsigned long kOnSurfaceVariant = 0xa2b6c9;
constexpr unsigned long kOutline = 0x8b9198;
constexpr unsigned long kOutlineVariant = 0x243445;
constexpr unsigned long kError = 0xffb4ab;
constexpr unsigned long kPhotoBackdrop = 0x090d12;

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
    std::vector<qq::ui::GifFrame> frames;
    std::size_t frameIndex = 0;
    std::chrono::steady_clock::time_point frameStarted =
        std::chrono::steady_clock::now();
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
        std::string mediaDownloadUrl;
        std::string fileName;
        std::uint64_t fileSize = 0;
        std::string fileId;
        std::string fileUuid;
        std::string fileHash;
        std::string fileMd5;
        std::string forwardResId;
        bool mediaOnly = false;
        bool mediaAnimated = false;
        std::uint64_t sequence = 0;
        std::vector<qq::FaceSpan> faces;
        std::optional<qq::ReplyQuote> reply;
        std::string fromUid;
        std::uint64_t messageId = 0;
        std::uint64_t random = 0;
        std::uint64_t clientSequence = 0;
        std::uint32_t voiceDuration = 0;
        std::uint64_t uiId = 0;
        bool recalled = false;
        bool recalling = false;
        bool pending = false;
        bool failed = false;
        bool statusVisible = false;
        std::uint64_t localId = 0;
        std::vector<std::uint64_t> extraMediaIds;
        std::size_t storageSize() const
        {
            return 2 * sizeof(Message) + senderName.capacity()
                + text.capacity() + mediaUrl.capacity()
                + mediaDownloadUrl.capacity()
                + fileName.capacity() + fileId.capacity()
                + fileUuid.capacity() + fileHash.capacity()
                + fileMd5.capacity() + forwardResId.capacity()
                + fromUid.capacity()
                + extraMediaIds.capacity() * sizeof(std::uint64_t)
                + faces.capacity() * sizeof(qq::FaceSpan)
                + (reply ? reply->text.capacity() : 0);
        }
    };
    std::vector<Message> messages;
    std::int64_t lastActivity = 0;
    bool pinned = false;
    int pinnedRank = 0;
    int unreadCount = 0;
    bool muted = false; // Notification preference, not a speaking restriction.
    qq::wtlogin::GroupStatus groupStatus;
    std::string draft;
    std::uint64_t lastSequence = 0;
    ChatHistory history;
    bool historyLimitReached = false;
};

struct App
{
    QqLoginApi::State connection = QqLoginApi::State::Starting;
    Display *display = nullptr;
    Window window{};
    Drawable canvas{};
    Pixmap mainBuffer{};
    GC gc{};
    Visual *visual = nullptr;
    Colormap colormap{};
    XftDraw *textDraw = nullptr;
    XftFont *smallFont = nullptr;
    XftColor accentColor{};
    XftFont *titleFont = nullptr;
    XftFont *bodyFont = nullptr;
    XftFont *emojiTitleFont = nullptr;
    XftFont *emojiBodyFont = nullptr;
    XftColor textColor{};
    XftColor mutedColor{};
    XftColor buttonColor{};
    XftColor onPrimaryColor{};
    XftColor onPrimaryContainerColor{};
    XftColor successColor{};
    XftColor errorColor{};
    XImage *qrImage = nullptr;
    std::vector<uint32_t> qrPixels;
    ImageCache<AvatarImage, 128> userAvatars;
    ImageCache<AvatarImage, 128> groupAvatars;
    ImageCache<MediaImage, 96> thumbnails;
    std::vector<std::uint64_t> animatedMedia;
    struct PhotoCard
    {
        qq::ui::ComposerBox bounds;
        std::uint64_t id;
        std::string url;
        std::string playbackUrl;
        MediaKind kind;
    };
    std::vector<PhotoCard> photoCards;
    qq::ui::PhotoClick photoClick;
    struct VoiceCard
    {
        qq::ui::ComposerBox bounds;
        std::uint64_t id = 0;
        std::uint64_t mediaId = 0;
        std::string url;
        std::uint32_t duration = 0;
        std::uint64_t chatUin = 0;
        qq::VoiceMessageKey message;
    };
    std::vector<VoiceCard> voiceCards;
    struct FileCard
    {
        qq::ui::ComposerBox bounds;
        std::uint64_t id = 0;
        std::string url;
        std::string fileName;
        std::string fileId;
        std::string fileUuid;
        std::string fileHash;
        std::string fileMd5;
        std::uint64_t fileSize = 0;
        std::uint64_t chatUin = 0;
        int chatType = 0;
    };
    std::vector<FileCard> fileCards;
    struct ForwardCard
    {
        qq::ui::ComposerBox bounds;
        std::uint64_t id = 0;
        std::string resId;
        std::uint64_t chatUin = 0;
        int chatType = 0;
        std::string title;
    };
    std::vector<ForwardCard> forwardCards;
    struct FileState
    {
        bool resolving = false;
        std::string error;
        std::string fileName;
        std::uint64_t fileSize = 0;
    };
    std::unordered_map<std::uint64_t, FileState> fileStates;
    qq::ui::FileDownloader fileDownloader;
    qq::ui::VoiceAudio voiceAudio;
    std::unique_ptr<qq::ui::VideoPlayer> voicePlayer;
    std::uint64_t activeVoiceId = 0;
    std::uint64_t unavailableVoiceId = 0;
    std::string voiceRetryUrl;
    struct ForwardViewer
    {
        bool open = false;
        bool loading = false;
        Window window = None;
        Pixmap buffer = None;
        int width = 760;
        int height = 700;
        std::string error;
        std::uint64_t id = 0;
        int chatType = 0;
        std::uint64_t chatUin = 0;
        std::string title;
        int scroll = 0;
        struct Item
        {
            std::uint64_t fromUin = 0;
            bool outgoing = false;
            std::string sender;
            std::string text;
            std::int64_t time = 0;
            MediaKind kind = MediaKind::NoMedia;
            std::uint64_t mediaId = 0;
            std::string mediaUrl;
            std::string mediaDownloadUrl;
            std::uint64_t fileSize = 0;
            std::string fileName;
            std::string fileId;
            std::string fileUuid;
            std::string fileHash;
            std::string fileMd5;
            bool animated = false;
            std::uint32_t voiceDuration = 0;
            std::string forwardResId;
            std::vector<qq::FaceSpan> faces;
        };
        std::vector<Item> items;
        std::vector<PhotoCard> photoCards;
        std::vector<FileCard> fileCards;
        std::vector<VoiceCard> voiceCards;
        struct NestedCard
        {
            qq::ui::ComposerBox bounds;
            std::uint64_t id = 0;
            std::string resId;
            std::string title;
        };
        std::vector<NestedCard> nestedCards;
        qq::ui::PhotoClick photoClick;
    };
    std::vector<ForwardViewer> forwardViewers;
    struct PhotoViewer
    {
        enum class State { Loading, Ready, Failed };
        Window window = None;
        Pixmap buffer = None;
        int width;
        int height;
        std::uint64_t id;
        std::string url;
        std::string playbackUrl;
        MediaKind kind = MediaKind::Image;
        State state;
        std::uint64_t chatUin = 0;
        int chatType = 166;
        std::unique_ptr<MediaImage> image;
        Window videoSurface = None;
        std::unique_ptr<qq::ui::VideoPlayer> videoPlayer;
        bool volumeDragging = false;
        int videoVolume = 100;
        double zoom = 1.0;
        double panX = 0.0;
        double panY = 0.0;
        bool panning = false;
        int panStartX = 0;
        int panStartY = 0;
        double panOriginX = 0.0;
        double panOriginY = 0.0;
    };
    std::optional<PhotoViewer> photoViewer;
    std::unordered_map<std::uint32_t, std::unique_ptr<AvatarImage>> faces;
    std::uint64_t nextMediaId = 0;
    std::size_t messageBytes = 0;
    Clock::time_point nextAvatarRetry = Clock::time_point::max();
    std::unordered_map<int, Pixmap> avatarMasks;
    ImageLoader assetLoader{[](ImageLoader::Key key, const std::string &url) {
        if (key.kind == ImageKind::Thumbnail) return qq::avatar::fetchMediaPng(url);
        if (key.kind == ImageKind::AnimatedThumbnail) {
            return qq::avatar::fetchMediaPng(url, true);
        }
        if (key.kind == ImageKind::VideoThumbnail) {
            return qq::avatar::fetchVideoThumbnailPng(url);
        }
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
    std::unordered_map<
        std::uint64_t, std::unordered_map<std::uint64_t, int>>
        groupPermissions;
    struct GroupMemberInfo
    {
        std::string uid;
        std::string name;
        int permission = 0;
    };
    std::unordered_map<
        std::uint64_t,
        std::unordered_map<std::uint64_t, GroupMemberInfo>>
        groupMembers;
    std::unordered_set<std::uint64_t> groupRolesLoaded;
    std::unordered_set<std::uint64_t> groupRolesLoading;
    std::vector<ChatItem> chats;
    int selectedChat = -1;
    int chatScroll = 0;
    int filter = 0;
    bool searching = false;
    std::string searchQuery;
    std::vector<int> chatRows;
    bool contactsLoaded = false;
    std::string syncMessage = "正在同步会话…";
    qq::ui::X11Composer composer;
    qq::ui::DesktopNotifier notifier;
    std::string title = "QQ 客户端扫码登录";
    std::string status = "正在加载客户端二维码…";
    std::string accountUin;
    std::uint64_t selfUin = 0;
    std::string deviceName;
    Atom wmDeleteWindow = None;
    Page page = Page::Login;
    bool mainDirty = false;
    bool windowFocused = false;
    bool fileDragActive = false;
    bool fileDropPending = false;
    Window fileDragSource = None;
    Atom fileDropProperty = None;
    Time fileDropTime = CurrentTime;
    struct PendingImage
    {
        qq::ui::PickedImage image;
        std::uint64_t previewId = 0;
    };
    std::vector<PendingImage> attachments;
    struct PendingFile
    {
        qq::ui::PickedFile file;
        std::uint64_t id = 0;
        std::uint64_t chatUin = 0;
        int chatType = 0;
        std::string chatUid;
        std::uint64_t bytes = 0;
        std::uint64_t total = 0;
        double speed = 0;
        int stage = 0;
        std::string error;
        bool hovering = false;
    };
    std::vector<PendingFile> fileAttachments;
    int attachmentHover = -1;
    std::uint64_t nextUiMessageId = 0;
    std::uint64_t selectedMessageId = 0;
    struct MessageHit
    {
        qq::ui::ComposerBox bounds;
        std::uint64_t uiId = 0;
    };
    std::vector<MessageHit> messageHits;
    struct TextRunHit
    {
        qq::ui::ComposerBox bounds;
        std::size_t start = 0;
        std::size_t end = 0;
    };
    struct MessageTextLayout
    {
        std::uint64_t uiId = 0;
        std::string text;
        std::vector<TextRunHit> runs;
    };
    std::vector<MessageTextLayout> messageTextLayouts;
    struct TextPosition
    {
        std::uint64_t uiId = 0;
        std::size_t offset = 0;
    };
    std::optional<TextPosition> textAnchor;
    std::optional<TextPosition> textFocus;
    bool textSelecting = false;
    struct ReplyHit
    {
        qq::ui::ComposerBox bounds;
        qq::ReplyQuote quote;
    };
    std::vector<ReplyHit> replyHits;
    struct ContextMenu
    {
        bool open = false;
        qq::ui::ComposerBox bounds;
        std::uint64_t uiId = 0;
    };
    ContextMenu messageMenu;
    struct PendingReply
    {
        bool active = false;
        qq::ReplyQuote quote;
        std::string senderName;
    };
    PendingReply pendingReply;
    std::optional<qq::ReplyQuote> pendingJump;
    struct MentionPick
    {
        std::uint64_t uin = 0;
        std::string uid;
        std::string name;
    };
    std::vector<MentionPick> draftMentions;
    struct MentionRow
    {
        qq::ui::ComposerBox bounds;
        std::uint64_t uin = 0;
        std::string uid;
        std::string name;
    };
    std::vector<MentionRow> mentionRows;
    bool mentionOpen = false;
    bool mentionDismissed = false;
    std::string mentionTextSnapshot;
    std::string mentionQuery;
    std::size_t mentionStart = 0;
    std::size_t mentionEnd = 0;
    int mentionSelected = 0;
    struct AvatarHit
    {
        qq::ui::ComposerBox bounds;
        std::uint64_t uin = 0;
        std::string uid;
        std::string name;
    };
    std::vector<AvatarHit> avatarHits;
    struct AttachmentTile
    {
        qq::ui::ComposerBox bounds;
        bool file = false;
        int index = 0;
    };
    std::vector<AttachmentTile> attachmentTiles;
    struct AvatarMenu
    {
        bool open = false;
        qq::ui::ComposerBox bounds;
        std::uint64_t uin = 0;
        std::string uid;
        std::string name;
    };
    AvatarMenu avatarMenu;
    std::uint64_t lastClickedMessage = 0;
    Time lastMessageClickTime = CurrentTime;
    int windowWidth = kLoginWidth;
    int windowHeight = kLoginHeight;
    int bufferWidth = 0;
    int bufferHeight = 0;
    QqLoginApi api;
};

std::uint64_t messageVoiceId(const ChatItem::Message &message);
std::uint64_t forwardedVoiceId(std::uint64_t mediaId);
int voiceCardWidth(std::uint32_t duration);
void toggleVoice(App &app, const App::VoiceCard &card);

int visibleChatRows(const App &app)
{
    return std::max(1, (app.windowHeight - kChatRowStart) / kChatRowHeight);
}

int composerLeft(const App &)
{
    return kSidebarWidth + 8;
}

int composerBottom(const App &app)
{
    return app.windowHeight - 4;
}

int composerWidth(const App &app)
{
    return std::max(160, app.windowWidth - composerLeft(app) - kSendSide - 12);
}

qq::ui::ComposerBox sendButton(const App &app)
{
    return {app.windowWidth - 6 - kSendSide,
            composerBottom(app) - kSendSide, kSendSide, kSendSide};
}

qq::ui::ComposerBox attachButton(App &app)
{
    const int height = app.composer.preferredHeight(composerWidth(app));
    return {composerLeft(app), composerBottom(app) - height,
            kAttachSide, height};
}

int composerInputHeight(App &app)
{
    return app.composer.preferredHeight(composerWidth(app));
}

bool hasReadyFiles(const App &app)
{
    return std::any_of(app.fileAttachments.begin(), app.fileAttachments.end(),
        [](const auto &file) { return file.stage == 0; });
}

auto failedAttachment(const App &app)
{
    return std::find_if(app.fileAttachments.begin(), app.fileAttachments.end(),
        [](const auto &file) { return file.stage >= 5 && !file.error.empty(); });
}

int attachmentRowHeight(const App &app)
{
    if (app.attachments.empty() && app.fileAttachments.empty()) return 0;
    return failedAttachment(app) == app.fileAttachments.end() ? 64 : 96;
}

int replyRowHeight(const App &app)
{
    return app.pendingReply.active ? 58 : 0;
}

qq::ui::ComposerBox replyBannerBox(App &app)
{
    const int inputHeight = composerInputHeight(app);
    return {composerLeft(app),
            composerBottom(app) - inputHeight - 52,
            composerWidth(app), 46};
}

qq::ui::ComposerBox replyCancelBox(App &app)
{
    const auto banner = replyBannerBox(app);
    return {banner.x + banner.width - 38, banner.y + 9, 28, 28};
}

qq::ui::ComposerBox attachmentBox(App &app, int index)
{
    constexpr int side = 56;
    constexpr int gap = 8;
    const int rowBottom =
        composerBottom(app) - composerInputHeight(app)
        - replyRowHeight(app) - 6;
    return {composerLeft(app) + index * (side + gap),
            rowBottom - side, side, side};
}

qq::ui::ComposerBox attachmentRemoveBox(App &app, int index)
{
    const auto box = attachmentBox(app, index);
    return {box.x + box.width - 14, box.y - 2, 18, 18};
}

int attachmentCount(const App &app)
{
    return static_cast<int>(app.attachments.size()
                            + app.fileAttachments.size());
}

void removeAttachment(App &app, int tileIndex)
{
    if (tileIndex < 0) return;
    const int imageCount = static_cast<int>(app.attachments.size());
    if (tileIndex < imageCount) {
        app.attachments.erase(app.attachments.begin() + tileIndex);
    } else {
        const int fileIndex = tileIndex - imageCount;
        if (fileIndex >= 0
            && fileIndex < static_cast<int>(app.fileAttachments.size())) {
            app.fileAttachments.erase(
                app.fileAttachments.begin() + fileIndex);
        }
    }
    app.attachmentHover = -1;
}

int attachmentAt(App &app, int x, int y)
{
    for (const auto &tile : app.attachmentTiles) {
        if (tile.bounds.contains(x, y)) {
            return tile.file
                ? static_cast<int>(app.attachments.size()) + tile.index
                : tile.index;
        }
    }
    return -1;
}

int messageMaximumWidth(const App &app)
{
    return std::clamp(app.windowWidth - kSidebarWidth - 160,
                      180, kMessageMaxWidth);
}

qq::ui::ComposerBox refreshButton(const App &app)
{
    const int cardHeight = std::min(kLoginHeight - 64,
                                    std::max(0, app.windowHeight - 64));
    const int cardY = (app.windowHeight - cardHeight) / 2;
    return {app.windowWidth / 2 - 88, cardY + 508, 176, 44};
}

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

void ensureGroupRoles(App &app, std::size_t index)
{
    if (index >= app.chats.size() || app.chats[index].type != 82) return;
    const std::uint64_t groupUin = app.chats[index].uin;
    if (app.groupRolesLoaded.contains(groupUin)
        || app.groupRolesLoading.contains(groupUin)) {
        return;
    }
    app.groupRolesLoading.insert(groupUin);
    app.api.loadGroupRoles(groupUin);
}

bool groupReadOnly(const App &app)
{
    if (app.selectedChat < 0 || app.selectedChat >= static_cast<int>(app.chats.size())) return false;
    const auto &chat = app.chats[app.selectedChat];
    if (chat.type != 82 || !chat.groupStatus.allMuted) return false;
    int role = 0;
    if (const auto group = app.groupPermissions.find(chat.uin); group != app.groupPermissions.end()) {
        const auto self = group->second.find(app.selfUin);
        if (self != group->second.end()) role = self->second;
    }
    return chat.groupStatus.readOnly(app.selfUin, role);
}

std::string lowerAscii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    return value;
}

std::vector<App::MentionRow> mentionCandidates(App &app)
{
    std::vector<App::MentionRow> rows;
    if (app.selectedChat < 0
        || static_cast<std::size_t>(app.selectedChat) >= app.chats.size()) {
        return rows;
    }
    const auto &chat = app.chats[app.selectedChat];
    if (chat.type != 82) return rows;
    ensureGroupRoles(app, static_cast<std::size_t>(app.selectedChat));
    const std::string query = lowerAscii(app.mentionQuery);
    const auto roles = app.groupPermissions.find(chat.uin);
    if (roles != app.groupPermissions.end()) {
        const auto self = roles->second.find(app.selfUin);
        const int selfRole = self == roles->second.end() ? 0 : self->second;
        const std::string all = "全体成员";
        const bool matches = query.empty()
            || lowerAscii(all).find(query) != std::string::npos
            || std::string("all").find(query) != std::string::npos
            || std::string("所有人").find(app.mentionQuery) != std::string::npos;
        if (selfRole == 1 || selfRole == 2) {
            if (matches) rows.push_back({{}, 0, {}, all});
        }
    }
    const auto members = app.groupMembers.find(chat.uin);
    if (members == app.groupMembers.end()) return rows;
    for (const auto &[uin, member] : members->second) {
        if (member.name.empty()) continue;
        if (!query.empty()) {
            const std::string name = lowerAscii(member.name);
            const std::string uinText = std::to_string(uin);
            if (name.find(query) == std::string::npos
                && uinText.find(query) == std::string::npos) {
                continue;
            }
        }
        rows.push_back({{}, uin, member.uid, member.name});
    }
    std::sort(rows.begin(), rows.end(),
              [](const App::MentionRow &left,
                 const App::MentionRow &right) {
                  if ((left.uin == 0) != (right.uin == 0)) {
                      return left.uin == 0;
                  }
                  if (left.name != right.name) return left.name < right.name;
                  return left.uin < right.uin;
              });
    if (rows.size() > 8) rows.resize(8);
    return rows;
}

qq::ui::ComposerBox mentionPopupBox(App &app, int rows)
{
    const int visibleRows = std::clamp(rows, 1, 8);
    const int width = std::min(320, composerWidth(app));
    const int height = visibleRows * 46 + 8;
    const int bottom = composerBottom(app) - composerInputHeight(app)
        - attachmentRowHeight(app) - replyRowHeight(app) - 10;
    return {composerLeft(app), std::max(kTopBarHeight + 8, bottom - height),
            width, height};
}

void refreshMentionPicker(App &app)
{
    if (groupReadOnly(app) || app.searching || app.selectedChat < 0
        || static_cast<std::size_t>(app.selectedChat) >= app.chats.size()
        || app.chats[app.selectedChat].type != 82
        || !app.composer.focused()) {
        app.mentionOpen = false;
        app.mentionRows.clear();
        return;
    }
    const std::string &text = app.composer.text();
    if (text != app.mentionTextSnapshot) {
        app.mentionTextSnapshot = text;
        app.mentionDismissed = false;
    }
    app.mentionRows.clear();
    if (app.mentionDismissed) {
        app.mentionOpen = false;
        return;
    }
    const std::size_t caret =
        std::min(app.composer.cursorIndex(), text.size());
    if (caret == 0) {
        app.mentionOpen = false;
        return;
    }
    const std::size_t at = text.rfind('@', caret - 1);
    if (at == std::string::npos || at >= caret) {
        app.mentionOpen = false;
        return;
    }
    if (at > 0
        && !std::isspace(static_cast<unsigned char>(text[at - 1]))) {
        app.mentionOpen = false;
        return;
    }
    const std::string_view query(text.data() + at + 1, caret - at - 1);
    if (query.size() > 40
        || std::any_of(query.begin(), query.end(), [](unsigned char value) {
               return std::isspace(value);
           })) {
        app.mentionOpen = false;
        return;
    }
    app.mentionStart = at;
    app.mentionEnd = caret;
    if (app.mentionQuery != query) app.mentionSelected = 0;
    app.mentionQuery.assign(query);
    app.mentionRows = mentionCandidates(app);
    app.mentionOpen = !app.mentionRows.empty()
        || app.groupRolesLoading.contains(app.chats[app.selectedChat].uin);
    app.mentionSelected = app.mentionRows.empty()
        ? 0 : std::clamp(
            app.mentionSelected, 0,
            static_cast<int>(app.mentionRows.size()) - 1);
}

void chooseMention(App &app, const App::MentionRow &row)
{
    const std::string insertion = "@" + row.name + " ";
    app.composer.replaceRange(
        app.mentionStart, app.mentionEnd, insertion);
    const auto existing = std::find_if(
        app.draftMentions.begin(), app.draftMentions.end(),
        [&row](const App::MentionPick &mention) {
            return mention.uin == row.uin;
        });
    if (existing == app.draftMentions.end()) {
        app.draftMentions.push_back({row.uin, row.uid, row.name});
    } else {
        existing->uid = row.uid;
        existing->name = row.name;
    }
    app.mentionOpen = false;
    app.mentionDismissed = true;
    app.mentionTextSnapshot = app.composer.text();
    app.mentionRows.clear();
    app.composer.setFocused(true);
}

void startMentionUser(App &app, const App::AvatarHit &hit)
{
    if (app.selectedChat < 0
        || static_cast<std::size_t>(app.selectedChat) >= app.chats.size()
        || app.chats[app.selectedChat].type != 82
        || hit.uin == 0 || hit.name.empty()) {
        return;
    }
    if (!app.mentionOpen) {
        const std::size_t caret =
            std::min(app.composer.cursorIndex(), app.composer.text().size());
        app.mentionStart = caret;
        app.mentionEnd = caret;
    }
    chooseMention(app, {{}, hit.uin, hit.uid, hit.name});
    app.avatarMenu.open = false;
}

bool handleMentionClick(App &app, const XButtonEvent &mouse)
{
    if (!app.mentionOpen || mouse.button != Button1) return false;
    for (const auto &row : app.mentionRows) {
        if (!row.bounds.contains(mouse.x, mouse.y)) continue;
        chooseMention(app, row);
        return true;
    }
    const auto popup = mentionPopupBox(
        app, static_cast<int>(app.mentionRows.size()));
    if (popup.contains(mouse.x, mouse.y)) return true;
    app.mentionOpen = false;
    return false;
}

bool handleAvatarMenuClick(App &app, const XButtonEvent &mouse)
{
    if (groupReadOnly(app)) return false;
    if (app.avatarMenu.open) {
        if (mouse.button == Button1
            && app.avatarMenu.bounds.contains(mouse.x, mouse.y)) {
            startMentionUser(
                app, {{}, app.avatarMenu.uin, app.avatarMenu.uid,
                      app.avatarMenu.name});
            return true;
        }
        app.avatarMenu.open = false;
        if (mouse.button == Button1) return true;
    }
    if (mouse.button != Button3) return false;
    for (const auto &hit : app.avatarHits) {
        if (!hit.bounds.contains(mouse.x, mouse.y)) continue;
        const int width = 200;
        const int height = 48;
        app.avatarMenu.open = true;
        app.avatarMenu.uin = hit.uin;
        app.avatarMenu.uid = hit.uid;
        app.avatarMenu.name = hit.name;
        app.avatarMenu.bounds = {
            std::clamp(mouse.x, kSidebarWidth + 8,
                       std::max(kSidebarWidth + 8,
                                app.windowWidth - width - 8)),
            std::clamp(mouse.y, kTopBarHeight + 8,
                       std::max(kTopBarHeight + 8,
                                app.windowHeight - height - 8)),
            width, height};
        return true;
    }
    return false;
}

qq::ui::ComposerBox mentionAvatarMenuRow(const App &app)
{
    return {app.avatarMenu.bounds.x + 6, app.avatarMenu.bounds.y + 6,
            app.avatarMenu.bounds.width - 12, 36};
}

ChatItem::Message *messageByUiId(App &app, std::uint64_t uiId)
{
    if (app.selectedChat < 0
        || static_cast<std::size_t>(app.selectedChat) >= app.chats.size()) {
        return nullptr;
    }
    auto &messages = app.chats[app.selectedChat].messages;
    const auto found = std::find_if(
        messages.begin(), messages.end(),
        [uiId](const auto &message) { return message.uiId == uiId; });
    return found == messages.end() ? nullptr : &*found;
}

void startReply(App &app, const ChatItem::Message &source)
{
    if (groupReadOnly(app)) return;
    app.pendingReply.active = true;
    app.pendingReply.quote.sequence = source.sequence;
    app.pendingReply.quote.sender = source.fromUin;
    app.pendingReply.quote.messageId = source.messageId;
    app.pendingReply.quote.senderUid = source.fromUid;
    app.pendingReply.quote.text = source.text.empty()
        ? (source.mediaKind == MediaKind::Voice ? "[语音]"
           : source.mediaKind == MediaKind::Image ? "[图片]"
           : source.mediaKind == MediaKind::Video ? "[视频]"
           : source.mediaKind == MediaKind::File ? "[文件]" : "[消息]")
        : source.text;
    if (app.pendingReply.quote.text.size() > 240) {
        std::size_t end = 240;
        while ((static_cast<unsigned char>(
                    app.pendingReply.quote.text[end]) & 0xc0) == 0x80) {
            --end;
        }
        app.pendingReply.quote.text.resize(end);
        app.pendingReply.quote.text += "…";
    }
    app.pendingReply.senderName = source.outgoing
        ? "我" : source.senderName;
    app.selectedMessageId = source.uiId;
    app.messageMenu.open = false;
    app.composer.setFocused(true);
}

bool jumpToReply(App &app, const qq::ReplyQuote &quote)
{
    if (app.selectedChat < 0
        || static_cast<std::size_t>(app.selectedChat) >= app.chats.size()) {
        return false;
    }
    auto &chat = app.chats[app.selectedChat];
    const auto found = std::find_if(
        chat.messages.begin(), chat.messages.end(),
        [&quote](const auto &message) {
            if (quote.messageId && message.messageId) {
                return message.messageId == quote.messageId;
            }
            return quote.sequence && message.sequence == quote.sequence
                && (!quote.sender || message.fromUin == quote.sender);
        });
    if (found != chat.messages.end()) {
        const auto index = static_cast<std::size_t>(
            std::distance(chat.messages.begin(), found));
        app.selectedMessageId = found->uiId;
        chat.history.scroll =
            chat.messages.size() - std::min(index + 1, chat.messages.size());
        chat.history.scroll = std::min(
            chat.history.scroll,
            chat.messages.empty() ? 0 : chat.messages.size() - 1);
        app.pendingJump.reset();
        app.messageMenu.open = false;
        return true;
    }
    app.pendingJump = quote;
    ensureHistoryLoaded(
        app, static_cast<std::size_t>(app.selectedChat),
        ChatHistory::Trigger::Older);
    return false;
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
    std::size_t sourceStart = 0;
    std::size_t sourceEnd = 0;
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
                lines.back().push_back({
                    {}, face, kFaceSide, start,
                    offset + qq::facePlaceholder.size()});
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
                line.back().text = combined;
                line.back().width = width;
                line.back().sourceEnd = offset;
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
        lines.back().push_back({
            std::move(piece), nullptr, width, start, offset});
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
    drawText(app, font, color, (app.windowWidth - extents.xOff) / 2, y, text);
}

void fillRoundedRectRadii(App &app, int x, int y, int width, int height,
                          int topLeft, int topRight, int bottomRight,
                          int bottomLeft, unsigned long color)
{
    if (width <= 0 || height <= 0) return;
    const int half = std::min(width, height) / 2;
    const int tl = std::clamp(topLeft, 0, half);
    const int tr = std::clamp(topRight, 0, half);
    const int br = std::clamp(bottomRight, 0, half);
    const int bl = std::clamp(bottomLeft, 0, half);

    // Fill each half using its own corner widths. Each side strip starts
    // or ends at the tangent of its arc, not at the opposite corner's.
    const int mid = height / 2;
    const int right = x + width;
    XRectangle rects[6];
    int count = 0;
    const auto addRect = [&](int rx, int ry, int w, int h) {
        if (w > 0 && h > 0) {
            rects[count++] = {static_cast<short>(rx), static_cast<short>(ry),
                              static_cast<unsigned short>(w), static_cast<unsigned short>(h)};
        }
    };
    addRect(x + tl, y, width - tl - tr, mid);
    addRect(x, y + tl, tl, mid - tl);
    addRect(right - tr, y + tr, tr, mid - tr);
    addRect(x + bl, y + mid, width - bl - br, height - mid);
    addRect(x, y + mid, bl, height - mid - bl);
    addRect(right - br, y + mid, br, height - mid - br);
    XSetForeground(app.display, app.gc, color);
    if (count > 0) XFillRectangles(app.display, app.canvas, app.gc, rects, count);
    if (tl > 0) {
        XFillArc(app.display, app.canvas, app.gc, x, y,
                 tl * 2, tl * 2, 90 * 64, 90 * 64);
    }
    if (tr > 0) {
        XFillArc(app.display, app.canvas, app.gc, right - tr * 2, y,
                 tr * 2, tr * 2, 0, 90 * 64);
    }
    if (br > 0) {
        XFillArc(app.display, app.canvas, app.gc,
                 right - br * 2, y + height - br * 2,
                 br * 2, br * 2, 270 * 64, 90 * 64);
    }
    if (bl > 0) {
        XFillArc(app.display, app.canvas, app.gc, x, y + height - bl * 2,
                 bl * 2, bl * 2, 180 * 64, 90 * 64);
    }
}

void fillRoundedRect(App &app, int x, int y, int width, int height,
                     int radius, unsigned long color)
{
    fillRoundedRectRadii(app, x, y, width, height, radius, radius, radius, radius, color);
}

void fillCircle(App &app, int centerX, int centerY, int radius,
                unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XFillArc(app.display, app.canvas, app.gc,
             centerX - radius, centerY - radius,
             radius * 2, radius * 2, 0, 360 * 64);
}

void strokeRoundedRect(App &app, int x, int y, int width, int height,
                       int radius, unsigned long color, int thickness = 1)
{
    if (width <= 0 || height <= 0) return;
    radius = std::clamp(radius, 0, std::min(width, height) / 2);
    XSetForeground(app.display, app.gc, color);
    XSetLineAttributes(app.display, app.gc, thickness, LineSolid, CapRound, JoinRound);
    XDrawLine(app.display, app.canvas, app.gc, x + radius, y, x + width - radius, y);
    XDrawLine(app.display, app.canvas, app.gc,
              x + radius, y + height - 1, x + width - radius, y + height - 1);
    XDrawLine(app.display, app.canvas, app.gc, x, y + radius, x, y + height - radius);
    XDrawLine(app.display, app.canvas, app.gc,
              x + width - 1, y + radius, x + width - 1, y + height - radius);
    XDrawArc(app.display, app.canvas, app.gc, x, y,
             radius * 2, radius * 2, 90 * 64, 90 * 64);
    XDrawArc(app.display, app.canvas, app.gc, x + width - radius * 2, y,
             radius * 2, radius * 2, 0, 90 * 64);
    XDrawArc(app.display, app.canvas, app.gc,
             x + width - radius * 2, y + height - radius * 2,
             radius * 2, radius * 2, 270 * 64, 90 * 64);
    XDrawArc(app.display, app.canvas, app.gc,
             x, y + height - radius * 2, radius * 2, radius * 2, 180 * 64, 90 * 64);
    XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
}

std::string ellipsizeText(App &app, XftFont *font, const std::string &text, int width)
{
    if (width <= 0) return {};
    if (text.empty() || textWidth(app, font, text) <= width) return text;
    std::size_t offset = 0;
    while (offset < text.size()) {
        const std::size_t start = offset;
        decodeUtf8(text, offset);
        if (textWidth(app, font, text.substr(0, start) + "…") > width) {
            return text.substr(0, start) + "…";
        }
    }
    return "…";
}

std::string formatChatTime(std::int64_t epoch)
{
    if (epoch <= 0) return {};
    const std::time_t time = static_cast<std::time_t>(epoch);
    std::tm local{};
    std::tm now{};
    const std::time_t current = std::time(nullptr);
    localtime_r(&time, &local);
    localtime_r(&current, &now);
    char buffer[32]{};
    if (local.tm_year == now.tm_year && local.tm_yday == now.tm_yday) {
        std::strftime(buffer, sizeof(buffer), "%H:%M", &local);
    } else if (local.tm_year == now.tm_year) {
        std::strftime(buffer, sizeof(buffer), "%m/%d", &local);
    } else {
        std::strftime(buffer, sizeof(buffer), "%Y/%m/%d", &local);
    }
    return buffer;
}

std::string formatFileSize(std::uint64_t bytes)
{
    if (bytes == 0) return "大小未知";
    static constexpr std::array<const char *, 5> units{
        "B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < units.size()) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[48]{};
    if (unit == 0) {
        std::snprintf(buffer, sizeof(buffer), "%.0f %s", value, units[unit]);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%.1f %s", value, units[unit]);
    }
    return buffer;
}

std::string formatDownloadSpeed(double bytesPerSecond)
{
    if (bytesPerSecond < 0.1) return "0 B/s";
    return formatFileSize(static_cast<std::uint64_t>(bytesPerSecond)) + "/s";
}

std::string topBarChatName(const ChatItem &chat)
{
    const std::string fallback = chat.type == 82 ? "群聊 " : "QQ ";
    if (chat.name.rfind(fallback, 0) == 0) {
        const std::string suffix = chat.name.substr(fallback.size());
        if (!suffix.empty()
            && std::all_of(suffix.begin(), suffix.end(),
                           [](unsigned char c) { return c >= '0' && c <= '9'; })) {
            return chat.type == 82 ? "群聊" : "好友";
        }
    }
    return chat.name;
}

std::string notificationPreview(std::string text)
{
    for (char &character : text) {
        if (character == '\n' || character == '\r' || character == '\t') {
            character = ' ';
        }
    }
    text.erase(std::unique(text.begin(), text.end(),
                           [](char left, char right) {
                               return left == ' ' && right == ' ';
                           }),
               text.end());
    constexpr std::size_t limit = 180;
    if (text.size() > limit) {
        std::size_t end = limit;
        while (end > 0
               && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) {
            --end;
        }
        text.resize(end);
        text += "…";
    }
    return text;
}

std::optional<qq::ui::NotificationImage> notificationAvatar(
    App &app, const ChatItem &chat)
{
    auto *avatar = avatarFor(app, chat.uin, chat.type);
    if (!avatar || !avatar->image || avatar->image->width <= 0
        || avatar->image->height <= 0) {
        return std::nullopt;
    }
    const int width = avatar->image->width;
    const int height = avatar->image->height;
    if (avatar->pixels.size() < static_cast<std::size_t>(width) * height) {
        return std::nullopt;
    }
    qq::ui::NotificationImage image;
    image.width = width;
    image.height = height;
    image.rgba.resize(static_cast<std::size_t>(width) * height * 4);
    const int radiusSquared = (std::min(width, height) / 2) *
        (std::min(width, height) / 2);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int dx = x * 2 - (width - 1);
            const int dy = y * 2 - (height - 1);
            const std::size_t offset =
                (static_cast<std::size_t>(y) * width + x) * 4;
            if (dx * dx + dy * dy > radiusSquared * 4) continue;
            const std::uint32_t pixel =
                avatar->pixels[static_cast<std::size_t>(y) * width + x];
            image.rgba[offset] = (pixel >> 16) & 0xff;
            image.rgba[offset + 1] = (pixel >> 8) & 0xff;
            image.rgba[offset + 2] = pixel & 0xff;
            image.rgba[offset + 3] = pixel >> 24;
        }
    }
    return image;
}

void notifyIncomingMessage(App &app, const ChatItem &chat,
                           const std::string &sender,
                           const std::string &text)
{
    if (chat.muted) return;
    const std::string body = notificationPreview(text);
    if (body.empty()) return;
    const std::string title = chat.name.empty() ? "QQ 消息" : chat.name;
    const std::string contents = chat.type == 82 && !sender.empty()
        ? sender + "：" + body : body;
    const auto image = notificationAvatar(app, chat);
    app.notifier.notify(title, contents, 0, image ? &*image : nullptr);
}

void drawSearchIcon(App &app, int centerX, int centerY, unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XSetLineAttributes(app.display, app.gc, 2, LineSolid, CapRound, JoinRound);
    XDrawArc(app.display, app.canvas, app.gc,
             centerX - 8, centerY - 8, 13, 13, 0, 360 * 64);
    XDrawLine(app.display, app.canvas, app.gc,
              centerX + 3, centerY + 3, centerX + 9, centerY + 9);
    XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
}

void drawRefreshIcon(App &app, int centerX, int centerY, unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XSetLineAttributes(app.display, app.gc, 2, LineSolid, CapRound, JoinRound);
    XDrawArc(app.display, app.canvas, app.gc,
             centerX - 8, centerY - 8, 16, 16, 40 * 64, 285 * 64);
    XPoint arrow[] = {
        {static_cast<short>(centerX + 4), static_cast<short>(centerY - 10)},
        {static_cast<short>(centerX + 11), static_cast<short>(centerY - 7)},
        {static_cast<short>(centerX + 5), static_cast<short>(centerY - 2)},
    };
    XFillPolygon(app.display, app.canvas, app.gc, arrow, 3, Convex, CoordModeOrigin);
    XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
}

void drawSendIcon(App &app, int centerX, int centerY, unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XPoint plane[] = {
        {static_cast<short>(centerX - 8), static_cast<short>(centerY - 8)},
        {static_cast<short>(centerX + 10), static_cast<short>(centerY)},
        {static_cast<short>(centerX - 8), static_cast<short>(centerY + 8)},
        {static_cast<short>(centerX - 5), static_cast<short>(centerY)},
    };
    XFillPolygon(app.display, app.canvas, app.gc, plane, 4, Nonconvex, CoordModeOrigin);
}

void drawPaperclipIcon(App &app, int centerX, int centerY, unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XSetLineAttributes(app.display, app.gc, 2, LineSolid, CapRound, JoinRound);
    XPoint clip[] = {
        {static_cast<short>(centerX - 8), static_cast<short>(centerY - 1)},
        {static_cast<short>(centerX + 1), static_cast<short>(centerY - 10)},
        {static_cast<short>(centerX + 8), static_cast<short>(centerY - 3)},
        {static_cast<short>(centerX - 2), static_cast<short>(centerY + 7)},
        {static_cast<short>(centerX - 6), static_cast<short>(centerY + 3)},
        {static_cast<short>(centerX + 2), static_cast<short>(centerY - 5)},
        {static_cast<short>(centerX + 4), static_cast<short>(centerY - 3)},
        {static_cast<short>(centerX - 2), static_cast<short>(centerY + 3)},
    };
    XDrawLines(app.display, app.canvas, app.gc, clip, std::size(clip),
               CoordModeOrigin);
    XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
}

void drawPinIcon(App &app, int centerX, int centerY, unsigned long color)
{
    XPoint pin[] = {
        {-4, -8}, {4, -8}, {4, -6}, {3, -6}, {3, -1}, {6, 2}, {6, 4},
        {1, 4}, {1, 7}, {0, 8}, {-1, 7}, {-1, 4},
        {-6, 4}, {-6, 2}, {-3, -1}, {-3, -6}, {-4, -6},
    };
    for (auto &point : pin) {
        point.x += centerX;
        point.y += centerY;
    }
    XSetForeground(app.display, app.gc, color);
    XFillPolygon(app.display, app.canvas, app.gc, pin, std::size(pin), Nonconvex, CoordModeOrigin);
}

void drawQqMark(App &app, int centerX, int centerY, unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XSetLineAttributes(app.display, app.gc, 2, LineSolid, CapRound, JoinRound);
    XDrawArc(app.display, app.canvas, app.gc,
             centerX - 16, centerY - 14, 32, 26, 0, 360 * 64);
    XDrawLine(app.display, app.canvas, app.gc,
              centerX - 9, centerY + 11, centerX - 13, centerY + 17);
    XDrawLine(app.display, app.canvas, app.gc,
              centerX - 13, centerY + 17, centerX - 4, centerY + 13);
    XFillArc(app.display, app.canvas, app.gc,
             centerX - 8, centerY - 6, 4, 4, 0, 360 * 64);
    XFillArc(app.display, app.canvas, app.gc,
             centerX + 4, centerY - 6, 4, 4, 0, 360 * 64);
    XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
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
        return error ? std::filesystem::path{} : executable.parent_path() / "resources" / "qq-faces";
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

std::uint32_t blendMediaPixel(std::uint32_t pixel)
{
    const std::uint32_t alpha = pixel >> 24;
    if (alpha == 255) return pixel & 0xffffffU;
    const std::uint32_t rest = 255 - alpha;
    std::uint32_t result = 0;
    for (const unsigned shift : {0, 8, 16}) {
        const auto foreground = (pixel >> shift) & 255;
        const auto background = (kPhotoBackdrop >> shift) & 255;
        result |= ((foreground * alpha + background * rest + 127) / 255) << shift;
    }
    return result;
}

std::unique_ptr<MediaImage> makeMediaImage(
    App &app, const std::vector<std::uint8_t> &encoded,
    int maximumWidth = 300, int maximumHeight = 190)
{
    if (encoded.empty()) return nullptr;
    if (qq::ui::isGif(encoded)) {
        auto decoded = qq::ui::decodeGif(encoded, maximumWidth, maximumHeight);
        if (!decoded || decoded->frames.empty()) return nullptr;
        auto result = std::make_unique<MediaImage>();
        result->width = decoded->width;
        result->height = decoded->height;
        result->frames = std::move(decoded->frames);
        for (auto &frame : result->frames) {
            for (auto &pixel : frame.pixels) pixel = blendMediaPixel(pixel);
        }
        result->pixels = result->frames.front().pixels;
        result->image = XCreateImage(
            app.display, app.visual, DefaultDepth(app.display, 0), ZPixmap, 0,
            reinterpret_cast<char *>(result->pixels.data()),
            result->width, result->height, 32, 0);
        if (!result->image) return nullptr;
        result->image->red_mask = 0xff0000;
        result->image->green_mask = 0xff00;
        result->image->blue_mask = 0xff;
        return result;
    }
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

bool advanceMediaFrame(MediaImage &image, Clock::time_point now)
{
    if (image.frames.size() <= 1 || !image.image) return false;
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - image.frameStarted);
    bool advanced = false;
    for (std::size_t steps = 0; steps < image.frames.size(); ++steps) {
        const int delay = std::max(20, image.frames[image.frameIndex].delayMs);
        if (elapsed.count() < delay) break;
        elapsed -= std::chrono::milliseconds(delay);
        image.frameIndex = (image.frameIndex + 1) % image.frames.size();
        advanced = true;
    }
    if (!advanced) return false;
    image.pixels = image.frames[image.frameIndex].pixels;
    image.image->data = reinterpret_cast<char *>(image.pixels.data());
    image.frameStarted = now;
    return true;
}

int mediaFrameDelay(const MediaImage *image, Clock::time_point now)
{
    if (!image || image->frames.size() <= 1) return -1;
    const int delay = std::max(20, image->frames[image->frameIndex].delayMs);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - image->frameStarted);
    return static_cast<int>(std::clamp<std::int64_t>(
        delay - elapsed.count(), 0, delay));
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
            fillCircle(app, centerX, centerY, radius, kPrimaryContainer);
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
    constexpr unsigned long colors[] = {
        0x387daf, 0x967042, 0x487d73, 0x8464a7, 0xa0516b, 0x566ba9};
    const auto color = colors[std::hash<std::string>{}(fallback) % std::size(colors)];
    fillCircle(app, centerX, centerY, radius, color);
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
             centerX - extents.xOff / 2, centerY + 6, initial);
}

void renderLogin(App &app)
{
    const int width = app.windowWidth;
    const int height = app.windowHeight;
    const int cardWidth = std::min(kLoginWidth - 64, std::max(0, width - 64));
    const int cardHeight = std::min(kLoginHeight - 64, std::max(0, height - 64));
    const int cardY = (height - cardHeight) / 2;
    const int centerX = width / 2;

    XSetForeground(app.display, app.gc, rgb(kSurface));
    XFillRectangle(app.display, app.canvas, app.gc, 0, 0, width, height);

    fillCircle(app, centerX, cardY + 46, 30, kPrimary);
    drawQqMark(app, centerX, cardY + 46, kOnPrimary);
    drawText(app, app.titleFont, app.textColor,
             centerX - textWidth(app, app.titleFont, "登录 QQ") / 2,
             cardY + 103, "登录 QQ");
    const std::string subtitle = "打开手机 QQ，使用扫一扫";
    drawText(app, app.bodyFont, app.mutedColor,
             centerX - textWidth(app, app.bodyFont, subtitle) / 2,
             cardY + 123, subtitle);

    fillRoundedRect(app, centerX - 162, cardY + 144, 324, 324, 16,
                    app.qrImage ? 0xffffff : kSurfaceContainerHigh);

    if (app.qrImage) {
        fillRoundedRect(app, centerX - 150, cardY + 156, 300, 300, 12, 0xffffff);
        XPutImage(app.display, app.canvas, app.gc, app.qrImage,
                  0, 0, centerX - 150, cardY + 156, 300, 300);
    } else {
        fillCircle(app, centerX, cardY + 290, 26, kSurfaceContainerHigh);
        drawRefreshIcon(app, centerX, cardY + 290, kPrimary);
        const std::string loading = app.connection == QqLoginApi::State::Failed
            ? "请刷新二维码" : "正在加载二维码…";
        drawText(app, app.bodyFont, app.mutedColor,
                 centerX - textWidth(app, app.bodyFont, loading) / 2,
                 cardY + 338, loading);
    }

    const auto status = ellipsizeText(app, app.bodyFont, app.status,
                                      std::max(80, cardWidth - 32));
    drawText(app, app.bodyFont, app.mutedColor,
             centerX - textWidth(app, app.bodyFont, status) / 2,
             cardY + 494, status);

    const auto refresh = refreshButton(app);
    fillRoundedRect(app, refresh.x, refresh.y, refresh.width, refresh.height,
                    10, kPrimary);
    drawRefreshIcon(app, refresh.x + 27, refresh.y + 22, kOnPrimary);
    drawText(app, app.bodyFont, app.onPrimaryColor,
             refresh.x + 48, refresh.y + 27, "刷新二维码");
    XFlush(app.display);
}

void ensureMainBuffer(App &app)
{
    if (app.page != Page::Main) return;
    if (app.mainBuffer && app.bufferWidth == app.windowWidth
        && app.bufferHeight == app.windowHeight) {
        return;
    }
    if (app.mainBuffer) XFreePixmap(app.display, app.mainBuffer);
    app.mainBuffer = XCreatePixmap(
        app.display, app.window, app.windowWidth, app.windowHeight,
        DefaultDepth(app.display, DefaultScreen(app.display)));
    app.bufferWidth = app.windowWidth;
    app.bufferHeight = app.windowHeight;
    app.canvas = app.mainBuffer;
    XftDrawChange(app.textDraw, app.canvas);
}

qq::ui::ComposerBox forwardWindowCloseButton(const App::ForwardViewer &viewer)
{
    return {viewer.width - 52, 18, 32, 32};
}

void drawForwardWindow(App &app, App::ForwardViewer &viewer)
{
    if (!viewer.open || viewer.window == None) return;
    if (!viewer.buffer) {
        viewer.buffer = XCreatePixmap(
            app.display, viewer.window, viewer.width, viewer.height,
            DefaultDepth(app.display, DefaultScreen(app.display)));
    }
    const Drawable savedCanvas = app.canvas;
    app.canvas = viewer.buffer;
    XftDrawChange(app.textDraw, app.canvas);
    viewer.photoCards.clear();
    viewer.fileCards.clear();
    viewer.voiceCards.clear();
    viewer.nestedCards.clear();

    XSetForeground(app.display, app.gc, rgb(kSurface));
    XFillRectangle(app.display, app.canvas, app.gc,
                   0, 0, viewer.width, viewer.height);
    XSetForeground(app.display, app.gc, rgb(kSurfaceContainer));
    XFillRectangle(app.display, app.canvas, app.gc,
                   0, 0, viewer.width, 64);
    drawText(app, app.titleFont, app.textColor, 24, 39,
             ellipsizeText(app, app.titleFont, viewer.title,
                           viewer.width - 96));
    const auto close = forwardWindowCloseButton(viewer);
    fillCircle(app, close.x + close.width / 2,
               close.y + close.height / 2, 16, kSurfaceContainerHigh);
    XSetForeground(app.display, app.gc, kOnSurfaceVariant);
    XSetLineAttributes(app.display, app.gc, 2, LineSolid,
                       CapRound, JoinRound);
    XDrawLine(app.display, app.canvas, app.gc,
              close.x + 11, close.y + 11, close.x + 21, close.y + 21);
    XDrawLine(app.display, app.canvas, app.gc,
              close.x + 21, close.y + 11, close.x + 11, close.y + 21);
    XSetLineAttributes(app.display, app.gc, 0, LineSolid,
                       CapButt, JoinMiter);

    const int listY = 72;
    const int listHeight = viewer.height - 92;
    if (viewer.loading) {
        const std::string text = "正在加载聊天记录…";
        drawText(app, app.bodyFont, app.mutedColor,
                 (viewer.width - textWidth(app, app.bodyFont, text)) / 2,
                 viewer.height / 2, text);
    } else if (!viewer.error.empty()) {
        const std::string text = ellipsizeText(
            app, app.bodyFont, viewer.error, viewer.width - 60);
        drawText(app, app.bodyFont, app.errorColor,
                 (viewer.width - textWidth(app, app.bodyFont, text)) / 2,
                 viewer.height / 2, text);
    } else {
        XRectangle clip{0, static_cast<short>(listY),
                        static_cast<unsigned short>(viewer.width),
                        static_cast<unsigned short>(listHeight)};
        XSetClipRectangles(app.display, app.gc, 0, 0, &clip, 1, Unsorted);
        int contentHeight = 8;
        for (const auto &item : viewer.items) {
            const bool media = item.kind == MediaKind::Image
                || item.kind == MediaKind::Video;
            const bool voice = item.kind == MediaKind::Voice;
            const bool nested = !item.forwardResId.empty();
            int rowHeight = 42;
            if (media) {
                rowHeight += 174;
            } else if (voice) {
                rowHeight += 72;
            } else if (item.kind == MediaKind::File) {
                rowHeight += 92;
            } else if (nested) {
                rowHeight += 92;
            } else {
                ChatItem::Message wrapped;
                wrapped.text = item.text.empty()
                    ? "[消息内容不可用]" : item.text;
                wrapped.faces = item.faces;
                rowHeight += static_cast<int>(
                    wrapMessageText(app, wrapped, viewer.width - 170).size())
                    * 21 + 36;
            }
            contentHeight += rowHeight + 14;
        }
        const int maximumScroll = std::max(0, contentHeight - listHeight);
        viewer.scroll = std::clamp(viewer.scroll, 0, maximumScroll);
        int y = listY + 8 - viewer.scroll;
        for (const auto &item : viewer.items) {
            const bool media = item.kind == MediaKind::Image
                || item.kind == MediaKind::Video;
            const bool voice = item.kind == MediaKind::Voice;
            const bool nested = !item.forwardResId.empty();
            int rowHeight = 42;
            if (media) rowHeight += 174;
            else if (voice) rowHeight += 72;
            else if (item.kind == MediaKind::File) rowHeight += 92;
            else if (nested) rowHeight += 92;
            else {
                ChatItem::Message wrapped;
                wrapped.text = item.text.empty()
                    ? "[消息内容不可用]" : item.text;
                wrapped.faces = item.faces;
                rowHeight += static_cast<int>(
                    wrapMessageText(app, wrapped, viewer.width - 170).size())
                    * 21 + 36;
            }
            if (y + rowHeight >= listY && y < listY + listHeight) {
                fillRoundedRect(app, 14, y + 3, viewer.width - 28,
                                rowHeight - 6, 16, kSurfaceContainerLow);
                AvatarImage *avatar = item.outgoing
                    ? avatarFor(app, app.selfUin, 166)
                    : avatarFor(app, item.fromUin, 166);
                drawAvatar(app, avatar, 40, y + 30, 18,
                           item.sender.empty() ? "Q" : item.sender);
                const std::string sender = item.sender.empty()
                    ? (item.outgoing ? "我" : "QQ 用户") : item.sender;
                drawText(app, app.bodyFont, app.textColor, 68, y + 27,
                         ellipsizeText(app, app.bodyFont, sender,
                                       viewer.width - 200));
                drawText(app, app.bodyFont, app.mutedColor,
                         viewer.width - 116, y + 27,
                         formatChatTime(item.time));

                if (media) {
                    const qq::ui::ComposerBox card{
                        68, y + 40, 220, 160};
                    fillRoundedRect(app, card.x, card.y, card.width,
                                    card.height, 14, kSurfaceContainerHighest);
                    auto *thumbnail = app.thumbnails.get(item.mediaId);
                    if (item.mediaId && ((item.kind == MediaKind::Image
                                          && !item.mediaUrl.empty())
                                         || (item.kind == MediaKind::Video
                                             && !item.mediaDownloadUrl.empty()))
                        && !app.thumbnails.images.contains(item.mediaId)) {
                        ImageKind kind = item.animated
                            ? ImageKind::AnimatedThumbnail
                            : ImageKind::Thumbnail;
                        std::string url = item.mediaUrl;
                        if (item.kind == MediaKind::Video) {
                            kind = ImageKind::VideoThumbnail;
                            url = item.mediaDownloadUrl;
                        }
                        app.assetLoader.request({kind, item.mediaId}, url);
                    }
                    if (thumbnail) {
                        advanceMediaFrame(*thumbnail, Clock::now());
                        drawFittedPhoto(
                            app, *thumbnail,
                            {card.x + 3, card.y + 3,
                             card.width - 6, card.height - 6});
                    } else {
                        const std::string hint = item.kind == MediaKind::Video
                            ? "视频封面加载中…" : "图片加载中…";
                        drawText(app, app.bodyFont, app.mutedColor,
                                 card.x + (card.width
                                     - textWidth(app, app.bodyFont, hint)) / 2,
                                 card.y + 86, hint);
                    }
                    if (item.kind == MediaKind::Video) {
                        fillCircle(app, card.x + card.width / 2,
                                   card.y + card.height / 2, 22, kPrimary);
                        XPoint play[] = {
                            {static_cast<short>(card.x + card.width / 2 - 6),
                             static_cast<short>(card.y + card.height / 2 - 9)},
                            {static_cast<short>(card.x + card.width / 2 - 6),
                             static_cast<short>(card.y + card.height / 2 + 9)},
                            {static_cast<short>(card.x + card.width / 2 + 9),
                             static_cast<short>(card.y + card.height / 2)},
                        };
                        XSetForeground(app.display, app.gc, kOnPrimary);
                        XFillPolygon(app.display, app.canvas, app.gc,
                                     play, 3, Convex, CoordModeOrigin);
                    }
                    viewer.photoCards.push_back({
                        card, item.mediaId, item.mediaUrl,
                        item.mediaDownloadUrl, item.kind});
                    if (!item.fileName.empty()) {
                        drawText(app, app.bodyFont, app.mutedColor,
                                 card.x + card.width + 18, card.y + 32,
                                 ellipsizeText(app, app.bodyFont,
                                               item.fileName,
                                               viewer.width - card.width - 110));
                        if (item.fileSize) {
                            drawText(app, app.bodyFont, app.mutedColor,
                                     card.x + card.width + 18, card.y + 56,
                                     formatFileSize(item.fileSize));
                        }
                    }
                } else if (item.kind == MediaKind::File) {
                    const int cardWidth =
                        std::min(380, viewer.width - 100);
                    const qq::ui::ComposerBox card{
                        68, y + 40, cardWidth, 80};
                    fillRoundedRect(app, card.x, card.y, card.width,
                                    card.height, 12, kSurfaceContainerHighest);
                    drawText(app, app.titleFont, app.textColor,
                             card.x + 16, card.y + 30,
                             ellipsizeText(app, app.titleFont,
                                           item.fileName.empty()
                                               ? "QQ 文件" : item.fileName,
                                           card.width - 32));
                    std::string detail = formatFileSize(item.fileSize);
                    if (const auto snapshot =
                            app.fileDownloader.snapshot(item.mediaId)) {
                        if (snapshot->state
                            == qq::ui::FileDownloader::State::Downloading) {
                            detail = formatDownloadSpeed(
                                snapshot->bytesPerSecond);
                        } else if (snapshot->state
                                   == qq::ui::FileDownloader::State::Completed) {
                            detail = "已下载";
                        } else if (snapshot->state
                                   == qq::ui::FileDownloader::State::Failed) {
                            detail = snapshot->error;
                        }
                    } else {
                        detail += " · 点击下载";
                    }
                    drawText(app, app.bodyFont, app.mutedColor,
                             card.x + 16, card.y + 55,
                             ellipsizeText(app, app.bodyFont, detail,
                                           card.width - 32));
                    viewer.fileCards.push_back({
                        card, item.mediaId, item.mediaDownloadUrl,
                        item.fileName, item.fileId, item.fileUuid,
                        item.fileHash, item.fileMd5, item.fileSize,
                        0, 0});
                } else if (voice) {
                    const int cardWidth =
                        std::min(300, viewer.width - 100);
                    const qq::ui::ComposerBox card{
                        68, y + 40, cardWidth, 42};
                    fillRoundedRect(app, card.x, card.y, card.width,
                                    card.height, 12,
                                    kSurfaceContainerHighest);
                    const auto voiceId = forwardedVoiceId(item.mediaId);
                    const auto snapshot = app.voiceAudio.snapshot(voiceId);
                    const bool active = app.activeVoiceId == voiceId;
                    const bool playing = active && app.voicePlayer
                        && !app.voicePlayer->failed()
                        && !app.voicePlayer->ended()
                        && !app.voicePlayer->paused();
                    const int controlX = card.x + 22;
                    const int controlY = card.y + card.height / 2;
                    fillCircle(app, controlX, controlY, 13, kPrimary);
                    XSetForeground(app.display, app.gc, kOnPrimary);
                    if (playing) {
                        XFillRectangle(app.display, app.canvas, app.gc,
                                       controlX - 5, controlY - 6, 3, 12);
                        XFillRectangle(app.display, app.canvas, app.gc,
                                       controlX + 2, controlY - 6, 3, 12);
                    } else {
                        XPoint play[] = {
                            {static_cast<short>(controlX - 4),
                             static_cast<short>(controlY - 7)},
                            {static_cast<short>(controlX - 4),
                             static_cast<short>(controlY + 7)},
                            {static_cast<short>(controlX + 7),
                             static_cast<short>(controlY)},
                        };
                        XFillPolygon(app.display, app.canvas, app.gc,
                                     play, 3, Convex, CoordModeOrigin);
                    }
                    for (int index = 0; index < 10; ++index) {
                        static constexpr std::array<int, 10> wave{
                            7, 14, 9, 18, 11, 16, 8, 13, 6, 10};
                        fillRoundedRect(
                            app, card.x + 46 + index * 9,
                            controlY - wave[index] / 2, 2,
                            wave[index], 1, kOnSurfaceVariant);
                    }
                    std::uint32_t duration = item.voiceDuration;
                    if (snapshot && snapshot->duration != 0) {
                        duration = snapshot->duration;
                    }
                    std::string detail = duration == 0
                        ? "语音" : std::to_string(duration) + "\"";
                    if (app.unavailableVoiceId == voiceId) {
                        detail = "音频不可用";
                    } else if (snapshot) {
                        if (snapshot->state
                            == qq::ui::VoiceAudio::State::Loading) {
                            detail = "加载中…";
                        } else if (snapshot->state
                                   == qq::ui::VoiceAudio::State::Failed) {
                            detail = "失败 · 重试";
                        }
                    }
                    drawText(app, app.bodyFont, app.mutedColor,
                             card.x + card.width - 12
                                 - textWidth(app, app.bodyFont, detail),
                             card.y + 26, detail);
                    viewer.voiceCards.push_back({
                        card, voiceId, item.mediaId, item.mediaUrl,
                        item.voiceDuration});
                } else if (nested) {
                    const int cardWidth =
                        std::min(390, viewer.width - 100);
                    const qq::ui::ComposerBox card{
                        68, y + 40, cardWidth, 78};
                    fillRoundedRect(app, card.x, card.y, card.width,
                                    card.height, 14, kSurfaceContainerHighest);
                    fillRoundedRect(app, card.x + 12, card.y + 13,
                                    46, 46, 13, kPrimaryContainer);
                    XSetForeground(app.display, app.gc, kPrimary);
                    XSetLineAttributes(app.display, app.gc, 2, LineSolid,
                                       CapRound, JoinRound);
                    XDrawRectangle(app.display, app.canvas, app.gc,
                                   card.x + 22, card.y + 23, 22, 26);
                    XDrawLine(app.display, app.canvas, app.gc,
                              card.x + 26, card.y + 30,
                              card.x + 40, card.y + 30);
                    XDrawLine(app.display, app.canvas, app.gc,
                              card.x + 26, card.y + 35,
                              card.x + 40, card.y + 35);
                    XSetLineAttributes(app.display, app.gc, 0, LineSolid,
                                       CapButt, JoinMiter);
                    std::string title = item.text;
                    constexpr std::string_view prefix = "[聊天记录] ";
                    if (title.starts_with(prefix)) title.erase(0, prefix.size());
                    if (title.empty() || title == "[聊天记录]") {
                        title = "聊天记录";
                    }
                    drawText(app, app.titleFont, app.textColor,
                             card.x + 70, card.y + 30,
                             ellipsizeText(app, app.titleFont, title,
                                           card.width - 92));
                    drawText(app, app.bodyFont, app.mutedColor,
                             card.x + 70, card.y + 52,
                             "点击查看聊天记录");
                    viewer.nestedCards.push_back({
                        card, item.mediaId, item.forwardResId, title});
                } else {
                    ChatItem::Message wrapped;
                    wrapped.text = item.text.empty()
                        ? "[消息内容不可用]" : item.text;
                    wrapped.faces = item.faces;
                    const auto lines =
                        wrapMessageText(app, wrapped, viewer.width - 170);
                    const int bubbleHeight =
                        static_cast<int>(lines.size()) * 21 + 20;
                    fillRoundedRect(app, 68, y + 40, viewer.width - 110,
                                    bubbleHeight, 14, kSurfaceContainerHighest);
                    int lineY = y + 61;
                    for (const auto &line : lines) {
                        int lineX = 82;
                        for (const auto &run : line) {
                            if (run.face) {
                                drawFace(app, *run.face, lineX, lineY - 15,
                                         kSurfaceContainerHighest);
                            } else {
                                drawText(app, app.bodyFont, app.textColor,
                                         lineX, lineY, run.text);
                            }
                            lineX += run.width;
                        }
                        lineY += 21;
                    }
                }
            }
            y += rowHeight + 14;
        }
        XSetClipMask(app.display, app.gc, None);
    }
    XCopyArea(app.display, app.canvas, viewer.window, app.gc,
              0, 0, viewer.width, viewer.height, 0, 0);
    app.canvas = savedCanvas;
    XftDrawChange(app.textDraw, app.canvas);
    XFlush(app.display);
}

enum class MessageMenuAction {
    Reply, Recall, Copy, JumpQuote, ToggleSelect
};

bool canRecallMessage(const App &app, const ChatItem &chat,
                      const ChatItem::Message &message)
{
    if (message.recalled || message.recalling || message.sequence == 0) {
        return false;
    }
    const bool withinTwoMinutes =
        std::time(nullptr) - message.time <= 120;
    if (chat.type != 82) {
        return message.outgoing && withinTwoMinutes;
    }
    const auto roles = app.groupPermissions.find(chat.uin);
    if (roles == app.groupPermissions.end()) {
        return message.outgoing && withinTwoMinutes;
    }
    const auto self = roles->second.find(app.selfUin);
    const auto target = roles->second.find(message.fromUin);
    const int selfRole = self == roles->second.end() ? 0 : self->second;
    const int targetRole = target == roles->second.end() ? 0 : target->second;
    if (selfRole == 1) return true;
    if (selfRole == 2 && targetRole != 1) return true;
    return message.outgoing && withinTwoMinutes;
}

std::vector<std::pair<std::string, MessageMenuAction>>
messageMenuEntries(const ChatItem::Message &message, bool selected,
                   bool canRecall, bool canReply)
{
    std::vector<std::pair<std::string, MessageMenuAction>> entries{
    };
    if (canReply && !message.recalled) {
        entries.push_back({"回复", MessageMenuAction::Reply});
    }
    if (canRecall) {
        entries.push_back({"撤回", MessageMenuAction::Recall});
    }
    if (!message.recalled) {
        entries.push_back({"复制", MessageMenuAction::Copy});
    }
    if (message.reply && !message.recalled) {
        entries.push_back({"跳转到原消息", MessageMenuAction::JumpQuote});
    }
    entries.push_back({
        selected ? "取消选择" : "选择消息",
        MessageMenuAction::ToggleSelect});
    return entries;
}

std::optional<std::size_t> textLayoutOrder(
    const App &app, std::uint64_t uiId)
{
    for (std::size_t index = 0; index < app.messageTextLayouts.size(); ++index) {
        if (app.messageTextLayouts[index].uiId == uiId) return index;
    }
    return std::nullopt;
}

bool hasTextSelection(const App &app)
{
    return app.textAnchor && app.textFocus
        && (app.textAnchor->uiId != app.textFocus->uiId
            || app.textAnchor->offset != app.textFocus->offset);
}

std::optional<App::TextPosition> textPositionAt(
    App &app, int x, int y)
{
    for (const auto &layout : app.messageTextLayouts) {
        for (const auto &run : layout.runs) {
            if (y < run.bounds.y - 3 || y >= run.bounds.y + run.bounds.height + 3) {
                continue;
            }
            if (x <= run.bounds.x) return App::TextPosition{layout.uiId, run.start};
            if (x >= run.bounds.x + run.bounds.width) {
                return App::TextPosition{layout.uiId, run.end};
            }
            const std::string local = layout.text.substr(
                run.start, run.end - run.start);
            std::size_t offset = 0;
            std::size_t previous = 0;
            int previousWidth = 0;
            while (offset < local.size()) {
                const std::size_t start = offset;
                decodeUtf8(local, offset);
                const int width = textWidth(app, app.bodyFont,
                                            local.substr(0, offset));
                if (x < run.bounds.x + (previousWidth + width) / 2) {
                    return App::TextPosition{
                        layout.uiId, run.start + previous};
                }
                previous = offset;
                previousWidth = width;
            }
            return App::TextPosition{layout.uiId, run.end};
        }
    }
    for (const auto &hit : app.messageHits) {
        if (!hit.bounds.contains(x, y)) continue;
        const auto order = textLayoutOrder(app, hit.uiId);
        if (!order) continue;
        const auto &layout = app.messageTextLayouts[*order];
        if (layout.runs.empty()) {
            return App::TextPosition{hit.uiId, 0};
        }
        if (x < layout.runs.front().bounds.x) {
            return App::TextPosition{hit.uiId, layout.runs.front().start};
        }
        return App::TextPosition{hit.uiId, layout.runs.back().end};
    }
    return std::nullopt;
}

std::optional<std::pair<std::size_t, std::size_t>> selectedRunRange(
    const App &app, std::size_t layoutIndex,
    const App::TextRunHit &run)
{
    if (!app.textAnchor || !app.textFocus) return std::nullopt;
    const auto anchorOrder = textLayoutOrder(app, app.textAnchor->uiId);
    const auto focusOrder = textLayoutOrder(app, app.textFocus->uiId);
    if (!anchorOrder || !focusOrder) return std::nullopt;
    App::TextPosition first = *app.textAnchor;
    App::TextPosition last = *app.textFocus;
    std::size_t firstOrder = *anchorOrder;
    std::size_t lastOrder = *focusOrder;
    if (firstOrder > lastOrder
        || (firstOrder == lastOrder && first.offset > last.offset)) {
        std::swap(first, last);
        std::swap(firstOrder, lastOrder);
    }
    if (layoutIndex < firstOrder || layoutIndex > lastOrder) {
        return std::nullopt;
    }
    const auto &layout = app.messageTextLayouts[layoutIndex];
    const std::size_t messageStart =
        layoutIndex == firstOrder ? first.offset : 0;
    const std::size_t messageEnd =
        layoutIndex == lastOrder ? last.offset : layout.text.size();
    if (messageEnd <= messageStart) return std::nullopt;
    const std::size_t start = std::max(run.start, messageStart);
    const std::size_t end = std::min(run.end, messageEnd);
    if (end <= start) return std::nullopt;
    return std::pair{start, end};
}

std::string selectedMessageText(const App &app)
{
    if (!hasTextSelection(app)) return {};
    const auto anchorOrder = textLayoutOrder(app, app.textAnchor->uiId);
    const auto focusOrder = textLayoutOrder(app, app.textFocus->uiId);
    if (!anchorOrder || !focusOrder) return {};
    App::TextPosition first = *app.textAnchor;
    App::TextPosition last = *app.textFocus;
    std::size_t firstOrder = *anchorOrder;
    std::size_t lastOrder = *focusOrder;
    if (firstOrder > lastOrder
        || (firstOrder == lastOrder && first.offset > last.offset)) {
        std::swap(first, last);
        std::swap(firstOrder, lastOrder);
    }
    std::string result;
    for (std::size_t index = firstOrder; index <= lastOrder; ++index) {
        const auto &layout = app.messageTextLayouts[index];
        const std::size_t start =
            index == firstOrder ? std::min(first.offset, layout.text.size()) : 0;
        const std::size_t end =
            index == lastOrder ? std::min(last.offset, layout.text.size())
                               : layout.text.size();
        if (end > start) {
            if (!result.empty()) result.push_back('\n');
            result.append(layout.text.substr(start, end - start));
        }
    }
    return result;
}

qq::ui::ComposerBox messageMenuItemBox(const App &app, int index)
{
    return {app.messageMenu.bounds.x + 6,
            app.messageMenu.bounds.y + 6 + index * 42,
            app.messageMenu.bounds.width - 12, 38};
}

void drawMessageContextMenu(App &app)
{
    if (!app.messageMenu.open || app.selectedChat < 0
        || static_cast<std::size_t>(app.selectedChat) >= app.chats.size()) {
        return;
    }
    const auto &chat = app.chats[app.selectedChat];
    const auto message = std::find_if(
        chat.messages.begin(), chat.messages.end(),
        [&app](const auto &entry) {
            return entry.uiId == app.messageMenu.uiId;
        });
    if (message == chat.messages.end()) return;
    const auto entries = messageMenuEntries(
        *message, app.selectedMessageId == message->uiId,
        canRecallMessage(app, chat, *message), !groupReadOnly(app));
    fillRoundedRect(app, app.messageMenu.bounds.x, app.messageMenu.bounds.y,
                    app.messageMenu.bounds.width,
                    app.messageMenu.bounds.height,
                    14, kSurfaceContainerHighest);
    strokeRoundedRect(app, app.messageMenu.bounds.x,
                      app.messageMenu.bounds.y,
                      app.messageMenu.bounds.width,
                      app.messageMenu.bounds.height,
                      14, kOutlineVariant);
    for (int index = 0; index < static_cast<int>(entries.size()); ++index) {
        const auto item = messageMenuItemBox(app, index);
        drawText(app, app.bodyFont, app.textColor,
                 item.x + 12, item.y + 24, entries[index].first);
    }
}

qq::ui::ComposerBox connectionAction(const App &app)
{
    if (app.connection == QqLoginApi::State::Offline) return {kSidebarWidth - 78, 10, 64, 44};
    return {app.windowWidth / 2 - 88, app.windowHeight / 2 + 42, 176, 44};
}

void drawSignOutDialog(App &app)
{
    const int x = app.windowWidth / 2, y = app.windowHeight / 2;
    const int width = std::clamp(app.windowWidth - 32, 240, 432);
    fillRoundedRect(app, x - width / 2, y - 110, width, 220, 28, kSurfaceContainerHigh);
    strokeRoundedRect(app, x - width / 2, y - 110, width, 220, 28, kOutlineVariant);
    auto line = [&](XftFont *font, XftColor &color, int baseline, const std::string &text) {
        const auto label = ellipsizeText(app, font, text, width - 40);
        drawText(app, font, color, x - textWidth(app, font, label) / 2, y + baseline, label);
    };
    line(app.titleFont, app.errorColor, -58, "已下线");
    line(app.bodyFont, app.textColor, -20, app.status);
    line(app.bodyFont, app.mutedColor, 8, "重新登录将清空本次未发送的草稿");
    const auto button = connectionAction(app);
    fillRoundedRect(app, button.x, button.y, button.width, button.height, 22, kPrimary);
    line(app.bodyFont, app.onPrimaryColor, 69, "重新扫码登录");
}

constexpr qq::ui::ComposerBox searchBox{62, 10, kSidebarWidth - 76, 44};
constexpr int kFilterHeight = 44;
constexpr int kFilterY = kChatRowStart - kFilterHeight;

void drawSidebar(App &app)
{
    const bool online = app.connection == QqLoginApi::State::Succeeded;
    const bool retry = app.connection == QqLoginApi::State::Offline;
    const bool pending = app.connection == QqLoginApi::State::Reconnecting;
    drawAvatar(app, avatarFor(app, app.selfUin, 166), 31, 32, 20, "Q");
    fillCircle(app, 46, 46, 7, kSurfaceContainerLow);
    fillCircle(app, 46, 46, 5, online ? 0x54d984 : pending ? kPrimary : kError);
    if (online) {
        fillRoundedRect(app, searchBox.x, searchBox.y, searchBox.width, searchBox.height,
                        22, kSurfaceContainerHigh);
        drawSearchIcon(app, 84, 32, kOnSurfaceVariant);
        if (app.searching) {
            strokeRoundedRect(app, searchBox.x, searchBox.y, searchBox.width, 44, 22, kPrimary);
            drawText(app, app.bodyFont, app.textColor, 104, 37,
                     ellipsizeText(app, app.bodyFont, app.searchQuery + "│", kSidebarWidth - 165));
            drawText(app, app.titleFont, app.mutedColor, kSidebarWidth - 42, 38, "×");
        } else {
            drawText(app, app.bodyFont, app.mutedColor, 104, 37, "搜索会话");
            drawText(app, app.smallFont, app.mutedColor, kSidebarWidth - 73, 36, "Ctrl+K");
        }
    } else {
        drawText(app, app.bodyFont, retry ? app.errorColor : app.accentColor, 64, 37,
                 ellipsizeText(app, app.bodyFont, app.status, retry ? 185 : 250));
        if (retry) {
            const auto button = connectionAction(app);
            fillRoundedRect(app, button.x, button.y, button.width, button.height, 22, kPrimary);
            drawText(app, app.bodyFont, app.onPrimaryColor, button.x + 17, 37, "重试");
        }
    }
    app.chatRows.clear();
    const auto query = lowerAscii(app.searchQuery);
    int unread = 0;
    for (int i = 0; i < static_cast<int>(app.chats.size()); ++i) {
        const auto &chat = app.chats[i];
        if (chat.unreadCount) ++unread;
        if (!app.searching && ((app.filter == 1 && !chat.unreadCount)
            || (app.filter == 2 && chat.type != 82) || (app.filter == 3 && chat.type != 166))) continue;
        if (query.empty() || lowerAscii(chat.name).find(query) != std::string::npos
            || std::to_string(chat.uin).find(query) != std::string::npos) app.chatRows.push_back(i);
    }
    const int count = static_cast<int>(app.chatRows.size());
    app.chatScroll = std::clamp(app.chatScroll, 0, std::max(0, count - visibleChatRows(app)));
    if (app.searching) {
        drawText(app, app.bodyFont, app.accentColor, 18, kFilterY + 28,
                 "搜索结果  ·  " + std::to_string(count));
    } else {
        const std::string tabs[] = {"全部", "未读", "群聊", "私聊"};
        for (int i = 0; i < 4; ++i) {
            const bool active = app.filter == i;
            const int center = (2 * i + 1) * kSidebarWidth / 8;
            const bool badge = i == 1 && unread > 0;
            const int left = center - textWidth(app, app.bodyFont, tabs[i]) / 2 - (badge ? 13 : 0);
            drawText(app, app.bodyFont, active ? app.accentColor : app.mutedColor,
                     left, kFilterY + 27, tabs[i]);
            if (badge) {
                const auto label = unread > 99 ? "99+" : std::to_string(unread);
                const int w = std::max(20, textWidth(app, app.smallFont, label) + 8);
                fillRoundedRect(app, center + 7, kFilterY + 12, w, 20, 10,
                                active ? kPrimary : kSurfaceContainerHighest);
                drawText(app, app.smallFont, app.buttonColor,
                         center + 7 + (w - textWidth(app, app.smallFont, label)) / 2, kFilterY + 26, label);
            }
            if (active) fillRoundedRect(app, center - 22, kChatRowStart - 3, 44, 3, 1, kPrimary);
        }
    }
    if (!count) {
        const auto message = ellipsizeText(app, app.bodyFont, app.searching ? "未找到匹配的会话"
            : app.filter == 1 ? "暂无未读消息" : app.filter ? "暂无会话" : app.syncMessage,
            kSidebarWidth - 32);
        drawText(app, app.bodyFont, app.mutedColor,
                 (kSidebarWidth - textWidth(app, app.bodyFont, message)) / 2, kChatRowStart + 50, message);
    }
    const int end = std::min(count, app.chatScroll + visibleChatRows(app));
    for (int pos = app.chatScroll; pos < end; ++pos) {
        const int index = app.chatRows[pos];
        const auto &chat = app.chats[index];
        const int y = kChatRowStart + (pos - app.chatScroll) * kChatRowHeight;
        const bool active = index == app.selectedChat;
        auto &secondary = active ? app.onPrimaryContainerColor : app.mutedColor;
        if (active) {
            XSetForeground(app.display, app.gc, 0x2b5278);
            XFillRectangle(app.display, app.canvas, app.gc, 0, y, kSidebarWidth - 1, kChatRowHeight);
        }
        drawAvatar(app, avatarFor(app, chat.uin, chat.type), 36, y + 35, 25, chat.name);
        const auto time = formatChatTime(chat.lastActivity);
        const int right = kSidebarWidth - 14;
        const int timeX = right - textWidth(app, app.smallFont, time);
        drawText(app, app.smallFont, secondary, timeX, y + 25, time);
        drawText(app, app.titleFont, app.textColor, 73, y + 27,
                 ellipsizeText(app, app.titleFont, chat.name, timeX - 81));
        int edge = right;
        if (chat.unreadCount) {
            const auto label = chat.unreadCount > 999 ? "999+" : std::to_string(chat.unreadCount);
            const int w = std::max(22, textWidth(app, app.smallFont, label) + 12);
            fillRoundedRect(app, right - w, y + 37, w, 22, 11, chat.muted ? 0x53697e : 0x2789ca);
            drawText(app, app.smallFont, app.buttonColor,
                     right - (w + textWidth(app, app.smallFont, label)) / 2, y + 52, label);
            edge -= w + 8;
        } else if (chat.pinned) {
            drawPinIcon(app, right - 8, y + 48, active ? kOnPrimaryContainer : kOnSurfaceVariant);
            edge -= 22;
        }
        const bool draft = !active && !chat.draft.empty();
        const auto preview = draft ? "草稿：" + chat.draft : chat.preview.empty() ? "暂无消息" : chat.preview;
        drawText(app, app.bodyFont, draft ? app.errorColor : secondary, 73, y + 53,
                 ellipsizeText(app, app.bodyFont, preview, edge - 73));
    }
}

void drawComposer(App &app)
{
    const int width = app.windowWidth;
    for (int tileIndex = 0; tileIndex < attachmentCount(app); ++tileIndex) {
        const auto bounds = attachmentBox(app, tileIndex);
        const bool isFile =
            tileIndex >= static_cast<int>(app.attachments.size());
        const int itemIndex = isFile
            ? tileIndex - static_cast<int>(app.attachments.size())
            : tileIndex;
        app.attachmentTiles.push_back({bounds, isFile, itemIndex});
        fillRoundedRect(app, bounds.x, bounds.y, bounds.width, bounds.height,
                        12, kSurfaceContainerHigh);
        if (!isFile) {
            if (auto *image =
                    app.thumbnails.get(app.attachments[itemIndex].previewId)) {
                drawFittedPhoto(app, *image,
                                {bounds.x + 2, bounds.y + 2,
                                 bounds.width - 4, bounds.height - 4});
            }
        } else {
            const auto &pending = app.fileAttachments[itemIndex];
            if (pending.stage >= 5) {
                fillCircle(app, bounds.x + bounds.width / 2,
                           bounds.y + bounds.height / 2, 15, kError);
                drawText(app, app.bodyFont, app.textColor, bounds.x + 20,
                         bounds.y + 33, "!");
            } else {
            fillRoundedRect(app, bounds.x + 5, bounds.y + 5,
                            bounds.width - 10, bounds.height - 10,
                            10, kSurfaceContainerHighest);
            const auto dot = pending.file.name.find_last_of('.');
            std::string extension = dot == std::string::npos
                ? "FILE" : pending.file.name.substr(dot + 1);
            if (extension.size() > 4) extension.resize(4);
            std::transform(extension.begin(), extension.end(), extension.begin(),
                           [](unsigned char c) {
                               return static_cast<char>(std::toupper(c));
                           });
            drawText(app, app.bodyFont, app.textColor,
                     bounds.x + 7
                         + (bounds.width - 14
                            - textWidth(app, app.bodyFont, extension)) / 2,
                     bounds.y + 24, extension);
            std::string detail = formatFileSize(pending.file.size);
            if (pending.stage == 1) detail = "校验中";
            else if (pending.stage == 2) detail = "准备上传";
            else if (pending.stage == 3) {
                detail = formatDownloadSpeed(pending.speed);
                if (pending.total != 0) {
                    detail += " "
                        + std::to_string(static_cast<int>(
                              100.0 * pending.bytes / pending.total))
                        + "%";
                }
            } else if (pending.stage >= 5) {
                detail = "失败 · 点击重试";
            }
            drawText(app, app.bodyFont, app.mutedColor,
                     bounds.x + 7
                         + (bounds.width - 14
                            - textWidth(app, app.bodyFont, detail)) / 2,
                     bounds.y + 43,
                     ellipsizeText(app, app.bodyFont, detail, bounds.width - 14));
            }
            if (pending.stage >= 1 && pending.stage <= 3) {
                const double progress = pending.total == 0
                    ? 0.0
                    : std::clamp(
                        static_cast<double>(pending.bytes)
                            / static_cast<double>(pending.total),
                        0.0, 1.0);
                fillRoundedRect(app, bounds.x + 7, bounds.y + bounds.height - 5,
                                bounds.width - 14, 3, 2,
                                kSurfaceContainerLowest);
                if (progress > 0) {
                    fillRoundedRect(
                        app, bounds.x + 7, bounds.y + bounds.height - 5,
                        std::max(2, static_cast<int>(
                            (bounds.width - 14) * progress)),
                        3, 2, kPrimary);
                }
            }
        }
        const bool removable = !isFile
            || app.fileAttachments[itemIndex].stage == 0
            || app.fileAttachments[itemIndex].stage >= 5;
        if (app.attachmentHover == tileIndex && removable) {
            const auto remove = attachmentRemoveBox(app, tileIndex);
            fillCircle(app, remove.x + remove.width / 2,
                       remove.y + remove.height / 2, 9, kError);
            XSetForeground(app.display, app.gc, kSurface);
            XSetLineAttributes(app.display, app.gc, 2, LineSolid,
                               CapRound, JoinRound);
            XDrawLine(app.display, app.canvas, app.gc,
                      remove.x + 5, remove.y + 5,
                      remove.x + 13, remove.y + 13);
            XDrawLine(app.display, app.canvas, app.gc,
                      remove.x + 5, remove.y + 13,
                      remove.x + 13, remove.y + 5);
            XSetLineAttributes(app.display, app.gc, 0, LineSolid,
                               CapButt, JoinMiter);
        }
    }
    const auto failedFile = failedAttachment(app);
    if (failedFile != app.fileAttachments.end()) {
        const int left = composerLeft(app);
        const int width = std::min(composerWidth(app), 520);
        const int y = std::max(kTopBarHeight + 6,
            composerBottom(app) - composerInputHeight(app)
                - replyRowHeight(app) - 92);
        fillRoundedRect(app, left, y, width, 28, 10, 0x4b2528);
        drawText(
            app, app.bodyFont, app.errorColor, left + 10, y + 19,
            ellipsizeText(app, app.bodyFont,
                          "文件发送失败 · " + failedFile->error,
                          width - 20));
    }

    if (app.mentionOpen) {
        const auto popup = mentionPopupBox(
            app, static_cast<int>(app.mentionRows.size()));
        fillRoundedRect(app, popup.x, popup.y, popup.width, popup.height,
                        16, kSurfaceContainerHighest);
        strokeRoundedRect(app, popup.x, popup.y, popup.width, popup.height,
                          16, kOutlineVariant);
        if (app.mentionRows.empty()) {
            drawText(app, app.bodyFont, app.mutedColor, popup.x + 18,
                     popup.y + 29, "正在加载群成员…");
        } else {
            for (int index = 0;
                 index < static_cast<int>(app.mentionRows.size()); ++index) {
                auto &row = app.mentionRows[index];
                row.bounds = {
                    popup.x + 4, popup.y + 4 + index * 46,
                    popup.width - 8, 42};
                if (index == app.mentionSelected) {
                    fillRoundedRect(app, row.bounds.x, row.bounds.y,
                                    row.bounds.width, row.bounds.height,
                                    12, kSecondaryContainer);
                }
                AvatarImage *avatar = avatarFor(app, row.uin, 166, true);
                drawAvatar(app, avatar, row.bounds.x + 23,
                           row.bounds.y + 21, 14, row.name);
                drawText(app, app.bodyFont, app.textColor,
                         row.bounds.x + 46, row.bounds.y + 19,
                         ellipsizeText(app, app.bodyFont, row.name,
                                       row.bounds.width - 120));
                const auto member = app.groupMembers.find(
                    app.chats[app.selectedChat].uin);
                int permission = 0;
                if (member != app.groupMembers.end()) {
                    const auto found = member->second.find(row.uin);
                    if (found != member->second.end()) {
                        permission = found->second.permission;
                    }
                }
                const std::string detail = permission == 1 ? "群主"
                    : permission == 2 ? "管理员" : std::to_string(row.uin);
                drawText(app, app.bodyFont, app.mutedColor,
                         row.bounds.x + row.bounds.width
                             - textWidth(app, app.bodyFont, detail) - 12,
                         row.bounds.y + 26, detail);
            }
        }
    }

    const int conversationWidth = composerWidth(app);
    const int composerHeight = app.composer.preferredHeight(conversationWidth);
    const qq::ui::ComposerBox box{composerLeft(app),
                                  composerBottom(app) - composerHeight,
                                  conversationWidth, composerHeight};
    XSetForeground(app.display, app.gc, kSurfaceContainer);
    XFillRectangle(app.display, app.canvas, app.gc, kSidebarWidth, box.y - 4,
                   std::max(0, width - kSidebarWidth), box.height + 8);
    const auto attach = attachButton(app);
    drawPaperclipIcon(app, attach.x + attach.width / 2,
                      box.y + box.height / 2, kOnSurfaceVariant);
    const auto send = sendButton(app);
    const bool canSend = app.connection == QqLoginApi::State::Succeeded
        && (app.composer.text().find_first_not_of(" \t\n") != std::string::npos
            || !app.attachments.empty() || hasReadyFiles(app));
    fillCircle(app, send.x + send.width / 2, send.y + send.height / 2,
               send.width / 2 - 5, canSend ? kPrimary : kSurfaceContainer);
    drawSendIcon(app, send.x + send.width / 2, send.y + send.height / 2,
                 canSend ? kOnPrimary : kOnSurfaceVariant);
    const qq::ui::ComposerBox textBox{
        box.x + kAttachSide, box.y, box.width - kAttachSide, box.height};
    app.composer.draw(textBox, app.canvas, app.textDraw, app.gc,
                      app.textColor, app.mutedColor, !app.searching);
    if (app.pendingReply.active) {
        const auto reply = replyBannerBox(app);
        fillRoundedRect(app, reply.x, reply.y, reply.width, reply.height,
                        14, kSurfaceContainerHigh);
        XSetForeground(app.display, app.gc, rgb(kPrimary));
        XFillRectangle(app.display, app.canvas, app.gc,
                       reply.x + 10, reply.y + 8, 3, reply.height - 16);
        const std::string sender = app.pendingReply.senderName.empty()
            ? "原消息" : app.pendingReply.senderName;
        drawText(app, app.titleFont, app.textColor,
                 reply.x + 22, reply.y + 20,
                 ellipsizeText(app, app.titleFont, sender,
                               reply.width - 80));
        const std::string preview = app.pendingReply.quote.text.empty()
            ? "[消息内容不可用]" : app.pendingReply.quote.text;
        drawText(app, app.bodyFont, app.mutedColor,
                 reply.x + 22, reply.y + 38,
                 ellipsizeText(app, app.bodyFont, preview,
                               reply.width - 80));
        const auto cancel = replyCancelBox(app);
        fillCircle(app, cancel.x + cancel.width / 2,
                   cancel.y + cancel.height / 2, 14,
                   kSurfaceContainerHighest);
        XSetForeground(app.display, app.gc, kOnSurfaceVariant);
        XSetLineAttributes(app.display, app.gc, 2, LineSolid,
                           CapRound, JoinRound);
        XDrawLine(app.display, app.canvas, app.gc,
                  cancel.x + 10, cancel.y + 10,
                  cancel.x + 18, cancel.y + 18);
        XDrawLine(app.display, app.canvas, app.gc,
                  cancel.x + 18, cancel.y + 10,
                  cancel.x + 10, cancel.y + 18);
        XSetLineAttributes(app.display, app.gc, 0, LineSolid,
                           CapButt, JoinMiter);
    }
    if (app.fileDragActive) {
        const std::string hint = app.fileDropPending
            ? "正在读取文件…" : "松开以添加文件";
        const int hintWidth = textWidth(app, app.bodyFont, hint) + 40;
        const int hintX = kSidebarWidth + (width - kSidebarWidth - hintWidth) / 2;
        fillRoundedRect(app, hintX, kTopBarHeight + 18, hintWidth, 38, 19,
                        kPrimaryContainer);
        drawText(app, app.bodyFont, app.onPrimaryContainerColor,
                 hintX + 20, kTopBarHeight + 43, hint);
    }
}

void renderMain(App &app)
{
    ensureMainBuffer(app);
    if (app.connection == QqLoginApi::State::SignedOut) {
        XSetForeground(app.display, app.gc, rgb(kSurface));
        XFillRectangle(app.display, app.canvas, app.gc, 0, 0, app.windowWidth, app.windowHeight);
        drawSignOutDialog(app);
        XCopyArea(app.display, app.canvas, app.window, app.gc,
                  0, 0, app.windowWidth, app.windowHeight, 0, 0);
        XFlush(app.display);
        return;
    }
    app.photoCards.clear();
    app.fileCards.clear();
    app.forwardCards.clear();
    app.voiceCards.clear();
    app.attachmentTiles.clear();
    app.messageHits.clear();
    app.replyHits.clear();
    app.messageTextLayouts.clear();
    app.animatedMedia.clear();
    app.avatarHits.clear();
    refreshMentionPicker(app);
    app.nextAvatarRetry = Clock::time_point::max();
    const int width = app.windowWidth;
    const int height = app.windowHeight;
    XSetForeground(app.display, app.gc, rgb(kSurface));
    XFillRectangle(app.display, app.canvas, app.gc, 0, 0, width, height);

    XSetForeground(app.display, app.gc, rgb(kSurfaceContainerLow));
    XFillRectangle(app.display, app.canvas, app.gc, 0, 0, kSidebarWidth, height);
    XSetForeground(app.display, app.gc, rgb(kOutlineVariant));
    XFillRectangle(app.display, app.canvas, app.gc,
                   kSidebarWidth - 1, 0, 1, height);

    drawSidebar(app);
    XSetForeground(app.display, app.gc, rgb(kSurfaceContainer));
    XFillRectangle(app.display, app.canvas, app.gc,
                   kSidebarWidth, 0, width - kSidebarWidth, kTopBarHeight);
    XSetForeground(app.display, app.gc, rgb(kOutlineVariant));
    XFillRectangle(app.display, app.canvas, app.gc,
                   kSidebarWidth, kTopBarHeight - 1,
                   width - kSidebarWidth, 1);
    ChatItem *selected =
        app.selectedChat >= 0
                && static_cast<std::size_t>(app.selectedChat) < app.chats.size()
            ? &app.chats[app.selectedChat]
            : nullptr;
    const bool readOnly = groupReadOnly(app);
    const bool groupSelected = selected && selected->type == 82;
    app.api.watchGroup(groupSelected ? selected->uin : 0);
    constexpr const char *historyRetry = "历史消息加载失败，向上滚动或点击会话重试";
    if (selected) {
        const std::string headerName = topBarChatName(*selected);
        drawAvatar(app, avatarFor(app, selected->uin, selected->type),
                   kSidebarWidth + 36, 32, 20, headerName);
        drawText(app, app.titleFont, app.textColor, kSidebarWidth + 68, 27,
                 ellipsizeText(app, app.titleFont, headerName,
                               width - kSidebarWidth - 104));
        std::string detail = groupSelected ? "群聊" : "好友";
        if (groupSelected && selected->groupStatus.members) {
            detail = std::to_string(selected->groupStatus.members) + " 位成员";
        }
        if (selected->groupStatus.allMuted) detail += "  ·  全员禁言";
        if (selected->pinned) detail += "  ·  已置顶";
        drawText(app, app.bodyFont, app.mutedColor, kSidebarWidth + 68, 49, detail);
    } else {
        drawText(app, app.titleFont, app.textColor, kSidebarWidth + 28, 27, "会话");
        drawText(app, app.bodyFont, app.mutedColor, kSidebarWidth + 28, 49,
                 ellipsizeText(app, app.bodyFont, app.syncMessage,
                               width - kSidebarWidth - 80));
    }
    if (selected) {
        if (selected->messages.empty()) {
            const int centerX = kSidebarWidth + (width - kSidebarWidth) / 2;
            const int centerY = (kTopBarHeight + height) / 2 - 34;
            fillCircle(app, centerX, centerY, 63, kSurfaceContainer);
            drawAvatar(app, avatarFor(app, selected->uin, selected->type),
                       centerX, centerY, 52, selected->name);
            const auto displayName =
                ellipsizeText(app, app.titleFont, selected->name,
                              width - kSidebarWidth - 120);
            drawText(app, app.titleFont, app.textColor,
                     centerX - textWidth(app, app.titleFont, displayName) / 2,
                     centerY + 84, displayName);
            const std::string kind = selected->type == 82 ? "群聊" : "好友";
            drawText(app, app.bodyFont, app.mutedColor,
                     centerX - textWidth(app, app.bodyFont, kind) / 2,
                     centerY + 110, kind);
            const char *historyStatus = "等待会话同步后加载历史消息";
            switch (selected->history.state) {
            case ChatHistory::State::Waiting: break;
            case ChatHistory::State::Loading: historyStatus = "正在加载历史消息…"; break;
            case ChatHistory::State::Ready: historyStatus = "向上滚动加载更早的消息"; break;
            case ChatHistory::State::Exhausted: historyStatus = "暂无消息"; break;
            case ChatHistory::State::Failed: historyStatus = historyRetry; break;
            case ChatHistory::State::Limited: historyStatus = "已达到本次运行的历史缓存上限"; break;
            }
            fillRoundedRect(app,
                            centerX - textWidth(app, app.bodyFont, historyStatus) / 2 - 14,
                            centerY + 124,
                            textWidth(app, app.bodyFont, historyStatus) + 28,
                            30, 15, kSurfaceContainer);
            drawText(app, app.bodyFont,
                     selected->history.state == ChatHistory::State::Failed
                         ? app.errorColor : app.mutedColor,
                     centerX - textWidth(app, app.bodyFont, historyStatus) / 2,
                     centerY + 144, historyStatus);
        } else {
            struct BubbleLayout
            {
                const ChatItem::Message *message = nullptr;
                MediaImage *media = nullptr;
                bool photo = false;
                bool file = false;
                bool voice = false;
                bool forward = false;
                bool recalled = false;
                std::vector<MessageLine> lines;
                std::string sender;
                int statusHeight = 0;
                int timeHeight = 0;
                bool joined = false;
                int mediaColumns = 1;
                int mediaRows = 1;
                int mediaTile = kPhotoCardSide;
                int mediaGridHeight = kPhotoCardSide;
                int mediaCount = 0;
                int width = 0;
                int height = 0;
            };
            const int conversationWidth = composerWidth(app);
            const int composerHeight =
                app.composer.preferredHeight(conversationWidth);
            const int messageBottom = readOnly ? height - 74 :
                composerBottom(app) - composerHeight
                - replyRowHeight(app)
                - attachmentRowHeight(app) - 18;
            const int availableHeight = messageBottom - 104;
            const int maximumBubbleWidth = messageMaximumWidth(app);
            const int wrapWidth = std::max(120, maximumBubbleWidth - 40);
            std::vector<BubbleLayout> bubbles;
            int usedHeight = 0;
            const auto messageEnd =
                selected->messages.begin() + selected->history.end(selected->messages.size());
            for (auto iterator = messageEnd;
                 iterator != selected->messages.begin();) {
                --iterator;
                BubbleLayout bubble;
                bubble.message = &*iterator;
                bubble.photo = iterator->mediaKind == MediaKind::Image
                    || iterator->mediaKind == MediaKind::Video;
                bubble.file = iterator->mediaKind == MediaKind::File;
                bubble.voice = iterator->mediaKind == MediaKind::Voice;
                bubble.forward = !iterator->forwardResId.empty();
                bubble.recalled = iterator->recalled;
                bubble.media = app.thumbnails.get(iterator->mediaId);
                bubble.mediaCount = iterator->mediaKind == MediaKind::Image
                    ? 1 + static_cast<int>(iterator->extraMediaIds.size()) : 1;
                bubble.mediaColumns = bubble.mediaCount > 1 ? 2 : 1;
                bubble.mediaRows =
                    (bubble.mediaCount + bubble.mediaColumns - 1)
                    / bubble.mediaColumns;
                bubble.mediaTile = bubble.mediaCount > 1 ? 112 : kPhotoCardSide;
                bubble.mediaGridHeight = bubble.mediaRows * bubble.mediaTile
                    + std::max(0, bubble.mediaRows - 1) * 6;
                const bool visual =
                    bubble.photo || bubble.media || bubble.file
                    || bubble.voice || bubble.forward;
                if (!bubble.forward && !iterator->text.empty()
                    && (!visual || !iterator->mediaOnly)) {
                    bubble.lines = wrapMessageText(app, *iterator, wrapWidth);
                }
                if (bubble.photo && iterator->mediaOnly
                    && !iterator->fileName.empty()) {
                    ChatItem::Message caption = *iterator;
                    caption.faces.clear();
                    caption.text = iterator->fileName;
                    if (iterator->fileSize != 0) {
                        caption.text += "\n"
                            + formatFileSize(iterator->fileSize);
                    }
                    bubble.lines = wrapMessageText(app, caption, wrapWidth);
                }
                if (!iterator->outgoing && groupSelected) {
                    bubble.sender = iterator->senderName;
                    if (bubble.sender.empty()) {
                        const auto contact =
                            app.contacts.find(iterator->fromUin);
                        bubble.sender = contact == app.contacts.end()
                            ? "群成员" : contact->second.name;
                    }
                }
                int maximumLineWidth =
                    bubble.photo
                        ? bubble.mediaColumns * bubble.mediaTile
                            + std::max(0, bubble.mediaColumns - 1) * 6
                        : bubble.media ? bubble.media->width
                        : bubble.file ? kFileCardWidth
                        : bubble.voice
                            ? voiceCardWidth(iterator->voiceDuration)
                        : bubble.forward ? kForwardCardWidth : 0;
                if (iterator->reply) {
                    const auto &quote = *iterator->reply;
                    const auto previewWidth = textWidth(app, app.bodyFont, quote.text);
                    maximumLineWidth = std::max(
                        maximumLineWidth,
                        std::clamp(previewWidth + 20, 160, wrapWidth));
                }
                for (const auto &line : bubble.lines) {
                    int lineWidth = 0;
                    for (const auto &run : line) lineWidth += run.width;
                    maximumLineWidth = std::max(maximumLineWidth, lineWidth);
                }
                bubble.width =
                    std::clamp(maximumLineWidth + 40, 96, maximumBubbleWidth);
                if (!bubble.sender.empty()) {
                    bubble.width = std::max(bubble.width, std::min(maximumBubbleWidth,
                        textWidth(app, app.bodyFont, bubble.sender) + 28));
                }
                if (iterator->time > 0 && !visual && !bubble.lines.empty()) {
                    int lastWidth = 0;
                    for (const auto &run : bubble.lines.back()) lastWidth += run.width;
                    if (lastWidth + 76 <= maximumBubbleWidth) {
                        bubble.width = std::max(bubble.width, lastWidth + 76);
                    } else bubble.timeHeight = 15;
                }
                const int mediaHeight =
                    (bubble.photo ? bubble.mediaGridHeight
                                  : bubble.media ? bubble.media->height
                                  : bubble.file ? kFileCardHeight
                                  : bubble.voice ? kVoiceCardHeight
                                  : bubble.forward ? kForwardCardHeight : 0)
                    + (visual ? 20 : 0);
                bubble.statusHeight =
                    iterator->outgoing && iterator->statusVisible
                        && (iterator->pending || iterator->failed
                            || iterator->recalling) ? 16 : 0;
                bubble.height = static_cast<int>(bubble.lines.size()) * 21
                    + (bubble.lines.empty() ? 0 : visual ? 10 : 22)
                    + mediaHeight + (iterator->reply ? kQuoteHeight : 0)
                    + (bubble.sender.empty() ? 0 : 18)
                    + bubble.statusHeight + bubble.timeHeight;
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

            // Join adjacent posts only within this visible page so the first
            // visible bubble always identifies its sender.
            for (std::size_t i = 1; i < bubbles.size(); ++i) {
                auto &current = bubbles[i];
                const auto &previous = *bubbles[i - 1].message;
                const auto &message = *current.message;
                if (current.sender.empty() || previous.recalled || current.recalled
                    || previous.outgoing || message.fromUin == 0 || message.fromUin != previous.fromUin
                    || message.time < previous.time || message.time - previous.time > 300) continue;
                current.joined = true;
                current.sender.clear();
                current.height -= 18;
                usedHeight -= 24;
            }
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
                             (kSidebarWidth + width
                              - textWidth(app, app.bodyFont, status)) / 2, 92, status);
                }
            }
            int y = std::max(104, messageBottom - usedHeight);
            const auto animationNow = Clock::now();
            for (const auto &bubble : bubbles) {
                const auto &message = *bubble.message;
                if (bubble.joined) y -= 6;
                if (message.recalled) {
                    const std::string text = message.text.empty()
                        ? "消息已撤回" : message.text;
                    const int pillWidth =
                        textWidth(app, app.bodyFont, text) + 28;
                    const int pillX =
                        kSidebarWidth + (width - kSidebarWidth - pillWidth) / 2;
                    const int pillY = y + std::max(0, (bubble.height - 30) / 2);
                    fillRoundedRect(app, pillX, pillY, pillWidth, 30, 15,
                                    kSurfaceContainer);
                    drawText(app, app.bodyFont, app.mutedColor,
                             pillX + 14, pillY + 20, text);
                    y += bubble.height + 10;
                    continue;
                }
                if (message.mediaId != 0
                    && (!message.mediaUrl.empty()
                        || (message.mediaKind == MediaKind::Video
                            && !message.mediaDownloadUrl.empty()))
                    && !app.thumbnails.images.contains(message.mediaId)) {
                    ImageKind kind = message.mediaAnimated
                        ? ImageKind::AnimatedThumbnail : ImageKind::Thumbnail;
                    std::string requestUrl = message.mediaUrl;
                    if (message.mediaKind == MediaKind::Video
                        && !message.mediaDownloadUrl.empty()) {
                        kind = ImageKind::VideoThumbnail;
                        requestUrl = message.mediaDownloadUrl;
                    }
                    app.assetLoader.request({kind, message.mediaId},
                                            std::move(requestUrl));
                }
                const bool incoming = !message.outgoing;
                const int senderHeight = bubble.sender.empty() ? 0 : 18;
                const int bodyHeight =
                    bubble.height - senderHeight - bubble.statusHeight;
                const int bubbleX = incoming
                    ? kSidebarWidth + (groupSelected ? 60 : 18)
                    : width - 18 - bubble.width;
                const int bubbleY = y + senderHeight;
                if (incoming && groupSelected && !bubble.joined) {
                    AvatarImage *avatar =
                        avatarFor(app, message.fromUin, 166, selected->type == 82);
                    drawAvatar(app, avatar, kSidebarWidth + 28,
                               bubbleY + 24, 18,
                               bubble.sender.empty() ? "Q" : bubble.sender);
                    if (selected->type == 82 && message.fromUin != 0) {
                        std::string senderUid = message.fromUid;
                        if (senderUid.empty()) {
                            if (const auto group =
                                    app.groupMembers.find(selected->uin);
                                group != app.groupMembers.end()) {
                                if (const auto member =
                                        group->second.find(message.fromUin);
                                    member != group->second.end()) {
                                    senderUid = member->second.uid;
                                }
                            }
                        }
                        app.avatarHits.push_back({
                            {kSidebarWidth + 10, bubbleY + 6, 36, 36},
                            message.fromUin, senderUid,
                            bubble.sender.empty()
                                ? std::to_string(message.fromUin)
                                : bubble.sender});
                    }
                }
                const auto bubbleColor =
                    bubble.recalled ? kSurfaceContainer
                    : incoming ? 0x1c2b3b : kPrimaryContainer;
                fillRoundedRectRadii(app, bubbleX, y, bubble.width,
                                     bodyHeight + senderHeight, 13, 13,
                                     incoming ? 13 : 4, incoming ? 4 : 13, bubbleColor);
                if (!bubble.sender.empty()) {
                    drawText(app, app.bodyFont, app.accentColor,
                             bubbleX + 13, y + 20,
                             ellipsizeText(app, app.bodyFont, bubble.sender, bubble.width - 26));
                }
                const int contentY = bubbleY + (message.reply ? kQuoteHeight : 0);
                if (message.reply) {
                    const auto &quote = *message.reply;
                    const int quoteX = bubbleX + 10;
                    const int quoteY = bubbleY + 9;
                    fillRoundedRect(app, quoteX, quoteY, bubble.width - 20,
                                    44, 10,
                                    incoming ? kSurfaceContainerHighest : 0x0b5d91);
                    app.replyHits.push_back({
                        {quoteX, quoteY, bubble.width - 20, 44}, quote});
                    XSetForeground(app.display, app.gc,
                                   incoming ? kPrimary : kOnPrimaryContainer);
                    XFillRectangle(app.display, app.canvas, app.gc,
                                   quoteX + 5, quoteY + 6, 3, 32);
                    const auto name = quotedSender(app, *selected, quote);
                    const auto preview = quote.text.empty() ? "原消息内容不可用" : quote.text;
                    drawText(app, app.bodyFont,
                             incoming ? app.textColor : app.onPrimaryContainerColor,
                             quoteX + 14, quoteY + 18,
                             fitQuoteLine(app, name, bubble.width - 48));
                    drawText(app, app.bodyFont,
                             incoming ? app.mutedColor : app.onPrimaryContainerColor,
                             quoteX + 14, quoteY + 37,
                             fitQuoteLine(app, preview, bubble.width - 48));
                }
                if (bubble.forward) {
                    const int cardX = bubbleX + 10;
                    const int cardY = contentY + 10;
                    const int cardWidth = bubble.width - 20;
                    const int cardHeight = kForwardCardHeight - 6;
                    fillRoundedRect(
                        app, cardX, cardY, cardWidth, cardHeight, 14,
                        incoming ? kSurfaceContainerHighest : 0x0b5d91);
                    fillRoundedRect(
                        app, cardX + 12, cardY + 13, 48, 48, 14,
                        incoming ? kPrimaryContainer : 0x0a527f);
                    XSetForeground(app.display, app.gc,
                                   incoming ? kPrimary : 0xffffff);
                    XSetLineAttributes(app.display, app.gc, 2, LineSolid,
                                       CapRound, JoinRound);
                    XDrawRectangle(app.display, app.canvas, app.gc,
                                   cardX + 23, cardY + 23, 23, 27);
                    XDrawLine(app.display, app.canvas, app.gc,
                              cardX + 27, cardY + 30, cardX + 42, cardY + 30);
                    XDrawLine(app.display, app.canvas, app.gc,
                              cardX + 27, cardY + 35, cardX + 42, cardY + 35);
                    XDrawLine(app.display, app.canvas, app.gc,
                              cardX + 27, cardY + 40, cardX + 38, cardY + 40);
                    XSetLineAttributes(app.display, app.gc, 0, LineSolid,
                                       CapButt, JoinMiter);

                    std::string title = message.text;
                    constexpr std::string_view prefix = "[聊天记录] ";
                    if (title.starts_with(prefix)) {
                        title.erase(0, prefix.size());
                    }
                    if (title.empty() || title == "[聊天记录]") {
                        title = "聊天记录";
                    }
                    drawText(
                        app, app.titleFont,
                        incoming ? app.textColor : app.onPrimaryContainerColor,
                        cardX + 74, cardY + 31,
                        ellipsizeText(app, app.titleFont, title,
                                      cardWidth - 112));
                    drawText(
                        app, app.bodyFont,
                        incoming ? app.mutedColor : app.onPrimaryContainerColor,
                        cardX + 74, cardY + 53,
                        "点击查看聊天记录");
                    XSetForeground(app.display, app.gc,
                                   incoming ? kPrimary : 0xffffff);
                    XSetLineAttributes(app.display, app.gc, 2, LineSolid,
                                       CapRound, JoinRound);
                    XDrawLine(app.display, app.canvas, app.gc,
                              cardX + cardWidth - 28, cardY + 31,
                              cardX + cardWidth - 21, cardY + 38);
                    XDrawLine(app.display, app.canvas, app.gc,
                              cardX + cardWidth - 21, cardY + 38,
                              cardX + cardWidth - 28, cardY + 45);
                    XSetLineAttributes(app.display, app.gc, 0, LineSolid,
                                       CapButt, JoinMiter);
                } else if (bubble.file) {
                    const int cardX = bubbleX + 10;
                    const int cardY = contentY + 10;
                    const int cardHeight = kFileCardHeight - 6;
                    const int cardWidth = bubble.width - 20;
                    fillRoundedRect(app, cardX, cardY, cardWidth, cardHeight,
                                    12, incoming ? kSurfaceContainerHighest
                                                 : 0x0b5d91);
                    fillRoundedRect(app, cardX + 10, cardY + 10, 38, 46,
                                    9, incoming ? kSurfaceContainer : 0x0a527f);

                    std::string extension = "FILE";
                    const std::size_t dot = message.fileName.find_last_of('.');
                    if (dot != std::string::npos
                        && dot + 1 < message.fileName.size()) {
                        extension = message.fileName.substr(dot + 1);
                        if (extension.size() > 4) extension.resize(4);
                        std::transform(
                            extension.begin(), extension.end(),
                            extension.begin(), [](unsigned char character) {
                                return static_cast<char>(std::toupper(character));
                            });
                    }
                    drawText(app, app.bodyFont,
                             incoming ? app.buttonColor
                                      : app.onPrimaryContainerColor,
                             cardX + 29
                                 - textWidth(app, app.bodyFont, extension) / 2,
                             cardY + 38, extension);
                    drawText(app, app.titleFont,
                             incoming ? app.textColor
                                      : app.onPrimaryContainerColor,
                             cardX + 60, cardY + 27,
                             ellipsizeText(app, app.titleFont,
                                           message.fileName,
                                           cardWidth - 76));

                    std::string detail = formatFileSize(message.fileSize);
                    double progress = -1.0;
                    if (const auto state = app.fileStates.find(message.mediaId);
                        state != app.fileStates.end() && state->second.resolving) {
                        detail = "正在获取下载地址…";
                    } else if (state != app.fileStates.end()
                               && !state->second.error.empty()) {
                        detail = state->second.error + " · 点击重试";
                    }
                    if (const auto downloading =
                            app.fileDownloader.snapshot(message.mediaId)) {
                        if (downloading->total) {
                            progress = std::clamp(
                                static_cast<double>(downloading->bytes)
                                    / static_cast<double>(downloading->total),
                                0.0, 1.0);
                        }
                        switch (downloading->state) {
                        case qq::ui::FileDownloader::State::Queued:
                            detail = formatFileSize(message.fileSize)
                                + " · 等待下载…";
                            break;
                        case qq::ui::FileDownloader::State::Downloading:
                            detail = formatFileSize(message.fileSize) + " · "
                                + formatDownloadSpeed(
                                    downloading->bytesPerSecond);
                            if (progress >= 0.0) {
                                detail += " · "
                                    + std::to_string(static_cast<int>(
                                        progress * 100.0)) + "%";
                            }
                            break;
                        case qq::ui::FileDownloader::State::Completed:
                            detail = formatFileSize(message.fileSize)
                                + " · 已保存到下载目录/QQ";
                            progress = 1.0;
                            break;
                        case qq::ui::FileDownloader::State::Failed:
                            detail = downloading->error.empty()
                                ? "下载失败，点击重试"
                                : downloading->error + "，点击重试";
                            progress = 0.0;
                            break;
                        case qq::ui::FileDownloader::State::Idle:
                            break;
                        }
                    }
                    if (detail == formatFileSize(message.fileSize)) {
                        detail += " · 点击下载";
                    }
                    drawText(app, app.bodyFont,
                             incoming ? app.mutedColor
                                      : app.onPrimaryContainerColor,
                             cardX + 60, cardY + 49,
                             ellipsizeText(app, app.bodyFont, detail,
                                           cardWidth - 76));
                    if (progress >= 0.0) {
                        const int barX = cardX + 12;
                        const int barY = cardY + cardHeight - 10;
                        const int barWidth = cardWidth - 24;
                        fillRoundedRect(app, barX, barY, barWidth, 4, 2,
                                        incoming ? kSurfaceContainer
                                                 : 0x0a527f);
                        if (progress > 0.0) {
                            fillRoundedRect(
                                app, barX, barY,
                                std::max(2, static_cast<int>(
                                    barWidth * progress)),
                                4, 2, incoming ? kPrimary : 0xffffff);
                        }
                    }
                    if (message.mediaId && cardY < messageBottom) {
                        app.fileCards.push_back({
                            {cardX, cardY, cardWidth,
                             std::min(cardHeight, messageBottom - cardY)},
                            message.mediaId, message.mediaDownloadUrl,
                            message.fileName, message.fileId, message.fileUuid,
                            message.fileHash, message.fileMd5, message.fileSize,
                            selected->uin, selected->type});
                    }
                } else if (bubble.voice) {
                    const int cardX = bubbleX + 10;
                    const int cardY = contentY + 10;
                    const int cardWidth = bubble.width - 20;
                    const int cardHeight = kVoiceCardHeight - 6;
                    fillRoundedRect(
                        app, cardX, cardY, cardWidth, cardHeight, 12,
                        incoming ? kSurfaceContainerHighest : 0x0b5d91);

                    const auto snapshot =
                        app.voiceAudio.snapshot(messageVoiceId(message));
                    const bool active =
                        app.activeVoiceId == messageVoiceId(message);
                    const bool playing = active && app.voicePlayer
                        && !app.voicePlayer->failed()
                        && !app.voicePlayer->ended()
                        && !app.voicePlayer->paused();
                    const int controlX = cardX + 24;
                    const int controlY = cardY + cardHeight / 2;
                    fillCircle(
                        app, controlX, controlY, 14,
                        incoming ? kPrimary : kOnPrimary);
                    XSetForeground(
                        app.display, app.gc,
                        incoming ? kOnPrimary : kPrimary);
                    if (playing) {
                        XFillRectangle(
                            app.display, app.canvas, app.gc,
                            controlX - 5, controlY - 6, 3, 12);
                        XFillRectangle(
                            app.display, app.canvas, app.gc,
                            controlX + 2, controlY - 6, 3, 12);
                    } else {
                        XPoint play[] = {
                            {static_cast<short>(controlX - 4),
                             static_cast<short>(controlY - 7)},
                            {static_cast<short>(controlX - 4),
                             static_cast<short>(controlY + 7)},
                            {static_cast<short>(controlX + 7),
                             static_cast<short>(controlY)},
                        };
                        XFillPolygon(app.display, app.canvas, app.gc,
                                     play, 3, Convex, CoordModeOrigin);
                    }

                    std::uint32_t duration = message.voiceDuration;
                    if (snapshot && snapshot->duration != 0) {
                        duration = snapshot->duration;
                    }
                    std::string detail = duration == 0
                        ? "语音" : std::to_string(duration) + "\"";
                    if (app.unavailableVoiceId == messageVoiceId(message)) {
                        detail = "音频不可用";
                    } else if (snapshot) {
                        if (snapshot->state
                            == qq::ui::VoiceAudio::State::Loading) {
                            detail = "加载中…";
                        } else if (snapshot->state
                                   == qq::ui::VoiceAudio::State::Failed) {
                            detail = "失败 · 重试";
                        }
                    } else if (active) {
                        detail = "加载中…";
                    }
                    const int detailX = cardX + cardWidth - 12
                        - textWidth(app, app.bodyFont, detail);
                    static constexpr std::array<int, 12> wave{
                        6, 12, 18, 10, 16, 8, 14, 20, 9, 15, 7, 12};
                    const int waveLeft = cardX + 48;
                    const int waveRight = detailX - 10;
                    const int spacing = std::max(4, (waveRight - waveLeft) / 12);
                    if (app.unavailableVoiceId != messageVoiceId(message)) {
                        for (int index = 0; index < 12; ++index) {
                            const int x = waveLeft + index * spacing;
                            if (x + 2 > waveRight) break;
                            const int height = wave[index];
                            fillRoundedRect(app, x, controlY - height / 2, 2, height, 1,
                                incoming ? kOnSurfaceVariant : kOnPrimaryContainer);
                        }
                    }
                    drawText(
                        app, app.bodyFont,
                        incoming ? app.mutedColor
                                 : app.onPrimaryContainerColor,
                        detailX, cardY + 27, detail);
                    app.voiceCards.push_back({
                        {cardX, cardY, cardWidth,
                         std::min(cardHeight, messageBottom - cardY)},
                        messageVoiceId(message), message.mediaId,
                        message.mediaUrl, message.voiceDuration,
                        selected->type == 166 ? selected->uin : 0,
                        {message.fromUin, message.time, message.sequence,
                         message.messageId, message.random, message.clientSequence}});
                }
                if (bubble.photo) {
                    if (bubble.mediaCount > 1) {
                        std::vector<std::uint64_t> mediaIds{message.mediaId};
                        mediaIds.insert(mediaIds.end(),
                                        message.extraMediaIds.begin(),
                                        message.extraMediaIds.end());
                        const int gridX = bubbleX + 10;
                        const int gridY = contentY + 10;
                        for (int index = 0;
                             index < static_cast<int>(mediaIds.size()); ++index) {
                            const int column = index % bubble.mediaColumns;
                            const int row = index / bubble.mediaColumns;
                            const int tileX =
                                gridX + column * (bubble.mediaTile + 6);
                            const int tileY =
                                gridY + row * (bubble.mediaTile + 6);
                            const qq::ui::ComposerBox tile{
                                tileX, tileY, bubble.mediaTile, bubble.mediaTile};
                            auto *image = app.thumbnails.get(mediaIds[index]);
                            fillRoundedRect(app, tile.x, tile.y, tile.width,
                                            tile.height, 12,
                                            image ? kPhotoBackdrop
                                                  : kSurfaceContainerHighest);
                            if (image) {
                                advanceMediaFrame(*image, animationNow);
                                if (image->frames.size() > 1) {
                                    app.animatedMedia.push_back(mediaIds[index]);
                                }
                                drawFittedPhoto(
                                    app, *image,
                                    {tile.x + 2, tile.y + 2,
                                     tile.width - 4, tile.height - 4});
                            }
                            if (tileY < messageBottom) {
                                app.photoCards.push_back({
                                    {tile.x, tile.y, tile.width,
                                     std::min(tile.height,
                                              messageBottom - tile.y)},
                                    mediaIds[index], "", "", MediaKind::Image});
                            }
                        }
                    } else {
                        const int x = bubbleX + 10;
                        const int photoY = contentY + 10;
                        const qq::ui::ComposerBox card{x, photoY, kPhotoCardSide, kPhotoCardSide};
                        fillRoundedRect(app, x, photoY, kPhotoCardSide, kPhotoCardSide, 14,
                                        bubble.media ? kPhotoBackdrop : kSurfaceContainerHighest);
                        const int centerX = x + kPhotoCardSide / 2;
                        const int centerY = photoY + kPhotoCardSide / 2;
                        if (bubble.media) {
                            advanceMediaFrame(*bubble.media, animationNow);
                            if (bubble.media->frames.size() > 1) {
                                app.animatedMedia.push_back(message.mediaId);
                            }
                            drawFittedPhoto(app, *bubble.media,
                                {card.x + 3, card.y + 3, card.width - 6, card.height - 6});
                        } else if (message.mediaKind != MediaKind::Video) {
                            fillCircle(app, centerX, centerY, 22, kSurfaceContainer);
                            XSetForeground(app.display, app.gc,
                                           message.mediaId ? kPrimary : kOnSurfaceVariant);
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
                        if (message.mediaKind == MediaKind::Video) {
                            fillCircle(app, centerX, centerY, 24, kPrimary);
                            XSetForeground(app.display, app.gc, kOnPrimary);
                            XPoint play[] = {
                                {static_cast<short>(centerX - 6),
                                 static_cast<short>(centerY - 10)},
                                {static_cast<short>(centerX - 6),
                                 static_cast<short>(centerY + 10)},
                                {static_cast<short>(centerX + 10),
                                 static_cast<short>(centerY)},
                            };
                            XFillPolygon(app.display, app.canvas, app.gc,
                                         play, 3, Convex, CoordModeOrigin);
                            if (!bubble.media) {
                                const std::string hint = message.mediaId
                                    ? "视频封面加载中…" : "双击播放视频";
                                drawText(app, app.bodyFont, app.mutedColor,
                                         centerX
                                             - textWidth(app, app.bodyFont, hint) / 2,
                                         centerY + 43, hint);
                            }
                        }
                        if (message.mediaId && photoY < messageBottom) {
                            app.photoCards.push_back({
                                {x, photoY, kPhotoCardSide,
                                 std::min(kPhotoCardSide, messageBottom - photoY)},
                                message.mediaId, message.mediaUrl,
                                message.mediaDownloadUrl, message.mediaKind});
                        }
                    }
                } else if (bubble.media && bubble.media->image) {
                    advanceMediaFrame(*bubble.media, animationNow);
                    if (bubble.media->frames.size() > 1) {
                        app.animatedMedia.push_back(message.mediaId);
                    }
                    XPutImage(app.display, app.canvas, app.gc,
                              bubble.media->image, 0, 0,
                              bubbleX + 10, contentY + 10,
                              bubble.media->width, bubble.media->height);
                    if (message.mediaKind == MediaKind::Video) {
                        const int centerX =
                            bubbleX + 10 + bubble.media->width / 2;
                        const int centerY =
                            contentY + 10 + bubble.media->height / 2;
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
                int textY = contentY + (bubble.photo ? bubble.mediaGridHeight + 38
                                       : bubble.media ? bubble.media->height + 38
                                       : bubble.file ? kFileCardHeight + 38
                                       : bubble.voice ? kVoiceCardHeight + 38
                                       : bubble.forward ? kForwardCardHeight + 38
                                       : 25);
                std::size_t layoutIndex =
                    app.messageTextLayouts.size();
                if (!bubble.lines.empty() && message.uiId != 0) {
                    const auto existing =
                        textLayoutOrder(app, message.uiId);
                    if (existing) {
                        layoutIndex = *existing;
                    } else {
                        app.messageTextLayouts.push_back(
                            {message.uiId, message.text, {}});
                    }
                }
                for (const auto &line : bubble.lines) {
                    int textX = bubbleX + 13;
                    for (const auto &run : line) {
                        const qq::ui::ComposerBox runBounds{
                            textX, textY - 15, run.width, 21};
                        if (!bubble.lines.empty() && message.uiId != 0) {
                            app.messageTextLayouts[layoutIndex].runs.push_back({
                                runBounds, run.sourceStart, run.sourceEnd});
                        }
                        if (const auto selected =
                                selectedRunRange(app, layoutIndex,
                                    {runBounds, run.sourceStart, run.sourceEnd})) {
                            if (run.face) {
                                XSetForeground(app.display, app.gc, 0x264f78);
                                XFillRectangle(
                                    app.display, app.canvas, app.gc,
                                    textX, textY - 16, run.width, 20);
                            } else {
                                const std::size_t localStart =
                                    selected->first - run.sourceStart;
                                const std::size_t localEnd =
                                    selected->second - run.sourceStart;
                                const int startX = textX + textWidth(
                                    app, app.bodyFont,
                                    run.text.substr(0, localStart));
                                const int endX = textX + textWidth(
                                    app, app.bodyFont,
                                    run.text.substr(0, localEnd));
                                XSetForeground(app.display, app.gc, 0x264f78);
                                XFillRectangle(app.display, app.canvas, app.gc,
                                               startX, textY - 16,
                                               std::max(1, endX - startX), 20);
                            }
                        }
                        if (run.face) drawFace(app, *run.face, textX, textY - 15, bubbleColor);
                        else drawText(app, app.bodyFont,
                                      incoming ? app.textColor : app.onPrimaryContainerColor,
                                      textX, textY, run.text);
                        textX += run.width;
                    }
                    textY += 21;
                }
                if (message.time > 0 && !bubble.lines.empty() && !bubble.photo && !bubble.media
                    && !bubble.voice && !bubble.file && !bubble.forward) {
                    const auto epoch = static_cast<std::time_t>(message.time);
                    std::tm local{};
                    localtime_r(&epoch, &local);
                    char stamp[8]{};
                    std::strftime(stamp, sizeof(stamp), "%H:%M", &local);
                    drawText(app, app.smallFont, incoming ? app.mutedColor : app.onPrimaryContainerColor,
                             bubbleX + bubble.width - textWidth(app, app.smallFont, stamp) - 10,
                             bubbleY + bodyHeight - 9, stamp);
                }
                if (!incoming && message.statusVisible
                    && (message.pending || message.failed)) {
                    const std::string status =
                        message.failed ? "发送失败" : "发送中…";
                    XftColor &statusColor =
                        message.failed ? app.errorColor : app.mutedColor;
                    drawText(app, app.bodyFont, statusColor,
                             bubbleX + bubble.width
                                 - textWidth(app, app.bodyFont, status),
                             bubbleY + bodyHeight + 13, status);
                }
                if (!message.forwardResId.empty()) {
                    app.forwardCards.push_back({
                        {bubbleX, bubbleY, bubble.width, bodyHeight},
                        message.mediaId, message.forwardResId,
                        selected->uin, selected->type, message.text});
                }
                if (message.uiId != 0 && !message.recalled) {
                    app.messageHits.push_back({
                        {bubbleX, bubbleY, bubble.width, bodyHeight},
                        message.uiId});
                }
                y += bubble.height + 10;
            }
        }
    } else {
        const std::string empty = app.contactsLoaded
            ? "选择左侧会话开始聊天"
            : "正在同步会话…";
        const int centerY = (kTopBarHeight + height) / 2 - 10;
        const int centerX = kSidebarWidth + (width - kSidebarWidth) / 2;
        fillCircle(app, centerX, centerY - 34, 38, kSurfaceContainer);
        drawQqMark(app, centerX, centerY - 34, kPrimary);
        drawText(app, app.titleFont, app.mutedColor,
                 centerX - textWidth(app, app.titleFont, empty) / 2,
                 centerY + 30, empty);
    }

    if (readOnly) {
        XSetForeground(app.display, app.gc, kSurfaceContainer);
        XFillRectangle(app.display, app.canvas, app.gc, kSidebarWidth, height - 56,
                       std::max(0, width - kSidebarWidth), 56);
        const std::string label = "本群已开启全员禁言";
        const int x = (width + kSidebarWidth - textWidth(app, app.bodyFont, label)) / 2 + 12;
        const int y = height - 28;
        XSetForeground(app.display, app.gc, kOnSurfaceVariant);
        XSetLineAttributes(app.display, app.gc, 2, LineSolid, CapRound, JoinRound);
        XDrawArc(app.display, app.canvas, app.gc, x - 22, y - 9, 10, 12, 0, 180 * 64);
        XDrawRectangle(app.display, app.canvas, app.gc, x - 24, y - 3, 14, 11);
        XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
        drawText(app, app.bodyFont, app.mutedColor, x, y + 5, label);
    } else if (selected) {
        drawComposer(app);
    }
    drawMessageContextMenu(app);
    if (app.avatarMenu.open) {
        const auto &menu = app.avatarMenu;
        fillRoundedRect(app, menu.bounds.x, menu.bounds.y,
                        menu.bounds.width, menu.bounds.height,
                        12, kSurfaceContainerHighest);
        strokeRoundedRect(app, menu.bounds.x, menu.bounds.y,
                          menu.bounds.width, menu.bounds.height,
                          12, kOutlineVariant);
        const auto row = mentionAvatarMenuRow(app);
        drawText(app, app.bodyFont, app.textColor,
                 row.x + 12, row.y + 23,
                 "＠ " + menu.name);
    }
    XCopyArea(app.display, app.canvas, app.window, app.gc,
              0, 0, width, height, 0, 0);
    XFlush(app.display);
}

std::optional<App::PhotoCard> adjacentPhoto(App &app, int direction)
{
    const auto &viewer = *app.photoViewer;
    const auto chat = findChat(app, viewer.chatUin, viewer.chatType);
    if (chat == app.chats.end()) return std::nullopt;
    const auto &messages = chat->messages;
    const auto current = std::find_if(messages.begin(), messages.end(),
        [&](const auto &message) { return message.mediaId == viewer.id; });
    if (current == messages.end()) return std::nullopt;
    for (auto index = current - messages.begin() + direction;
         index >= 0 && index < static_cast<std::ptrdiff_t>(messages.size());
         index += direction) {
        const auto &message = messages[index];
        if (message.mediaId != 0
            && (message.mediaKind == MediaKind::Image || message.mediaKind == MediaKind::Video)) {
            return App::PhotoCard{{}, message.mediaId, message.mediaUrl,
                                  message.mediaDownloadUrl, message.mediaKind};
        }
    }
    return std::nullopt;
}

qq::ui::ComposerBox photoRetryBox(const App::PhotoViewer &viewer)
{
    return {viewer.width / 2 - 56, viewer.height / 2 + 30, 112, 36};
}

qq::ui::ComposerBox photoMediaBox(const App::PhotoViewer &viewer)
{
    return {64, 16, std::max(1, viewer.width - 128),
            std::max(1, viewer.height - (viewer.kind == MediaKind::Video ? 96 : 80))};
}

qq::ui::ComposerBox photoArrowBox(const App::PhotoViewer &viewer, int direction)
{
    const auto media = photoMediaBox(viewer);
    return {direction < 0 ? 8 : viewer.width - 56,
            media.y + (media.height - 48) / 2, 48, 48};
}

void drawPhotoArrow(App &app, int direction)
{
    const auto box = photoArrowBox(*app.photoViewer, direction);
    const int x = box.x + 24;
    const int y = box.y + 24;
    fillCircle(app, x, y, 24, kSurfaceContainer);
    XPoint chevron[] = {
        {static_cast<short>(x - direction * 3), static_cast<short>(y - 7)},
        {static_cast<short>(x + direction * 3), static_cast<short>(y)},
        {static_cast<short>(x - direction * 3), static_cast<short>(y + 7)},
    };
    XSetForeground(app.display, app.gc, kOnSurface);
    XSetLineAttributes(app.display, app.gc, 2, LineSolid, CapRound, JoinRound);
    XDrawLines(app.display, app.canvas, app.gc, chevron, std::size(chevron), CoordModeOrigin);
    XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
}

qq::ui::ComposerBox videoPlayBox(const App::PhotoViewer &viewer)
{
    return {24, viewer.height - 64, 104, 44};
}

qq::ui::ComposerBox videoVolumeBox(const App::PhotoViewer &viewer)
{
    return {194, viewer.height - 64, std::max(32, viewer.width - 266), 44};
}

bool setVideoVolumeAt(App::PhotoViewer &viewer, int x)
{
    const auto box = videoVolumeBox(viewer);
    const int volume = std::clamp((x - box.x - 8) * 100 / (box.width - 16), 0, 100);
    return viewer.videoPlayer->setVolume(volume);
}

void drawVideoControls(App &app)
{
    const auto &viewer = *app.photoViewer;
    const auto &player = *viewer.videoPlayer;
    const auto play = videoPlayBox(viewer);
    fillRoundedRect(app, play.x, play.y, play.width, play.height, 22, kPrimary);
    const std::string label = player.paused() ? "播放" : "暂停";
    drawText(app, app.bodyFont, app.onPrimaryColor,
             play.x + (play.width - textWidth(app, app.bodyFont, label)) / 2,
             play.y + 28, label);

    const auto volume = videoVolumeBox(viewer);
    drawText(app, app.bodyFont, app.mutedColor, 146, volume.y + 28, "音量");
    const int railX = volume.x + 8;
    const int railWidth = volume.width - 16;
    const int centerY = volume.y + volume.height / 2;
    const int activeWidth = railWidth * player.volume() / 100;
    fillRoundedRect(app, railX, centerY - 2, railWidth, 4, 2, kSurfaceContainerHighest);
    fillRoundedRect(app, railX, centerY - 2, activeWidth, 4, 2, kPrimary);
    fillCircle(app, railX + activeWidth, centerY, 8, kPrimary);
    drawText(app, app.bodyFont, app.mutedColor, viewer.width - 60, volume.y + 28,
             std::to_string(player.volume()) + "%");
}

void closePhotoViewer(App &app, bool destroyWindow = true)
{
    if (!app.photoViewer) return;
    auto &viewer = *app.photoViewer;
    if (viewer.videoPlayer) viewer.videoPlayer.reset();
    if (destroyWindow && viewer.videoSurface != None) {
        XDestroyWindow(app.display, viewer.videoSurface);
    }
    viewer.videoSurface = None;
    if (viewer.buffer) XFreePixmap(app.display, viewer.buffer);
    if (destroyWindow) XDestroyWindow(app.display, viewer.window);
    app.photoViewer.reset();
}

void drawPhotoViewer(App &app);

qq::ui::PhotoSize photoDisplaySize(const App::PhotoViewer &viewer,
                                   const MediaImage &image,
                                   const qq::ui::ComposerBox &bounds)
{
    const auto fitted =
        qq::ui::fitPhoto(image.width, image.height, bounds.width, bounds.height);
    return {
        std::max(1, static_cast<int>(std::lround(fitted.width * viewer.zoom))),
        std::max(1, static_cast<int>(std::lround(fitted.height * viewer.zoom))),
    };
}

void clampPhotoPan(App::PhotoViewer &viewer, const MediaImage &image,
                   const qq::ui::ComposerBox &bounds)
{
    if (viewer.zoom <= 1.0) {
        viewer.zoom = 1.0;
        viewer.panX = 0.0;
        viewer.panY = 0.0;
        return;
    }
    const auto display = photoDisplaySize(viewer, image, bounds);
    const double maximumX = std::max(0, display.width - bounds.width) / 2.0;
    const double maximumY = std::max(0, display.height - bounds.height) / 2.0;
    viewer.panX = std::clamp(viewer.panX, -maximumX, maximumX);
    viewer.panY = std::clamp(viewer.panY, -maximumY, maximumY);
}

void drawZoomedPhoto(App &app, MediaImage &image,
                     const qq::ui::ComposerBox &bounds,
                     double zoom, double panX, double panY)
{
    const auto fitted =
        qq::ui::fitPhoto(image.width, image.height, bounds.width, bounds.height);
    const int width =
        std::max(1, static_cast<int>(std::lround(fitted.width * zoom)));
    const int height =
        std::max(1, static_cast<int>(std::lround(fitted.height * zoom)));
    const int x = bounds.x + (bounds.width - width) / 2
        + static_cast<int>(std::lround(panX));
    const int y = bounds.y + (bounds.height - height) / 2
        + static_cast<int>(std::lround(panY));
    XRectangle clip{
        static_cast<short>(bounds.x),
        static_cast<short>(bounds.y),
        static_cast<unsigned short>(bounds.width),
        static_cast<unsigned short>(bounds.height),
    };
    XSetClipRectangles(app.display, app.gc, 0, 0, &clip, 1, Unsorted);
    drawFittedPhoto(app, image, {x, y, width, height});
    XSetClipMask(app.display, app.gc, None);
}

void zoomPhotoAt(App &app, int mouseX, int mouseY, double factor)
{
    auto &viewer = *app.photoViewer;
    auto *image = viewer.image ? viewer.image.get()
                               : app.thumbnails.get(viewer.id);
    if (!image || viewer.kind == MediaKind::Video) return;
    const auto bounds = photoMediaBox(viewer);
    const double oldZoom = viewer.zoom;
    const double newZoom = std::clamp(oldZoom * factor, 1.0, 8.0);
    if (std::abs(newZoom - oldZoom) < 0.001) return;
    if (newZoom <= 1.0) {
        viewer.zoom = 1.0;
        viewer.panX = 0.0;
        viewer.panY = 0.0;
    } else {
        const double centerX = bounds.x + bounds.width / 2.0;
        const double centerY = bounds.y + bounds.height / 2.0;
        const double relativeX =
            (mouseX - centerX - viewer.panX) / oldZoom;
        const double relativeY =
            (mouseY - centerY - viewer.panY) / oldZoom;
        viewer.zoom = newZoom;
        viewer.panX = mouseX - centerX - relativeX * newZoom;
        viewer.panY = mouseY - centerY - relativeY * newZoom;
        clampPhotoPan(viewer, *image, bounds);
    }
    drawPhotoViewer(app);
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
    XSetForeground(app.display, app.gc, rgb(kSurface));
    XFillRectangle(app.display, app.canvas, app.gc, 0, 0, viewer.width, viewer.height);
    const bool video = viewer.kind == MediaKind::Video;
    const int centerX = viewer.width / 2;
    const int centerY = viewer.height / 2;
    const auto bounds = photoMediaBox(viewer);
    auto *image = viewer.image ? viewer.image.get() : app.thumbnails.get(viewer.id);
    if (video) {
        if (viewer.videoSurface != None) {
            XMoveResizeWindow(app.display, viewer.videoSurface,
                              bounds.x, bounds.y, bounds.width, bounds.height);
            XMapRaised(app.display, viewer.videoSurface);
        } else {
            const std::string label = "视频无法播放或链接已失效";
            drawText(app, app.bodyFont, app.errorColor,
                     centerX - textWidth(app, app.bodyFont, label) / 2,
                     centerY, label);
        }
    } else if (image && viewer.state != App::PhotoViewer::State::Loading) {
        advanceMediaFrame(*image, Clock::now());
        fillRoundedRect(app, bounds.x, bounds.y, bounds.width, bounds.height,
                        20, kSurfaceContainerLowest);
        clampPhotoPan(viewer, *image, bounds);
        drawZoomedPhoto(app, *image, bounds, viewer.zoom,
                        viewer.panX, viewer.panY);
        if (!viewer.image) {
            const std::string label = "原图不可用 · 当前显示缩略图";
            drawText(app, app.bodyFont, app.mutedColor,
                     centerX - textWidth(app, app.bodyFont, label) / 2,
                     viewer.height - 40, label);
        }
    } else if (viewer.state == App::PhotoViewer::State::Failed) {
        const std::string label = "图片加载失败或链接已失效";
        drawText(app, app.bodyFont, app.errorColor,
                 centerX - textWidth(app, app.bodyFont, label) / 2, centerY, label);
        const auto retryBox = photoRetryBox(viewer);
        fillRoundedRect(app, retryBox.x, retryBox.y, retryBox.width,
                        retryBox.height, 18, kPrimary);
        const std::string retry = "重试";
        drawText(app, app.bodyFont, app.onPrimaryColor,
                 centerX - textWidth(app, app.bodyFont, retry) / 2,
                 retryBox.y + 24, retry);
    } else {
        constexpr int side = 32;
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
        const int angle = static_cast<int>((millis % 1000) * 360 / 1000);
        XSetForeground(app.display, app.gc, rgb(kPrimary));
        XSetLineAttributes(app.display, app.gc, 3, LineSolid, CapRound, JoinRound);
        XDrawArc(app.display, app.canvas, app.gc, centerX - side / 2, centerY - side / 2,
                 side, side, angle * 64, 245 * 64);
        XSetLineAttributes(app.display, app.gc, 0, LineSolid, CapButt, JoinMiter);
        const std::string label = "正在加载图片…";
        drawText(app, app.bodyFont, app.mutedColor,
                 centerX - textWidth(app, app.bodyFont, label) / 2, centerY + 46, label);
    }
    if (video && viewer.videoPlayer) {
        drawVideoControls(app);
    } else if (!video) {
        if (viewer.zoom > 1.01) {
            const std::string zoom =
                std::to_string(static_cast<int>(std::lround(viewer.zoom * 100)))
                + "%";
            const int zoomWidth = textWidth(app, app.bodyFont, zoom) + 24;
            fillRoundedRect(app, viewer.width - zoomWidth - 16,
                            viewer.height - 40, zoomWidth, 24, 12,
                            kSurfaceContainer);
            drawText(app, app.bodyFont, app.mutedColor,
                     viewer.width - zoomWidth - 4, viewer.height - 23, zoom);
        }
        const std::string hint = "Esc 关闭";
        fillRoundedRect(app, centerX - 48, viewer.height - 34, 96, 24, 12,
                        kSurfaceContainer);
        drawText(app, app.bodyFont, app.mutedColor, centerX - 25,
                 viewer.height - 17, hint);
    }
    if (adjacentPhoto(app, -1)) drawPhotoArrow(app, -1);
    if (adjacentPhoto(app, 1)) drawPhotoArrow(app, 1);
    XCopyArea(app.display, app.canvas, viewer.window, app.gc, 0, 0, viewer.width, viewer.height, 0, 0);
    app.canvas = savedCanvas;
    XftDrawChange(app.textDraw, app.canvas);
    XFlush(app.display);
}

void acceptPhotoResult(App &app, const ImageLoader::Result &result)
{
    if (!app.photoViewer || app.photoViewer->kind == MediaKind::Video
        || app.photoViewer->id != result.key.id) return;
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

void showPhoto(App &app, const App::PhotoCard &photo)
{
    auto &viewer = *app.photoViewer;
    if (viewer.videoPlayer) {
        viewer.videoVolume = viewer.videoPlayer->volume();
        viewer.videoPlayer.reset();
    }
    if (viewer.videoSurface != None) XDestroyWindow(app.display, viewer.videoSurface);
    viewer.videoSurface = None;
    viewer.image.reset();
    viewer.volumeDragging = false;
    viewer.zoom = 1.0;
    viewer.panX = 0.0;
    viewer.panY = 0.0;
    viewer.panning = false;
    viewer.id = photo.id;
    viewer.url = photo.url;
    viewer.playbackUrl = photo.playbackUrl;
    viewer.kind = photo.kind;
    const bool video = photo.kind == MediaKind::Video;
    const bool localImage =
        !video && photo.url.empty() && app.thumbnails.get(photo.id);
    viewer.state = video || localImage ? App::PhotoViewer::State::Ready
                                       : App::PhotoViewer::State::Loading;
    const std::string title = video ? "QQ 视频播放" : "QQ 图片预览";
    XStoreName(app.display, viewer.window, title.c_str());
    XChangeProperty(app.display, viewer.window, XInternAtom(app.display, "_NET_WM_NAME", False),
                    XInternAtom(app.display, "UTF8_STRING", False), 8, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(title.c_str()),
                    static_cast<int>(title.size()));
    if (video) {
        const auto bounds = photoMediaBox(viewer);
        viewer.videoSurface = XCreateSimpleWindow(
            app.display, viewer.window, bounds.x, bounds.y, bounds.width, bounds.height,
            0, 0, BlackPixel(app.display, DefaultScreen(app.display)));
        XSelectInput(app.display, viewer.videoSurface,
                     StructureNotifyMask | KeyPressMask | ButtonPressMask);
        viewer.videoPlayer = std::make_unique<qq::ui::VideoPlayer>();
        XMapRaised(app.display, viewer.videoSurface);
        // libmpv opens its own X connection. Publish the parent window before
        // its renderer tries to create an embedded child on that connection.
        XSync(app.display, False);
        const bool opened = viewer.videoPlayer->open(
            viewer.videoSurface, viewer.playbackUrl);
        if (!opened) {
            viewer.videoPlayer.reset();
            XDestroyWindow(app.display, viewer.videoSurface);
            viewer.videoSurface = None;
            viewer.state = App::PhotoViewer::State::Failed;
        } else {
            viewer.videoPlayer->setVolume(viewer.videoVolume);
        }
    } else if (viewer.state == App::PhotoViewer::State::Loading) {
        loadPhoto(app);
    }
    drawPhotoViewer(app);
}

void switchPhoto(App &app, int direction)
{
    if (const auto photo = adjacentPhoto(app, direction)) showPhoto(app, *photo);
}

void openPhotoViewer(App &app, const App::PhotoCard &photo)
{
    if (app.photoViewer && app.photoViewer->id == photo.id) {
        XMapRaised(app.display, app.photoViewer->window);
        return;
    }
    if (!app.photoViewer) {
        const int screen = DefaultScreen(app.display);
        const int screenWidth = DisplayWidth(app.display, screen);
        const int screenHeight = DisplayHeight(app.display, screen);
        const int width = std::clamp(screenWidth - 120, 360, 900);
        const int height = std::clamp(screenHeight - 120, 300, 660);
        const Window window = XCreateSimpleWindow(
            app.display, RootWindow(app.display, screen), (screenWidth - width) / 2,
            (screenHeight - height) / 2, width, height, 0, 0, rgb(kPhotoBackdrop));
        if (!window) return;
        XClassHint windowClass{};
        windowClass.res_name = const_cast<char *>("qq-photo");
        windowClass.res_class = const_cast<char *>("QQ");
        XSetClassHint(app.display, window, &windowClass);
        XSizeHints hints{};
        hints.flags = PMinSize;
        hints.min_width = 360;
        hints.min_height = 300;
        XSetWMNormalHints(app.display, window, &hints);
        XSetWMProtocols(app.display, window, &app.wmDeleteWindow, 1);
        XSelectInput(app.display, window, ExposureMask | StructureNotifyMask | KeyPressMask
                     | ButtonPressMask | ButtonReleaseMask | Button1MotionMask);
        App::PhotoViewer viewer{};
        viewer.window = window;
        viewer.width = width;
        viewer.height = height;
        app.photoViewer.emplace(std::move(viewer));
    }
    if (app.selectedChat >= 0 && app.selectedChat < static_cast<int>(app.chats.size())) {
        const auto &chat = app.chats[app.selectedChat];
        app.photoViewer->chatUin = chat.uin;
        app.photoViewer->chatType = chat.type;
    }
    XMapRaised(app.display, app.photoViewer->window);
    showPhoto(app, photo);
}

bool handlePhotoWindowEvent(App &app, const XEvent &event)
{
    if (!app.photoViewer) return false;
    auto &viewer = *app.photoViewer;
    const bool videoEvent = viewer.videoSurface != None
        && event.xany.window == viewer.videoSurface;
    if (event.xany.window != viewer.window && !videoEvent) return false;
    if (event.type == KeyPress) {
        auto keyEvent = event.xkey;
        const auto key = XLookupKeysym(&keyEvent, 0);
        if (key == XK_Escape) {
            closePhotoViewer(app);
        } else if (key == XK_Left || key == XK_KP_Left) {
            switchPhoto(app, -1);
        } else if (key == XK_Right || key == XK_KP_Right) {
            switchPhoto(app, 1);
        } else if (key == XK_space && viewer.videoPlayer) {
            if (viewer.videoPlayer->togglePause()) drawPhotoViewer(app);
        } else if ((key == XK_Return || key == XK_KP_Enter)
                   && viewer.kind != MediaKind::Video
                   && viewer.state == App::PhotoViewer::State::Failed) {
            loadPhoto(app);
            drawPhotoViewer(app);
        }
        return true;
    }
    if (event.type == ButtonPress) {
        XSetInputFocus(app.display, viewer.window, RevertToParent, event.xbutton.time);
    }
    if (videoEvent) {
        if (event.type == DestroyNotify) {
            viewer.videoSurface = None;
        }
        return true;
    }
    if (event.type == MotionNotify && viewer.panning
        && (event.xmotion.state & Button1Mask) != 0) {
        auto *image = viewer.image ? viewer.image.get()
                                   : app.thumbnails.get(viewer.id);
        if (image) {
            viewer.panX =
                viewer.panOriginX + event.xmotion.x - viewer.panStartX;
            viewer.panY =
                viewer.panOriginY + event.xmotion.y - viewer.panStartY;
            clampPhotoPan(viewer, *image, photoMediaBox(viewer));
            drawPhotoViewer(app);
        }
    } else if (event.type == MotionNotify && viewer.volumeDragging) {
        if (setVideoVolumeAt(viewer, event.xmotion.x)) drawPhotoViewer(app);
    } else if (event.type == ButtonRelease && event.xbutton.button == Button1) {
        if (viewer.volumeDragging) {
            viewer.volumeDragging = false;
            if (setVideoVolumeAt(viewer, event.xbutton.x)) drawPhotoViewer(app);
        } else if (viewer.panning) {
            viewer.panning = false;
        }
    } else if (event.type == Expose && event.xexpose.count == 0) {
        drawPhotoViewer(app);
    } else if (event.type == ConfigureNotify
               && (viewer.width != event.xconfigure.width || viewer.height != event.xconfigure.height)) {
        viewer.width = event.xconfigure.width;
        viewer.height = event.xconfigure.height;
        if (viewer.buffer) XFreePixmap(app.display, viewer.buffer);
        viewer.buffer = None;
        drawPhotoViewer(app);
    } else if (event.type == ButtonPress
               && (event.xbutton.button == Button4
                   || event.xbutton.button == Button5)
               && viewer.kind != MediaKind::Video) {
        zoomPhotoAt(app, event.xbutton.x, event.xbutton.y,
                    event.xbutton.button == Button4 ? 1.15 : 1.0 / 1.15);
    } else if (event.type == ButtonPress && event.xbutton.button == Button1) {
        const auto &mouse = event.xbutton;
        if (photoArrowBox(viewer, -1).contains(mouse.x, mouse.y)) {
            switchPhoto(app, -1);
        } else if (photoArrowBox(viewer, 1).contains(mouse.x, mouse.y)) {
            switchPhoto(app, 1);
        } else if (viewer.videoPlayer && videoPlayBox(viewer).contains(mouse.x, mouse.y)) {
            if (viewer.videoPlayer->togglePause()) drawPhotoViewer(app);
        } else if (viewer.videoPlayer && videoVolumeBox(viewer).contains(mouse.x, mouse.y)) {
            viewer.volumeDragging = true;
            if (setVideoVolumeAt(viewer, mouse.x)) drawPhotoViewer(app);
        } else if (viewer.state == App::PhotoViewer::State::Failed
                   && viewer.kind != MediaKind::Video
                   && photoRetryBox(viewer).contains(mouse.x, mouse.y)) {
            loadPhoto(app);
            drawPhotoViewer(app);
        } else if (viewer.kind != MediaKind::Video && viewer.zoom > 1.01
                   && photoMediaBox(viewer).contains(mouse.x, mouse.y)) {
            viewer.panning = true;
            viewer.panStartX = mouse.x;
            viewer.panStartY = mouse.y;
            viewer.panOriginX = viewer.panX;
            viewer.panOriginY = viewer.panY;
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

void startFileDownload(App &app, const App::FileCard &file);

void closeForwardWindow(App &app, std::uint64_t id)
{
    const auto found = std::find_if(
        app.forwardViewers.begin(), app.forwardViewers.end(),
        [id](const auto &viewer) { return viewer.id == id; });
    if (found == app.forwardViewers.end()) return;
    if (found->buffer != None) XFreePixmap(app.display, found->buffer);
    if (found->window != None) XDestroyWindow(app.display, found->window);
    app.forwardViewers.erase(found);
}

void closeAllForwardWindows(App &app)
{
    for (auto &viewer : app.forwardViewers) {
        if (viewer.buffer != None) XFreePixmap(app.display, viewer.buffer);
        if (viewer.window != None) XDestroyWindow(app.display, viewer.window);
    }
    app.forwardViewers.clear();
}

void openForwardViewer(App &app, const App::ForwardCard &card)
{
    App::ForwardViewer viewer;
    const int screen = DefaultScreen(app.display);
    const int screenWidth = DisplayWidth(app.display, screen);
    const int screenHeight = DisplayHeight(app.display, screen);
    viewer.width = std::clamp(screenWidth - 180, 520, 860);
    viewer.height = std::clamp(screenHeight - 140, 480, 760);
    const int cascade =
        static_cast<int>(app.forwardViewers.size() % 5) * 24;
    viewer.window = XCreateSimpleWindow(
        app.display, RootWindow(app.display, screen),
        std::max(0, (screenWidth - viewer.width) / 2 + cascade),
        std::max(0, (screenHeight - viewer.height) / 2 + cascade),
        viewer.width, viewer.height, 0, 0, rgb(kSurface));
    if (viewer.window == None) return;
    XClassHint windowClass{};
    windowClass.res_name = const_cast<char *>("qq-forward");
    windowClass.res_class = const_cast<char *>("QQ");
    XSetClassHint(app.display, viewer.window, &windowClass);
    XSizeHints hints{};
    hints.flags = PMinSize;
    hints.min_width = 520;
    hints.min_height = 480;
    XSetWMNormalHints(app.display, viewer.window, &hints);
    XSetWMProtocols(app.display, viewer.window, &app.wmDeleteWindow, 1);
    XSelectInput(app.display, viewer.window,
                 ExposureMask | StructureNotifyMask | KeyPressMask
                     | ButtonPressMask);
    viewer.open = true;
    viewer.loading = true;
    viewer.id = ++app.nextMediaId;
    viewer.chatType = card.chatType;
    viewer.chatUin = card.chatUin;
    viewer.title = card.title.empty() ? "聊天记录" : card.title;
    const std::string windowTitle = "QQ - " + viewer.title;
    XStoreName(app.display, viewer.window, windowTitle.c_str());
    XChangeProperty(
        app.display, viewer.window,
        XInternAtom(app.display, "_NET_WM_NAME", False),
        XInternAtom(app.display, "UTF8_STRING", False), 8, PropModeReplace,
        reinterpret_cast<const unsigned char *>(windowTitle.c_str()),
        static_cast<int>(windowTitle.size()));
    XMapRaised(app.display, viewer.window);
    app.forwardViewers.push_back(std::move(viewer));
    std::string peerUid;
    const auto chat = findChat(app, card.chatUin, card.chatType);
    if (chat != app.chats.end()) peerUid = chat->uid;
    if (peerUid.empty()) {
        const auto contact = app.contacts.find(card.chatUin);
        if (contact != app.contacts.end()) peerUid = contact->second.uid;
    }
    app.api.loadForwarded(app.forwardViewers.back().id, card.resId,
                          card.chatUin, card.chatType, peerUid);
    drawForwardWindow(app, app.forwardViewers.back());
}

bool handleForwardClick(App &app, const XButtonEvent &mouse)
{
    if (mouse.button != Button1) return false;
    for (const auto &card : app.forwardCards) {
        if (!card.bounds.contains(mouse.x, mouse.y)) continue;
        openForwardViewer(app, card);
        return true;
    }
    return false;
}

bool handleForwardWindowEvent(App &app, const XEvent &event)
{
    const auto found = std::find_if(
        app.forwardViewers.begin(), app.forwardViewers.end(),
        [&event](const auto &viewer) {
            return viewer.open && viewer.window != None
                && event.xany.window == viewer.window;
        });
    if (found == app.forwardViewers.end()) return false;
    auto &viewer = *found;
    if (event.type == KeyPress) {
        const KeySym key = XLookupKeysym(
            const_cast<XKeyEvent *>(&event.xkey), 0);
        if (key == XK_Escape) {
            closeForwardWindow(app, viewer.id);
        } else if (key == XK_Up || key == XK_Page_Up) {
            viewer.scroll = std::max(0, viewer.scroll - 72);
            drawForwardWindow(app, viewer);
        } else if (key == XK_Down || key == XK_Page_Down) {
            viewer.scroll += 72;
            drawForwardWindow(app, viewer);
        }
        return true;
    }
    if (event.type == Expose && event.xexpose.count == 0) {
        drawForwardWindow(app, viewer);
        return true;
    }
    if (event.type == ConfigureNotify) {
        if (viewer.width != event.xconfigure.width
            || viewer.height != event.xconfigure.height) {
            viewer.width = std::max(1, event.xconfigure.width);
            viewer.height = std::max(1, event.xconfigure.height);
            if (viewer.buffer != None) XFreePixmap(app.display, viewer.buffer);
            viewer.buffer = None;
            drawForwardWindow(app, viewer);
        }
        return true;
    }
    if (event.type == ClientMessage
        && event.xclient.message_type
               == XInternAtom(app.display, "WM_PROTOCOLS", False)
        && static_cast<Atom>(event.xclient.data.l[0]) == app.wmDeleteWindow) {
        closeForwardWindow(app, viewer.id);
        return true;
    }
    if (event.type != ButtonPress) return false;
    const auto &mouse = event.xbutton;
    XSetInputFocus(app.display, viewer.window, RevertToParent, mouse.time);
    if (mouse.button == Button4 || mouse.button == Button5) {
        viewer.scroll = std::max(
            0, viewer.scroll + (mouse.button == Button4 ? -72 : 72));
        drawForwardWindow(app, viewer);
        return true;
    }
    if (mouse.button != Button1) return true;
    if (forwardWindowCloseButton(viewer).contains(mouse.x, mouse.y)) {
        closeForwardWindow(app, viewer.id);
        return true;
    }
    for (const auto &voice : viewer.voiceCards) {
        if (!voice.bounds.contains(mouse.x, mouse.y)) continue;
        toggleVoice(app, voice);
        drawForwardWindow(app, viewer);
        return true;
    }
    for (const auto &file : viewer.fileCards) {
        if (!file.bounds.contains(mouse.x, mouse.y)) continue;
        startFileDownload(app, file);
        drawForwardWindow(app, viewer);
        return true;
    }
    for (const auto &nested : viewer.nestedCards) {
        if (!nested.bounds.contains(mouse.x, mouse.y)) continue;
        openForwardViewer(
            app, App::ForwardCard{
                nested.bounds, nested.id, nested.resId,
                viewer.chatUin, viewer.chatType, nested.title});
        return true;
    }
    for (const auto &photo : viewer.photoCards) {
        if (!photo.bounds.contains(mouse.x, mouse.y)) continue;
        openPhotoViewer(app, photo);
        return true;
    }
    return true;
}

void startFileDownload(App &app, const App::FileCard &file)
{
    if (file.id == 0) return;
    if (const auto snapshot = app.fileDownloader.snapshot(file.id)) {
        if (snapshot->state == qq::ui::FileDownloader::State::Queued
            || snapshot->state == qq::ui::FileDownloader::State::Downloading
            || snapshot->state == qq::ui::FileDownloader::State::Completed) {
            return;
        }
    }
    auto &state = app.fileStates[file.id];
    if (state.resolving) return;
    state.error.clear();
    state.fileName = file.fileName;
    state.fileSize = file.fileSize;
    if (!file.url.empty()) {
        state.resolving = false;
        app.fileDownloader.request(
            file.id, file.url, file.fileName, file.fileSize);
        return;
    }
    if ((file.chatType == 82 && file.fileId.empty())
        || (file.chatType != 82 && file.fileUuid.empty())) {
        state.error = "文件下载地址不可用";
        return;
    }
    std::string peerUid;
    if (file.chatType != 82) {
        const auto contact = app.contacts.find(file.chatUin);
        if (contact != app.contacts.end()) peerUid = contact->second.uid;
    }
    state.resolving = true;
    app.api.resolveFileUrl(
        file.id, file.chatUin, file.chatType, peerUid,
        file.fileId, file.fileUuid, file.fileHash,
        file.fileMd5, file.fileName, file.fileSize);
}

bool handleFileClick(App &app, const XButtonEvent &mouse)
{
    if (mouse.button != Button1) return false;
    for (const auto &file : app.fileCards) {
        if (!file.bounds.contains(mouse.x, mouse.y)) continue;
        startFileDownload(app, file);
        return true;
    }
    return false;
}

void openMessageMenu(App &app, const App::MessageHit &hit,
                     const XButtonEvent &mouse)
{
    auto *message = messageByUiId(app, hit.uiId);
    if (!message) return;
    const auto &chat = app.chats[app.selectedChat];
    ensureGroupRoles(app, static_cast<std::size_t>(app.selectedChat));
    const auto entries = messageMenuEntries(
        *message, true, canRecallMessage(app, chat, *message), !groupReadOnly(app));
    const int width = 180;
    const int height = 12 + static_cast<int>(entries.size()) * 42;
    const int x = std::clamp(
        mouse.x, kSidebarWidth + 8,
        std::max(kSidebarWidth + 8, app.windowWidth - width - 8));
    const int y = std::clamp(
        mouse.y, kTopBarHeight + 8,
        std::max(kTopBarHeight + 8, app.windowHeight - height - 8));
    app.messageMenu.open = true;
    app.messageMenu.uiId = hit.uiId;
    app.messageMenu.bounds = {x, y, width, height};
    app.selectedMessageId = hit.uiId;
}

bool handleMessageMenuClick(App &app, const XButtonEvent &mouse)
{
    if (!app.messageMenu.open) return false;
    if (mouse.button != Button1
        || !app.messageMenu.bounds.contains(mouse.x, mouse.y)) {
        app.messageMenu.open = false;
        return true;
    }
    auto *message = messageByUiId(app, app.messageMenu.uiId);
    if (!message) {
        app.messageMenu.open = false;
        return true;
    }
    const auto &chat = app.chats[app.selectedChat];
    const auto entries = messageMenuEntries(
        *message, app.selectedMessageId == message->uiId,
        canRecallMessage(app, chat, *message), !groupReadOnly(app));
    for (int index = 0; index < static_cast<int>(entries.size()); ++index) {
        if (!messageMenuItemBox(app, index).contains(mouse.x, mouse.y)) {
            continue;
        }
        const auto action = entries[index].second;
        if (action == MessageMenuAction::Reply) {
            startReply(app, *message);
        } else if (action == MessageMenuAction::Recall) {
            if (app.selectedChat >= 0
                && static_cast<std::size_t>(app.selectedChat)
                       < app.chats.size()) {
                auto &chat = app.chats[app.selectedChat];
                message->recalling = true;
                message->recalled = false;
                app.api.recallMessage(
                    chat.uin, chat.uid, chat.type, message->sequence,
                    static_cast<std::uint32_t>(message->random),
                    message->time, message->clientSequence);
            }
        } else if (action == MessageMenuAction::Copy) {
            std::string text = hasTextSelection(app)
                ? selectedMessageText(app) : message->text;
            if (text.empty()) {
                text = message->mediaKind == MediaKind::Voice ? "[语音]"
                    : message->mediaKind == MediaKind::Image ? "[图片]"
                    : message->mediaKind == MediaKind::Video ? "[视频]"
                    : message->mediaKind == MediaKind::File
                        ? "[文件] " + message->fileName
                        : "[消息]";
            }
            app.composer.copyTextToClipboard(text, mouse.time);
        } else if (action == MessageMenuAction::JumpQuote
                   && message->reply) {
            jumpToReply(app, *message->reply);
        } else if (action == MessageMenuAction::ToggleSelect) {
            app.selectedMessageId =
                app.selectedMessageId == message->uiId ? 0 : message->uiId;
        }
        app.messageMenu.open = false;
        return true;
    }
    app.messageMenu.open = false;
    return true;
}

bool handleMessageClick(App &app, const XButtonEvent &mouse)
{
    for (const auto &hit : app.messageHits) {
        if (!hit.bounds.contains(mouse.x, mouse.y)) continue;
        if (mouse.button == Button3) {
            openMessageMenu(app, hit, mouse);
            return true;
        }
        if (mouse.button != Button1) return true;
        const auto position = textPositionAt(app, mouse.x, mouse.y);
        const std::uint32_t elapsed =
            static_cast<std::uint32_t>(mouse.time - app.lastMessageClickTime);
        const bool doubleClick =
            app.lastClickedMessage == hit.uiId && elapsed <= 400;
        app.selectedMessageId = hit.uiId;
        app.lastClickedMessage = hit.uiId;
        app.lastMessageClickTime = mouse.time;
        if (position) {
            app.textAnchor = position;
            app.textFocus = position;
            app.textSelecting = true;
        }
        auto *message = messageByUiId(app, hit.uiId);
        if (doubleClick && message) startReply(app, *message);
        app.messageMenu.open = false;
        return true;
    }
    return false;
}

bool handleReplyClick(App &app, const XButtonEvent &mouse)
{
    if (mouse.button != Button1) return false;
    for (const auto &hit : app.replyHits) {
        if (!hit.bounds.contains(mouse.x, mouse.y)) continue;
        jumpToReply(app, hit.quote);
        return true;
    }
    return false;
}

std::uint64_t messageVoiceId(const ChatItem::Message &message)
{
    return (1ULL << 63) | message.uiId;
}

std::uint64_t forwardedVoiceId(std::uint64_t mediaId)
{
    return (1ULL << 62) | mediaId;
}

int voiceCardWidth(std::uint32_t duration)
{
    const int seconds = std::clamp(
        static_cast<int>(duration == 0 ? 1 : duration), 1, 60);
    return std::clamp(
        kVoiceCardMinWidth + seconds * 3,
        kVoiceCardMinWidth, kVoiceCardMaxWidth);
}

void stopVoicePlayback(App &app)
{
    app.voicePlayer.reset();
    app.activeVoiceId = 0;
    app.voiceRetryUrl.clear();
}

void toggleVoice(App &app, const App::VoiceCard &card)
{
    if (app.activeVoiceId == card.id && !app.voicePlayer) return;
    if (app.activeVoiceId == card.id && app.voicePlayer) {
        if (!app.voicePlayer->failed()) {
            app.voicePlayer->togglePause();
            return;
        }
        stopVoicePlayback(app);
    }
    stopVoicePlayback(app);
    if (app.unavailableVoiceId == card.id) app.unavailableVoiceId = 0;
    const auto snapshot = app.voiceAudio.snapshot(card.id);
    if (snapshot && snapshot->state == qq::ui::VoiceAudio::State::Ready) {
        auto player = std::make_unique<qq::ui::VideoPlayer>();
        if (player->openAudio(snapshot->path)) {
            app.voicePlayer = std::move(player);
            app.activeVoiceId = card.id;
            return;
        }
        app.unavailableVoiceId = card.id;
        return;
    }
    app.activeVoiceId = card.id;
    const bool downloadFailed = snapshot && snapshot->state == qq::ui::VoiceAudio::State::Failed
        && snapshot->error == "语音下载失败";
    if ((card.url.empty() || downloadFailed) && card.chatUin != 0) {
        app.voiceRetryUrl = card.url;
        const auto chat = findChat(app, card.chatUin, 166);
        app.api.recoverVoiceUrl(card.id, card.chatUin,
                               chat == app.chats.end() ? "" : chat->uid, card.message);
    } else if (card.url.empty()) {
        app.unavailableVoiceId = card.id;
        app.activeVoiceId = 0;
    } else {
        app.voiceAudio.request(card.id, card.url);
    }
}

bool handleVoiceClick(App &app, const XButtonEvent &mouse)
{
    if (mouse.button != Button1) return false;
    for (const auto &voice : app.voiceCards) {
        if (!voice.bounds.contains(mouse.x, mouse.y)) continue;
        toggleVoice(app, voice);
        return true;
    }
    return false;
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
            return true;
        }
        return false;
    }
    app.photoClick = {};
    return false;
}

int nextMediaAnimationDelay(App &app)
{
    const auto now = Clock::now();
    int delay = -1;
    const auto consider = [&](const MediaImage *image) {
        const int remaining = mediaFrameDelay(image, now);
        if (remaining >= 0 && (delay < 0 || remaining < delay)) delay = remaining;
    };
    for (const auto id : app.animatedMedia) consider(app.thumbnails.get(id));
    if (app.photoViewer) {
        auto &viewer = *app.photoViewer;
        consider(viewer.image ? viewer.image.get()
                              : app.thumbnails.get(viewer.id));
    }
    return delay;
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
        stopVoicePlayback(app);
        app.draftMentions.clear();
        app.mentionOpen = false;
        app.mentionRows.clear();
        app.mentionQuery.clear();
        app.avatarMenu.open = false;
        app.pendingReply = {};
        app.pendingJump.reset();
        app.selectedMessageId = 0;
        app.textAnchor.reset();
        app.textFocus.reset();
        app.textSelecting = false;
        app.messageMenu.open = false;
    }
    if (app.selectedChat != index) {
        app.attachments.clear();
        app.fileAttachments.clear();
        app.attachmentHover = -1;
        if (app.selectedChat >= 0) app.chats[app.selectedChat].draft = app.composer.text();
        app.selectedChat = index;
        app.composer.setText(app.chats[index].draft);
        app.chats[index].draft.clear();
    }
    app.chats[index].unreadCount = 0;
    app.composer.setFocused(!groupReadOnly(app));
    ensureHistoryLoaded(app, static_cast<std::size_t>(index), ChatHistory::Trigger::Reselect);
    ensureGroupRoles(app, static_cast<std::size_t>(index));
}

void sendComposer(App &app)
{
    if (app.connection != QqLoginApi::State::Succeeded || groupReadOnly(app)) return;
    if (app.selectedChat < 0
        || static_cast<std::size_t>(app.selectedChat) >= app.chats.size()) {
        return;
    }
    const auto &selected = app.chats[app.selectedChat];
    const std::uint64_t uin = selected.uin;
    const std::string uid = selected.uid;
    const int type = selected.type;
    const std::string text = app.composer.text();
    if (type != 82 && (type != 166 || uid.empty())) return;
    const bool hasText =
        text.find_first_not_of(" \t\n") != std::string::npos;
    if (!hasText && app.attachments.empty() && !hasReadyFiles(app)) return;
    const bool hasImages = !app.attachments.empty();
    const bool hasOptimisticMessage = hasText || hasImages;
    std::vector<qq::MentionTarget> outgoingMentions;
    if (type == 82) {
        for (const auto &mention : app.draftMentions) {
            if (!mention.name.empty()
                && text.find("@" + mention.name) != std::string::npos) {
                outgoingMentions.push_back(
                    {mention.uin, mention.uid, mention.name});
            }
        }
    }

    const auto chat = findChat(app, uin, type);
    if (chat == app.chats.end()) return;
    const auto now = static_cast<std::int64_t>(std::time(nullptr));
    ChatItem::Message optimistic;
    optimistic.uiId = ++app.nextUiMessageId;
    optimistic.outgoing = true;
    optimistic.fromUin = app.selfUin;
    optimistic.text = hasText ? text : "[图片]";
    optimistic.time = now;
    optimistic.pending = true;
    optimistic.statusVisible = true;
    const std::optional<qq::ReplyQuote> outgoingReply =
        app.pendingReply.active
            ? std::optional<qq::ReplyQuote>(app.pendingReply.quote)
            : std::nullopt;
    optimistic.reply = outgoingReply;

    std::vector<QqLoginApi::ImageSend> outgoingImages;
    if (!app.attachments.empty()) {
        std::vector<std::uint64_t> ids;
        ids.reserve(app.attachments.size());
        outgoingImages.reserve(app.attachments.size());
        for (auto &attachment : app.attachments) {
            ids.push_back(attachment.previewId);
            outgoingImages.push_back({
                std::move(attachment.image.bytes),
                attachment.image.width,
                attachment.image.height,
                attachment.image.pictureFormat,
            });
        }
        optimistic.mediaKind = MediaKind::Image;
        optimistic.mediaId = ids.front();
        optimistic.extraMediaIds.assign(ids.begin() + 1, ids.end());
        optimistic.mediaOnly = !hasText;
        optimistic.localId = ids.front();
        if (const auto *thumbnail = app.thumbnails.get(ids.front())) {
            optimistic.mediaAnimated = thumbnail->frames.size() > 1;
        }
    }
    for (auto &file : app.fileAttachments) {
        if (file.stage != 0) continue;
        app.api.sendFile(uin, uid, file.file.path, type, file.id);
        file.stage = 1;
    }
    app.attachments.clear();
    app.attachmentHover = -1;

    if (hasOptimisticMessage) {
        const std::size_t previousSize = chat->messages.size();
        chat->history.inserted(previousSize, previousSize);
        chat->messages.push_back(optimistic);
        app.messageBytes += optimistic.storageSize();
    }
    if (hasOptimisticMessage) {
        chat->preview = optimistic.text;
        chat->lastActivity = now;
    }
    chat->history.scroll = 0;
    chat->history.firstVisible = 0;
    reorderChats(app);

    if (!outgoingImages.empty()) {
        app.api.sendBatch(uin, uid, hasText ? text : "", std::move(outgoingImages),
                          type, optimistic.localId, outgoingReply,
                          std::move(outgoingMentions));
    } else if (hasText) {
        app.api.sendMessage(uin, uid, text, type, outgoingReply,
                            std::move(outgoingMentions));
    }
    app.pendingReply = {};
    app.draftMentions.clear();
    app.mentionOpen = false;
    app.mentionDismissed = true;
    app.mentionRows.clear();
    app.mentionTextSnapshot.clear();
    app.composer.setText();
    app.composer.setFocused(true);
    app.mainDirty = false;
    render(app);
}

void stagePickedImages(App &app, std::vector<qq::ui::PickedImage> images)
{
    if (groupReadOnly(app)) return;
    for (auto &image : images) {
        if (attachmentCount(app) >= 8) break;
        auto thumbnail = makeMediaImage(app, image.bytes);
        if (!thumbnail) continue;
        const std::uint64_t id = ++app.nextMediaId;
        app.thumbnails.store(id, std::move(thumbnail));
        app.attachments.push_back({std::move(image), id});
    }
    if (app.attachments.empty()) return;
    app.attachmentHover = -1;
    render(app);
}

void stagePickedFiles(App &app, std::vector<qq::ui::PickedFile> files)
{
    if (groupReadOnly(app)) return;
    std::vector<qq::ui::PickedImage> images;
    std::vector<qq::ui::PickedFile> ordinaryFiles;
    for (auto &file : files) {
        if (file.image) {
            images.push_back(std::move(*file.image));
        } else {
            ordinaryFiles.push_back(std::move(file));
        }
    }
    if (!images.empty()) stagePickedImages(app, std::move(images));
    for (auto &file : ordinaryFiles) {
        if (attachmentCount(app) >= 8) break;
        const auto id = ++app.nextMediaId;
        App::PendingFile pending;
        pending.file = std::move(file);
        pending.id = id;
        if (app.selectedChat >= 0
            && static_cast<std::size_t>(app.selectedChat) < app.chats.size()) {
            pending.chatUin = app.chats[app.selectedChat].uin;
            pending.chatType = app.chats[app.selectedChat].type;
            pending.chatUid = app.chats[app.selectedChat].uid;
        }
        app.fileAttachments.push_back(std::move(pending));
    }
    if (!ordinaryFiles.empty()) render(app);
}

void resetFileDrag(App &app)
{
    app.fileDragActive = false;
    app.fileDropPending = false;
    app.fileDragSource = None;
    app.fileDropProperty = None;
    app.fileDropTime = CurrentTime;
}

void sendXdndStatus(App &app, Window source)
{
    if (source == None) return;
    XEvent reply{};
    reply.xclient.type = ClientMessage;
    reply.xclient.display = app.display;
    reply.xclient.window = source;
    reply.xclient.message_type = XInternAtom(app.display, "XdndStatus", False);
    reply.xclient.format = 32;
    reply.xclient.data.l[0] = static_cast<long>(app.window);
    reply.xclient.data.l[1] = 1;
    reply.xclient.data.l[2] = 0;
    reply.xclient.data.l[3] = 0;
    reply.xclient.data.l[4] =
        static_cast<long>(XInternAtom(app.display, "XdndActionCopy", False));
    XSendEvent(app.display, source, False, NoEventMask, &reply);
    XFlush(app.display);
}

void sendXdndFinished(App &app, Window source, bool accepted)
{
    if (source == None) return;
    XEvent reply{};
    reply.xclient.type = ClientMessage;
    reply.xclient.display = app.display;
    reply.xclient.window = source;
    reply.xclient.message_type = XInternAtom(app.display, "XdndFinished", False);
    reply.xclient.format = 32;
    reply.xclient.data.l[0] = static_cast<long>(app.window);
    reply.xclient.data.l[1] = accepted ? 1 : 0;
    reply.xclient.data.l[2] = accepted
        ? static_cast<long>(XInternAtom(app.display, "XdndActionCopy", False)) : 0;
    XSendEvent(app.display, source, False, NoEventMask, &reply);
    XFlush(app.display);
}

bool handleFileDropEvent(App &app, const XEvent &event)
{
    if (groupReadOnly(app)) return false;
    if (app.page != Page::Main) return false;
    const Atom xdndEnter = XInternAtom(app.display, "XdndEnter", False);
    const Atom xdndPosition = XInternAtom(app.display, "XdndPosition", False);
    const Atom xdndLeave = XInternAtom(app.display, "XdndLeave", False);
    const Atom xdndDrop = XInternAtom(app.display, "XdndDrop", False);
    const Atom xdndSelection = XInternAtom(app.display, "XdndSelection", False);
    const Atom uriList = XInternAtom(app.display, "text/uri-list", False);
    const Atom property = XInternAtom(app.display, "QQ_XDND_URI", False);

    if (event.type == ClientMessage && event.xclient.window == app.window
        && event.xclient.format == 32) {
        if (event.xclient.message_type == xdndEnter) {
            app.fileDragActive = true;
            app.fileDropPending = false;
            app.fileDragSource =
                static_cast<Window>(event.xclient.data.l[0]);
            sendXdndStatus(app, app.fileDragSource);
            render(app);
            return true;
        }
        if (event.xclient.message_type == xdndPosition) {
            if (app.fileDragSource == None) {
                app.fileDragSource =
                    static_cast<Window>(event.xclient.data.l[0]);
            }
            sendXdndStatus(app, app.fileDragSource);
            return true;
        }
        if (event.xclient.message_type == xdndLeave) {
            resetFileDrag(app);
            render(app);
            return true;
        }
        if (event.xclient.message_type == xdndDrop && !app.fileDropPending) {
            app.fileDragActive = true;
            app.fileDropPending = true;
            app.fileDropProperty = property;
            app.fileDropTime = static_cast<Time>(event.xclient.data.l[2]);
            XDeleteProperty(app.display, app.window, property);
            XConvertSelection(app.display, xdndSelection, uriList, property,
                              app.window, app.fileDropTime);
            XFlush(app.display);
            render(app);
            return true;
        }
    }
    if (event.type == SelectionNotify
        && app.fileDropPending
        && event.xselection.requestor == app.window
        && event.xselection.selection == xdndSelection
        && event.xselection.target == uriList
        && event.xselection.property == app.fileDropProperty) {
        Atom type = None;
        int format = 0;
        unsigned long count = 0;
        unsigned long remaining = 0;
        unsigned char *data = nullptr;
        std::vector<qq::ui::PickedImage> images;
        std::vector<qq::ui::PickedFile> files;
        if (XGetWindowProperty(
                app.display, app.window, property, 0, 16384, False,
                AnyPropertyType, &type, &format, &count, &remaining, &data)
                == Success && data && count > 0) {
            std::string uris(reinterpret_cast<char *>(data), count);
            std::size_t start = 0;
            while (start < uris.size()) {
                const auto end = uris.find_first_of("\r\n", start);
                const std::string uri =
                    uris.substr(start, end == std::string::npos
                                           ? std::string::npos : end - start);
                if (!uri.empty() && uri.front() != '#') {
                    if (auto file = qq::ui::fileFromUri(uri)) {
                        if (file->image) {
                            images.push_back(std::move(*file->image));
                        } else {
                            files.push_back(std::move(*file));
                        }
                    }
                }
                if (end == std::string::npos) break;
                start = uris.find_first_not_of("\r\n", end);
                if (start == std::string::npos) break;
            }
        }
        if (data) XFree(data);
        const Window source = app.fileDragSource;
        resetFileDrag(app);
        const bool accepted = !images.empty() || !files.empty();
        sendXdndFinished(app, source, accepted);
        if (!accepted) render(app);
        if (!images.empty()) stagePickedImages(app, std::move(images));
        if (!files.empty()) stagePickedFiles(app, std::move(files));
        return true;
    }
    return false;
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
    app.fileCards.clear();
    app.forwardCards.clear();
    app.voiceCards.clear();
    closeAllForwardWindows(app);
    app.fileStates.clear();
    app.messageHits.clear();
    app.replyHits.clear();
    app.messageTextLayouts.clear();
    app.selectedMessageId = 0;
    app.textAnchor.reset();
    app.textFocus.reset();
    app.textSelecting = false;
    app.messageMenu.open = false;
    app.pendingReply = {};
    app.pendingJump.reset();
    app.draftMentions.clear();
    app.mentionOpen = false;
    app.mentionDismissed = false;
    app.mentionRows.clear();
    app.mentionQuery.clear();
    app.mentionTextSnapshot.clear();
    app.avatarMenu.open = false;
    app.photoClick = {};
    stopVoicePlayback(app);
    closePhotoViewer(app);
    app.canvas = app.mainBuffer;
    XftDrawChange(app.textDraw, app.canvas);
    app.composer.setFocused(true);
    app.chats.clear();
    app.messageBytes = 0;
    app.contacts.clear();
    app.uidToUin.clear();
    app.groupPermissions.clear();
    app.groupMembers.clear();
    app.groupRolesLoaded.clear();
    app.groupRolesLoading.clear();
    app.selectedChat = -1;
    app.chatScroll = 0;
    app.contactsLoaded = false;
    app.syncMessage = "正在同步会话…";
    if (app.qrImage) {
        app.qrImage->data = nullptr;
        XDestroyImage(app.qrImage);
        app.qrImage = nullptr;
    }
    const int screen = DefaultScreen(app.display);
    const int x = std::max(0, (DisplayWidth(app.display, screen) - kMainWidth) / 2);
    const int y = std::max(0, (DisplayHeight(app.display, screen) - kMainHeight) / 2);
    app.windowWidth = kMainWidth;
    app.windowHeight = kMainHeight;
    XSizeHints hints{};
    hints.flags = PMinSize;
    hints.min_width = 800;
    hints.min_height = 480;
    XSetWMNormalHints(app.display, app.window, &hints);
    XMoveResizeWindow(app.display, app.window, x, y, kMainWidth, kMainHeight);
    setWindowTitle(app, "QQ");
    render(app);
}

bool initX11(App &app)
{
    std::setlocale(LC_ALL, "");
    std::setlocale(LC_NUMERIC, "C");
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
                                     rgb(kSurface));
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
            icon[2 + y * iconSide + x] = 0xff000000UL | kPrimary;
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
                    icon[2 + y * iconSide + x] = 0xff000000UL | kOnPrimary;
                }
            }
        }
    };
    strokeCircle(23, 26, 10);
    strokeCircle(41, 37, 10);
    for (int i = 0; i < 9; ++i) {
        icon[2 + (49 + i) * iconSide + (49 + i)] = 0xff000000UL | kOnPrimary;
        icon[2 + (49 + i) * iconSide + (50 + i)] = 0xff000000UL | kOnPrimary;
    }
    XChangeProperty(app.display, app.window,
                    XInternAtom(app.display, "_NET_WM_ICON", False),
                    XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<unsigned char *>(icon.data()),
                    static_cast<int>(icon.size()));
    app.composer.init(app.display, app.window);
    XSelectInput(app.display, app.window,
                 ExposureMask | StructureNotifyMask | app.composer.eventMask());
    const Atom xdndAware = XInternAtom(app.display, "XdndAware", False);
    const long xdndVersion = 5;
    XChangeProperty(app.display, app.window, xdndAware, XA_ATOM, 32,
                    PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&xdndVersion), 1);
    app.canvas = app.window;
    app.mainBuffer = XCreatePixmap(app.display, app.window, kMainWidth, kMainHeight,
                                    DefaultDepth(app.display, screen));
    app.gc = XCreateGC(app.display, app.window, 0, nullptr);
    XSetGraphicsExposures(app.display, app.gc, False);
    app.textDraw = XftDrawCreate(app.display, app.canvas, app.visual, app.colormap);
    app.smallFont = XftFontOpenName(app.display, screen, "sans:size=9");
    if (!app.smallFont) return false;
    app.titleFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=12:weight=bold");
    app.bodyFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=11");
    if (!app.titleFont) {
        app.titleFont = XftFontOpenName(app.display, screen, "sans:size=12:weight=bold");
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
    XftColorAllocName(app.display, app.visual, app.colormap, "#68bfff", &app.accentColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#f2f6fa", &app.textColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#a2b6c9", &app.mutedColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#ffffff", &app.buttonColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#082237", &app.onPrimaryColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#e1f1ff",
                      &app.onPrimaryContainerColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#6dd58c", &app.successColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#ffb4ab", &app.errorColor);

    app.wmDeleteWindow =
        XInternAtom(app.display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(app.display, app.window, &app.wmDeleteWindow, 1);
    XSizeHints loginHints{};
    loginHints.flags = PMinSize;
    loginHints.min_width = 380;
    loginHints.min_height = kLoginHeight;
    XSetWMNormalHints(app.display, app.window, &loginHints);
    XMapWindow(app.display, app.window);
    return true;
}
} // namespace

static int runClient(bool resume)
{
    const char *home = std::getenv("HOME");
    std::string cache = std::string(home ? home : "/tmp") + "/.cache/qq-login-api";
    ::mkdir(cache.c_str(), 0700);
    ::chdir(cache.c_str());

    App app;
    if (!initX11(app)) return 1;
    std::fprintf(stderr, "安全签名: %s\n",
                 qq::security::usingVmSigner() ? "内置 VM 签名" : "签名不可用");
    app.api.onState = [&app](QqLoginApi::State state, const std::string &message) {
        if (state != QqLoginApi::State::Succeeded && app.searching) {
            app.searching = false;
            app.searchQuery.clear();
        }
        app.connection = state;
        app.status = message;
        if (state == QqLoginApi::State::SignedOut && app.page == Page::Login) {
            app.page = Page::Main;
            app.canvas = app.mainBuffer;
            XftDrawChange(app.textDraw, app.canvas);
        }
        if (app.page == Page::Main) {
            setWindowTitle(app, state == QqLoginApi::State::Succeeded ? "QQ" : "QQ · " + message);
            if (state == QqLoginApi::State::SignedOut) {
                closeAllForwardWindows(app);
                closePhotoViewer(app);
                stopVoicePlayback(app);
                render(app);
                app.notifier.notify("QQ 已下线", message, 0);
                return;
            } else if (state == QqLoginApi::State::Offline) {
                app.notifier.notify("QQ 连接中断", message, 0);
            }
        }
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
        if (!app.searching && !app.filter && app.selectedChat >= 0) {
            const int rows = visibleChatRows(app);
            if (app.selectedChat < app.chatScroll) {
                app.chatScroll = app.selectedChat;
            } else if (app.selectedChat >= app.chatScroll + rows) {
                app.chatScroll =
                    std::max(0, app.selectedChat - rows + 1);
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
                               const std::string &mediaUrl,
                               const std::string &mediaDownloadUrl,
                               bool mediaOnly,
                               bool mediaAnimated,
                               std::uint64_t sequence, std::vector<qq::FaceSpan> faces,
                               std::optional<qq::ReplyQuote> reply,
                               const std::string &fileName,
                               std::uint64_t fileSize,
                               const std::string &fileId,
                               const std::string &fileUuid,
                               const std::string &fileHash,
                               const std::string &fileMd5,
                               const std::string &forwardResId,
                               const std::string &fromUid,
                               std::uint64_t messageId,
                               std::uint64_t random,
                               std::uint64_t clientSequence,
                               std::uint32_t voiceDuration) {
        if (chatUin == 0) return;
        const bool viewingThisChat = app.windowFocused
            && app.selectedChat >= 0
            && static_cast<std::size_t>(app.selectedChat) < app.chats.size()
            && app.chats[app.selectedChat].uin == chatUin
            && app.chats[app.selectedChat].type == type;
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
        if (type == 82 && fromUin != 0) {
            auto &member = app.groupMembers[chatUin][fromUin];
            if (!fromUid.empty()) member.uid = fromUid;
            if (!senderName.empty()) member.name = senderName;
        }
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
        if (mediaKind == MediaKind::Voice) {
            const auto existing = std::find_if(near, until, [&](const ChatItem::Message &m) {
                return m.mediaKind == MediaKind::Voice
                    && qq::sameVoiceMessage(
                        {m.fromUin, m.time, m.sequence, m.messageId, m.random, m.clientSequence},
                        {fromUin, time, sequence, messageId, random, clientSequence});
            });
            if (existing != until) {
                if (!mediaUrl.empty()
                    && app.messageBytes + mediaUrl.capacity() <= kMessageCacheBytes) {
                    app.messageBytes -= existing->storageSize();
                    existing->mediaUrl = mediaUrl;
                    app.messageBytes += existing->storageSize();
                    if (app.unavailableVoiceId == messageVoiceId(*existing)) {
                        app.unavailableVoiceId = 0;
                    }
                }
                if (voiceDuration) existing->voiceDuration = voiceDuration;
                app.mainDirty = true;
                return;
            }
        }
        ChatItem::Message *optimistic = nullptr;
        if (outgoing && mediaKind == MediaKind::File) {
            const auto matching = std::find_if(
                near, until, [&](const ChatItem::Message &message) {
                    return message.outgoing && message.fromUin == fromUin
                        && message.mediaKind == MediaKind::File
                        && message.localId != 0
                        && (!message.sequence || !sequence || message.sequence == sequence)
                        && ((!fileId.empty() && message.fileId == fileId)
                            || (!fileUuid.empty() && message.fileUuid == fileUuid));
                });
            if (matching != until) optimistic = &*matching;
        }
        if (!optimistic && outgoing && !history) {
            if (sequence) {
                const auto matching = std::find_if(
                    near, until, [&](const ChatItem::Message &message) {
                        return message.outgoing && message.fromUin == fromUin
                            && message.localId != 0 && message.sequence == sequence;
                    });
                if (matching != until) optimistic = &*matching;
            }
            const auto pending = std::find_if(
                iterator->messages.begin(), iterator->messages.end(),
                [&](const ChatItem::Message &message) {
                    return message.pending && message.outgoing
                        && message.fromUin == fromUin
                        && message.text == text;
                });
            if (!optimistic && pending != iterator->messages.end()) optimistic = &*pending;
        }
        const bool duplicate = optimistic
            || std::any_of(
                near, until,
                [&](const ChatItem::Message &message) {
                    if (message.outgoing != outgoing || message.fromUin != fromUin
                        || message.text != text) return false;
                    if (message.sequence && sequence) return message.sequence == sequence;
                    if (message.faces != faces || message.reply != reply
                        || message.mediaUrl != mediaUrl
                        || message.mediaDownloadUrl != mediaDownloadUrl
                        || message.fileName != fileName
                        || message.fileSize != fileSize
                        || message.fileId != fileId
                        || message.fileUuid != fileUuid
                        || message.forwardResId != forwardResId
                        || message.fromUid != fromUid
                        || message.messageId != messageId) return false;
                    return true;
                });
        if (optimistic) {
            app.messageBytes -= optimistic->storageSize();
            optimistic->pending = false;
            optimistic->failed = false;
            if (sequence) optimistic->sequence = sequence;
            optimistic->messageId = messageId;
            optimistic->random = random;
            optimistic->clientSequence = clientSequence;
            optimistic->fromUid = fromUid;
            if (optimistic->mediaKind == MediaKind::File && mediaKind == MediaKind::File) {
                if (!mediaDownloadUrl.empty()) {
                    optimistic->mediaDownloadUrl = mediaDownloadUrl;
                }
                optimistic->localId = 0;
            }
            if (optimistic->mediaKind == MediaKind::Image
                && optimistic->extraMediaIds.empty()
                && mediaKind == MediaKind::Image && !mediaUrl.empty()) {
                optimistic->mediaUrl = mediaUrl;
                optimistic->mediaDownloadUrl = mediaDownloadUrl;
            }
            app.messageBytes += optimistic->storageSize();
        }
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
                 mediaKind,
                 mediaKind != MediaKind::Voice
                         && mediaUrl.empty() && mediaDownloadUrl.empty()
                         && fileName.empty() && forwardResId.empty()
                     ? 0 : ++app.nextMediaId,
                 mediaUrl,
                 mediaDownloadUrl, fileName, fileSize, fileId, fileUuid,
                 fileHash, fileMd5, forwardResId, mediaOnly, mediaAnimated,
                 sequence,
                 std::move(faces), std::move(reply)};
            message.fromUid = fromUid;
            message.messageId = messageId;
            message.random = random;
            message.clientSequence = clientSequence;
            message.voiceDuration = voiceDuration;
            message.uiId = ++app.nextUiMessageId;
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
            if (!history && !outgoing && !viewingThisChat) {
                iterator->unreadCount =
                    std::min(999999, iterator->unreadCount + 1);
                notifyIncomingMessage(app, *iterator, inserted->senderName,
                                      inserted->text);
            }
        }
        if (time >= iterator->lastActivity) {
            iterator->preview = text.empty() ? "[回复消息]" : text;
            iterator->lastActivity = time;
        }
        if (app.selectedChat < 0) {
            app.selectedChat =
                static_cast<int>(std::distance(app.chats.begin(), iterator));
        }
        app.mainDirty = true;
        if (!history) {
            reorderChats(app);
            if (app.selectedChat >= 0) {
                ensureHistoryLoaded(app, static_cast<std::size_t>(app.selectedChat));
            }
        }
    };
    app.api.onSendError = [&app](std::uint64_t uin, int type,
                                 const std::string &text,
                                 const std::string &) {
        const auto chat = findChat(app, uin, type);
        if (chat == app.chats.end()) return;
        const auto pending = std::find_if(
            chat->messages.rbegin(), chat->messages.rend(),
            [&](const ChatItem::Message &message) {
                return message.pending && message.outgoing
                    && message.text == text;
            });
        if (pending != chat->messages.rend()) {
            pending->pending = false;
            pending->failed = true;
        }
        chat->preview = "发送失败：" + text;
        app.mainDirty = true;
    };
    app.api.onImageSent = [&app](std::uint64_t uin, int type,
                                 std::uint64_t localId,
                                 std::uint64_t sequence) {
        const auto chat = findChat(app, uin, type);
        if (chat == app.chats.end()) return;
        const auto message = std::find_if(
            chat->messages.begin(), chat->messages.end(),
            [localId](const ChatItem::Message &entry) {
                return entry.localId == localId;
            });
        if (message == chat->messages.end()) return;
        message->pending = false;
        message->failed = false;
        if (sequence) message->sequence = sequence;
        app.mainDirty = true;
    };
    app.api.onImageSendError = [&app](std::uint64_t uin, int type,
                                      std::uint64_t localId,
                                      const std::string &) {
        const auto chat = findChat(app, uin, type);
        if (chat == app.chats.end()) return;
        const auto message = std::find_if(
            chat->messages.begin(), chat->messages.end(),
            [localId](const ChatItem::Message &entry) {
                return entry.localId == localId;
            });
        if (message == chat->messages.end()) return;
        message->pending = false;
        message->failed = true;
        chat->preview = "图片发送失败";
        app.mainDirty = true;
    };
    app.api.onHistoryDone = [&app](std::uint64_t uin, int type,
                                   qq::HistoryCursor next,
                                   const std::string &error) {
        const auto chat = findChat(app, uin, type);
        if (chat == app.chats.end() || chat->history.state != ChatHistory::State::Loading) return;
        chat->history.finish(next, !error.empty(), chat->historyLimitReached);
        if (app.pendingJump
            && app.selectedChat >= 0
            && static_cast<std::size_t>(app.selectedChat) < app.chats.size()) {
            if (!jumpToReply(app, *app.pendingJump)
                && chat->history.state == ChatHistory::State::Ready) {
                ensureHistoryLoaded(
                    app, static_cast<std::size_t>(app.selectedChat),
                    ChatHistory::Trigger::Older);
            } else if (chat->history.state
                           == ChatHistory::State::Exhausted
                       || chat->history.state
                           == ChatHistory::State::Failed
                       || chat->history.state
                           == ChatHistory::State::Limited) {
                app.pendingJump.reset();
            }
        }
        reorderChats(app);
        app.mainDirty = true;
    };
    app.api.onRecent = [&app](std::uint64_t uin, int type,
                              const std::string &name,
                              const std::string &lastText,
                              std::int64_t time,
                              std::uint64_t lastSequence,
                              int unreadCount, bool muted, bool muteKnown) {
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
        iterator->unreadCount = std::max(
            iterator->unreadCount, std::min(unreadCount, 999999));
        if (muteKnown) iterator->muted = muted;
        if (!lastText.empty()) iterator->preview = lastText;
        if (app.selectedChat < 0) {
            app.selectedChat =
                static_cast<int>(std::distance(app.chats.begin(), iterator));
        }
        reorderChats(app);
        if (app.selectedChat >= 0) {
            ensureHistoryLoaded(
                app, static_cast<std::size_t>(app.selectedChat));
            const auto active = findChat(app, uin, type);
            if (active != app.chats.end()
                && active == app.chats.begin() + app.selectedChat
                && app.windowFocused) {
                active->unreadCount = 0;
            }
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
    app.api.onVoiceUrl = [&app](std::uint64_t id, const std::string &url, const std::string &) {
        if (app.activeVoiceId != id || app.voicePlayer) return;
        const auto retryUrl = std::exchange(app.voiceRetryUrl, {});
        if (url.empty() && retryUrl.empty()) {
            app.unavailableVoiceId = id;
            app.activeVoiceId = 0;
        } else {
            app.unavailableVoiceId = 0;
            app.voiceAudio.request(id, url.empty() ? retryUrl : url);
        }
        app.mainDirty = true;
    };
    app.api.onFileUrl = [&app](std::uint64_t localId, const std::string &url,
                               const std::string &error) {
        auto &state = app.fileStates[localId];
        state.resolving = false;
        if (!url.empty()) {
            state.error.clear();
            app.fileDownloader.request(
                localId, url, state.fileName, state.fileSize);
        } else {
            state.error =
                error.empty() ? "无法获取文件下载地址" : error;
        }
        app.mainDirty = true;
    };
    app.api.onForwardMessage = [&app](
        std::uint64_t localId, std::uint64_t fromUin, bool outgoing,
        const std::string &sender, const std::string &text,
        std::int64_t time, MediaKind kind, const std::string &mediaUrl,
        const std::string &mediaDownloadUrl, std::uint64_t fileSize,
        const std::string &fileName, const std::string &fileId,
        const std::string &fileUuid, const std::string &fileHash,
        const std::string &fileMd5, bool animated,
        const std::string &forwardResId, std::uint32_t voiceDuration,
        std::vector<qq::FaceSpan> faces) {
        const auto found = std::find_if(
            app.forwardViewers.begin(), app.forwardViewers.end(),
            [localId](const auto &viewer) {
                return viewer.open && viewer.id == localId;
            });
        if (found == app.forwardViewers.end()) return;
        const std::uint64_t mediaId =
            kind == MediaKind::Image || kind == MediaKind::Video
                || kind == MediaKind::File || kind == MediaKind::Voice
                || !forwardResId.empty()
            ? ++app.nextMediaId : 0;
        found->items.push_back({
            fromUin, outgoing, sender, text, time, kind, mediaId,
            mediaUrl, mediaDownloadUrl, fileSize, fileName, fileId,
            fileUuid, fileHash, fileMd5, animated, voiceDuration,
            forwardResId,
            std::move(faces)});
        app.mainDirty = true;
    };
    app.api.onForwardDone = [&app](
        std::uint64_t localId, std::size_t, const std::string &error) {
        const auto found = std::find_if(
            app.forwardViewers.begin(), app.forwardViewers.end(),
            [localId](const auto &viewer) {
                return viewer.open && viewer.id == localId;
            });
        if (found == app.forwardViewers.end()) return;
        found->loading = false;
        found->error = error;
        app.mainDirty = true;
        drawForwardWindow(app, *found);
    };
    app.api.onRecall = [&app](
        std::uint64_t uin, int type, std::uint64_t sequence,
        const std::string &error) {
        auto chat = findChat(app, uin, type);
        if (chat == app.chats.end()) return;
        const auto message = std::find_if(
            chat->messages.begin(), chat->messages.end(),
            [sequence](const auto &entry) {
                return entry.outgoing && entry.sequence == sequence;
            });
        if (message == chat->messages.end()) return;
        message->recalling = false;
        if (error.empty()) {
            app.messageBytes -= message->storageSize();
            message->recalled = true;
            message->mediaKind = MediaKind::NoMedia;
            message->mediaUrl.clear();
            message->mediaDownloadUrl.clear();
            message->mediaId = 0;
            message->extraMediaIds.clear();
            message->fileName.clear();
            message->fileId.clear();
            message->fileUuid.clear();
            message->forwardResId.clear();
            message->reply.reset();
            message->faces.clear();
            message->text = "你撤回了一条消息";
            message->mediaOnly = false;
            message->mediaAnimated = false;
            app.messageBytes += message->storageSize();
            chat->preview = "你撤回了一条消息";
        }
        app.mainDirty = true;
    };
    app.api.onGroupStatus = [&app](std::uint64_t group, bool muted,
                                   std::uint64_t members, std::uint64_t owner) {
        const auto chat = findChat(app, group, 82);
        if (chat == app.chats.end()) return;
        const bool wasLocked = groupReadOnly(app);
        const bool newlyMuted = muted && !chat->groupStatus.allMuted;
        chat->groupStatus = {muted, members, owner};
        if (chat - app.chats.begin() != app.selectedChat) return;
        if (muted && owner != app.selfUin) {
            if (newlyMuted) app.groupRolesLoaded.erase(group);
            ensureGroupRoles(app, app.selectedChat);
        }
        if (groupReadOnly(app)) {
            app.avatarMenu.open = false;
            app.mentionOpen = false;
            app.fileDragActive = false;
            if (!app.searching) app.composer.setFocused(false);
        } else if (wasLocked) {
            app.composer.setFocused(true);
        }
        app.mainDirty = true;
    };
    app.api.onGroupRole = [&app](
        std::uint64_t groupUin, std::uint64_t uin,
        const std::string &uid, const std::string &name, int permission) {
        const bool self = uin == app.selfUin && app.selectedChat >= 0
            && app.chats[app.selectedChat].uin == groupUin;
        const bool wasLocked = self && groupReadOnly(app);
        app.groupPermissions[groupUin][uin] = permission;
        if (self && wasLocked != groupReadOnly(app) && !app.searching) {
            app.composer.setFocused(!groupReadOnly(app));
        }
        if (!uid.empty()) app.uidToUin[uid] = uin;
        auto &member = app.groupMembers[groupUin][uin];
        member.uid = uid;
        if (!name.empty()) member.name = name;
        member.permission = permission;
        app.mainDirty = true;
    };
    app.api.onGroupRolesDone = [&app](
        std::uint64_t groupUin, const std::string &error) {
        app.groupRolesLoading.erase(groupUin);
        if (error.empty()) {
            app.groupRolesLoaded.insert(groupUin);
        }
        app.mainDirty = true;
    };
    app.api.onFileProgress = [&app](
        std::uint64_t id, std::uint64_t bytes, std::uint64_t total,
        double speed, int stage, const std::string &error) {
        for (auto &file : app.fileAttachments) {
            if (file.id != id) continue;
            file.bytes = bytes;
            file.total = total;
            file.speed = speed;
            file.stage = stage;
            file.error = error;
        }
        app.mainDirty = true;
    };
    app.api.onFileSent = [&app](
        std::uint64_t id, std::uint64_t chatUin, int chatType,
        const std::string &fileName, std::uint64_t fileSize,
        const std::string &fileId, const std::string &fileUuid,
        const std::string &fileHash, const std::string &fileMd5,
        std::uint64_t sequence) {
        auto chat = findChat(app, chatUin, chatType);
        if (chat == app.chats.end()) {
            auto found = std::find_if(
                app.fileAttachments.begin(), app.fileAttachments.end(),
                [id](const auto &file) { return file.id == id; });
            std::string uid;
            if (found != app.fileAttachments.end()) {
                uid = found->chatUid;
            }
            if (chat == app.chats.end() && chatUin != 0) {
                auto contact = app.contacts.find(chatUin);
                const std::string display = contact == app.contacts.end()
                    ? (chatType == 82 ? "群聊 " : "QQ ")
                        + std::to_string(chatUin)
                    : contact->second.name;
                app.chats.push_back(ChatItem{
                    chatUin, uid, display, chatType, "", {}, 0});
                chat = std::prev(app.chats.end());
            }
        }
        if (chat != app.chats.end()) {
            const auto now = static_cast<std::int64_t>(std::time(nullptr));
            const bool alreadyPresent = std::any_of(
                chat->messages.rbegin(), chat->messages.rend(),
                [&](const auto &message) {
                    return message.outgoing && message.mediaKind == MediaKind::File
                        && message.localId == 0
                        && (sequence && message.sequence
                            ? message.sequence == sequence
                            : message.time >= now - 5 && message.time <= now + 5)
                        && ((!fileId.empty() && message.fileId == fileId)
                            || (!fileUuid.empty() && message.fileUuid == fileUuid));
                });
            if (!alreadyPresent) {
                ChatItem::Message message;
                message.outgoing = true;
                message.fromUin = app.selfUin;
                message.senderName = "我";
                message.text = "[文件] " + fileName;
                message.time = now;
                message.mediaKind = MediaKind::File;
                message.mediaId = id;
                message.fileName = fileName;
                message.fileSize = fileSize;
                message.fileId = fileId;
                message.fileUuid = fileUuid;
                message.fileHash = fileHash;
                message.fileMd5 = fileMd5;
                message.mediaOnly = true;
                message.sequence = sequence;
                message.localId = id;
                message.uiId = ++app.nextUiMessageId;
                const auto size = message.storageSize();
                if (app.messageBytes + size <= kMessageCacheBytes) {
                    const auto position = std::upper_bound(
                        chat->messages.begin(), chat->messages.end(), now,
                        [](auto timestamp, const auto &entry) { return timestamp < entry.time; });
                    chat->history.inserted(chat->messages.size(),
                                           position - chat->messages.begin());
                    chat->messages.insert(position, std::move(message));
                    app.messageBytes += size;
                }
            }
            if (chat->lastActivity <= now) {
                chat->preview = "[文件] " + fileName;
                chat->lastActivity = now;
                reorderChats(app);
            }
        }
        app.fileAttachments.erase(
            std::remove_if(app.fileAttachments.begin(), app.fileAttachments.end(),
                           [id](const auto &file) { return file.id == id; }),
            app.fileAttachments.end());
        app.mainDirty = true;
    };
    app.assetLoader.start();
    app.fileDownloader.start();
    app.voiceAudio.start();
    app.api.start(resume);
    render(app);

    int x11Fd = ConnectionNumber(app.display);
    int eventFd = app.api.eventFd();
    const int assetFd = app.assetLoader.eventFd();
    const int fileFd = app.fileDownloader.eventFd();
    const int voiceFd = app.voiceAudio.eventFd();
    bool relogin = false;
    bool running = true;
    while (running) {
        const int videoFd = app.photoViewer && app.photoViewer->videoPlayer
            ? app.photoViewer->videoPlayer->eventFd() : -1;
        const int voicePlayerFd =
            app.voicePlayer ? app.voicePlayer->eventFd() : -1;
        pollfd fds[] = {
            {x11Fd, POLLIN, 0},
            {eventFd, POLLIN, 0},
            {assetFd, POLLIN, 0},
            {videoFd, POLLIN, 0},
            {fileFd, POLLIN, 0},
            {voiceFd, POLLIN, 0},
            {voicePlayerFd, POLLIN, 0},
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
        const int animationDelay = nextMediaAnimationDelay(app);
        if (animationDelay >= 0) {
            timeout = timeout < 0 ? animationDelay
                                  : std::min(timeout, animationDelay);
        }
        const int ready = ::poll(fds, std::size(fds), timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (videoFd >= 0 && (fds[3].revents & POLLIN)) {
            auto &viewer = *app.photoViewer;
            if (viewer.videoPlayer->readEvents()) {
                if (viewer.videoPlayer->failed()) {
                    viewer.volumeDragging = false;
                    viewer.videoPlayer.reset();
                    XDestroyWindow(app.display, viewer.videoSurface);
                    viewer.videoSurface = None;
                    viewer.state = App::PhotoViewer::State::Failed;
                }
                drawPhotoViewer(app);
            }
        }
        if (ready == 0 && app.composer.scrollDrag()) render(app);
        if (ready == 0 && app.photoViewer
            && app.photoViewer->state == App::PhotoViewer::State::Loading) drawPhotoViewer(app);
        if (ready == 0 && app.page == Page::Main
            && nextMediaAnimationDelay(app) == 0) render(app);
        if (ready == 0 && app.photoViewer
            && app.photoViewer->state == App::PhotoViewer::State::Ready
            && nextMediaAnimationDelay(app) == 0) drawPhotoViewer(app);
        if (app.page == Page::Main && Clock::now() >= app.nextAvatarRetry) app.mainDirty = true;
        if (eventFd >= 0 && (fds[1].revents & POLLIN)) {
            app.api.readEvents();
            for (auto &forward : app.forwardViewers) {
                drawForwardWindow(app, forward);
            }
        }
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
                case ImageKind::AnimatedThumbnail:
                case ImageKind::VideoThumbnail:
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
            if (!results.empty()) {
                for (auto &forward : app.forwardViewers) {
                    drawForwardWindow(app, forward);
                }
            }
        }
        if (fileFd >= 0 && (fds[4].revents & POLLIN)) {
            app.fileDownloader.readEvents();
            if (app.page == Page::Main) render(app);
            for (auto &forward : app.forwardViewers) {
                drawForwardWindow(app, forward);
            }
        }
        if (voiceFd >= 0 && (fds[5].revents & POLLIN)) {
            app.voiceAudio.readEvents();
            if (app.activeVoiceId != 0 && !app.voicePlayer) {
                const auto snapshot =
                    app.voiceAudio.snapshot(app.activeVoiceId);
                if (snapshot
                    && snapshot->state == qq::ui::VoiceAudio::State::Ready) {
                    auto player = std::make_unique<qq::ui::VideoPlayer>();
                    if (player->openAudio(snapshot->path)) {
                        app.voicePlayer = std::move(player);
                    } else {
                        app.activeVoiceId = 0;
                    }
                } else if (snapshot
                           && snapshot->state
                                  == qq::ui::VoiceAudio::State::Failed) {
                    app.activeVoiceId = 0;
                }
            }
            if (app.page == Page::Main) render(app);
            for (auto &forward : app.forwardViewers) {
                drawForwardWindow(app, forward);
            }
        }
        if (voicePlayerFd >= 0 && (fds[6].revents & POLLIN)
            && app.voicePlayer) {
            app.voicePlayer->readEvents();
            if (app.voicePlayer->failed()) stopVoicePlayback(app);
            if (app.page == Page::Main) render(app);
            for (auto &forward : app.forwardViewers) {
                drawForwardWindow(app, forward);
            }
        }
        while (XPending(app.display)) {
            XEvent event;
            XNextEvent(app.display, &event);
            if (app.connection == QqLoginApi::State::SignedOut
                && event.type != Expose && event.type != ConfigureNotify
                && event.type != ClientMessage) {
                if (event.type == ButtonPress && event.xbutton.button == Button1
                    && connectionAction(app).contains(event.xbutton.x, event.xbutton.y)) {
                    relogin = true;
                    running = false;
                    break;
                }
                if (event.type == KeyPress && XLookupKeysym(&event.xkey, 0) == XK_Escape) {
                    running = false;
                    break;
                }
                if (event.type == KeyPress && XLookupKeysym(&event.xkey, 0) == XK_Return
                    && (event.xkey.state & ControlMask)) {
                    relogin = true;
                    running = false;
                    break;
                }
                continue;
            }
            if (app.connection == QqLoginApi::State::Offline && event.xany.window == app.window
                && ((event.type == ButtonPress && event.xbutton.button == Button1
                     && connectionAction(app).contains(event.xbutton.x, event.xbutton.y))
                    || (event.type == KeyPress && XLookupKeysym(&event.xkey, 0) == XK_F5))) {
                app.api.retryConnection();
                continue;
            }
            if (handlePhotoWindowEvent(app, event)) continue;
            if (handleForwardWindowEvent(app, event)) continue;
            if (handleFileDropEvent(app, event)) continue;
            if (app.page == Page::Main && event.xany.window == app.window
                && app.connection == QqLoginApi::State::Succeeded) {
                const bool keyPress = event.type == KeyPress;
                const auto key = keyPress ? XLookupKeysym(&event.xkey, 0) : NoSymbol;
                const bool click = event.type == ButtonPress && event.xbutton.button == Button1;
                if (click && !app.searching && event.xbutton.x >= 0 && event.xbutton.x < kSidebarWidth
                    && event.xbutton.y >= kFilterY && event.xbutton.y < kChatRowStart) {
                    app.filter = event.xbutton.x * 4 / kSidebarWidth;
                    app.chatScroll = 0;
                    render(app);
                    continue;
                }
                const bool searchClick = click && searchBox
                    .contains(event.xbutton.x, event.xbutton.y);
                if ((keyPress && key == XK_k && (event.xkey.state & ControlMask)) || searchClick) {
                    app.searching = !(searchClick && app.searching && event.xbutton.x >= searchBox.x + searchBox.width - 44);
                    if (!app.searching) app.searchQuery.clear();
                    app.chatScroll = 0;
                    app.composer.setFocused(true);
                    render(app);
                    continue;
                }
                if (app.searching && keyPress) {
                    if (XFilterEvent(&event, None)) continue;
                    if (key == XK_Escape || key == XK_Return || key == XK_KP_Enter) {
                        if (key != XK_Escape && !app.chatRows.empty()) {
                            app.filter = 0;
                            selectChat(app, app.chatRows[app.chatScroll]);
                        }
                        app.searching = false;
                        app.searchQuery.clear();
                        app.chatScroll = std::max(0, app.selectedChat);
                    } else if (key == XK_BackSpace && !app.searchQuery.empty()) {
                        auto pos = app.searchQuery.size() - 1;
                        while (pos && (app.searchQuery[pos] & 0xc0) == 0x80) --pos;
                        app.searchQuery.erase(pos);
                        app.chatScroll = 0;
                    } else if (!(event.xkey.state & (ControlMask | Mod1Mask))) {
                        const auto text = app.composer.committedText(event.xkey);
                        if (!text.empty() && static_cast<unsigned char>(text.front()) >= 32
                            && app.searchQuery.size() + text.size() <= 128) app.searchQuery += text;
                        app.chatScroll = 0;
                    }
                    render(app);
                    continue;
                }
                if (app.searching && click && event.xbutton.x >= kSidebarWidth) {
                    app.searching = false;
                    app.searchQuery.clear();
                    render(app);
                    continue;
                }
            }
            if (event.type == KeyPress && event.xkey.window == app.window
                && app.page == Page::Main
                && (event.xkey.state & ControlMask) != 0) {
                const KeySym key = XLookupKeysym(&event.xkey, 0);
                if ((key == XK_c || key == XK_C) && hasTextSelection(app)) {
                    const std::string selected = selectedMessageText(app);
                    if (!selected.empty()) {
                        app.composer.copyTextToClipboard(
                            selected, event.xkey.time);
                    }
                    continue;
                }
                if (key == XK_v || key == XK_V) {
                    if (groupReadOnly(app)) continue;
                    if (auto image = qq::ui::clipboardImage()) {
                        std::vector<qq::ui::PickedImage> images;
                        images.push_back(std::move(*image));
                        stagePickedImages(app, std::move(images));
                        continue;
                    }
                    stagePickedFiles(app, qq::ui::clipboardFiles());
                    continue;
                }
            }
            // XIM also receives protocol events on its own window.
            if (XFilterEvent(&event, None)) continue;
            if (event.type == ConfigureNotify && event.xconfigure.window == app.window) {
                const int width = std::max(1, event.xconfigure.width);
                const int height = std::max(1, event.xconfigure.height);
                if (width != app.windowWidth || height != app.windowHeight) {
                    app.windowWidth = width;
                    app.windowHeight = height;
                    render(app);
                }
            } else if (event.type == Expose && event.xexpose.window == app.window
                       && event.xexpose.count == 0) {
                render(app);
            } else if (event.type == MapNotify && event.xmap.window == app.window) {
                app.windowFocused = true;
                XSetInputFocus(app.display, app.window, RevertToParent,
                               CurrentTime);
            } else if (event.type == ButtonPress && event.xbutton.window == app.window) {
                const auto &mouse = event.xbutton;
                if (mouse.button == Button1 || mouse.button == Button2 || mouse.button == Button3) {
                    XSetInputFocus(app.display, app.window, RevertToParent, mouse.time);
                }
                if (app.page == Page::Login) {
                    const auto refresh = refreshButton(app);
                    if (mouse.button == Button1
                        && refresh.contains(mouse.x, mouse.y)) {
                        app.api.refresh();
                    }
                    continue;
                }
                if (!groupReadOnly(app) && app.pendingReply.active && mouse.button == Button1
                    && replyCancelBox(app).contains(mouse.x, mouse.y)) {
                    app.pendingReply = {};
                    render(app);
                    continue;
                }
                if (handleAvatarMenuClick(app, mouse)) {
                    render(app);
                    continue;
                }
                if (handleMessageMenuClick(app, mouse)) {
                    render(app);
                    continue;
                }
                if (handleReplyClick(app, mouse)) {
                    render(app);
                    continue;
                }
                if (handleMentionClick(app, mouse)) {
                    render(app);
                    continue;
                }
                if (handleForwardClick(app, mouse)
                    || handleFileClick(app, mouse)
                    || handleVoiceClick(app, mouse)
                    || handlePhotoClick(app, mouse)) {
                    render(app);
                    continue;
                }
                if (handleMessageClick(app, mouse)) {
                    render(app);
                    continue;
                }
                if (groupReadOnly(app) && mouse.x >= kSidebarWidth
                    && mouse.button != Button4 && mouse.button != Button5) continue;
                const int hoveredAttachment =
                    attachmentAt(app, mouse.x, mouse.y);
                bool hoveredAttachmentRemovable =
                    hoveredAttachment >= 0
                    && hoveredAttachment
                        < static_cast<int>(app.attachments.size());
                if (hoveredAttachment >= static_cast<int>(app.attachments.size())
                    && hoveredAttachment >= 0) {
                    const int fileIndex = hoveredAttachment
                        - static_cast<int>(app.attachments.size());
                    hoveredAttachmentRemovable =
                        fileIndex
                            < static_cast<int>(app.fileAttachments.size())
                        && (app.fileAttachments[fileIndex].stage == 0
                            || app.fileAttachments[fileIndex].stage >= 5);
                }
                if (mouse.button == Button1 && hoveredAttachmentRemovable
                    && attachmentRemoveBox(app, hoveredAttachment)
                           .contains(mouse.x, mouse.y)) {
                    removeAttachment(app, hoveredAttachment);
                    app.attachmentHover = -1;
                    render(app);
                    continue;
                }
                if (mouse.button == Button1 && hoveredAttachment
                        >= static_cast<int>(app.attachments.size())) {
                    const int fileIndex =
                        hoveredAttachment
                        - static_cast<int>(app.attachments.size());
                    if (fileIndex >= 0
                        && fileIndex
                            < static_cast<int>(app.fileAttachments.size())
                        && !groupReadOnly(app) && app.connection == QqLoginApi::State::Succeeded
                        && app.fileAttachments[fileIndex].stage >= 5) {
                        auto &file = app.fileAttachments[fileIndex];
                        const auto chat = findChat(app, file.chatUin, file.chatType);
                        if (chat != app.chats.end()
                            && (chat->type == 82 || !chat->uid.empty())) {
                            file.stage = 1;
                            file.bytes = 0;
                            file.total = 0;
                            file.speed = 0;
                            file.error.clear();
                            app.api.sendFile(chat->uin, chat->uid, file.file.path,
                                             chat->type, file.id);
                        }
                        render(app);
                        continue;
                    }
                }
                if (mouse.button == Button1
                    && attachButton(app).contains(mouse.x, mouse.y)) {
                    stagePickedFiles(app, qq::ui::chooseFiles());
                    render(app);
                    continue;
                }
                if (!groupReadOnly(app) && app.composer.buttonPress(mouse)) {
                    render(app);
                    continue;
                }
                const auto send = sendButton(app);
                if (mouse.button == Button1 && send.contains(mouse.x, mouse.y)) {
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
                    if (mouse.button == Button4) {
                        app.chatScroll = std::max(0, app.chatScroll - 1);
                    } else if (mouse.button == Button5) {
                        const int rows = visibleChatRows(app);
                        const int maximum = std::max(
                            0, static_cast<int>(app.chatRows.size()) - rows);
                        app.chatScroll = std::min(maximum, app.chatScroll + 1);
                    } else if (mouse.button == Button1) {
                        const int rows = visibleChatRows(app);
                        const int row = (mouse.y - kChatRowStart) / kChatRowHeight;
                        const int index = app.chatScroll + row;
                        if (mouse.y >= kChatRowStart && row < rows
                            && static_cast<std::size_t>(index) < app.chatRows.size()) {
                            selectChat(app, app.chatRows[index]);
                            if (app.searching) {
                                app.filter = 0;
                                app.searching = false;
                                app.searchQuery.clear();
                                app.chatScroll = std::max(0, app.selectedChat - row);
                            }
                        } else {
                            app.composer.setFocused(false);
                        }
                    }
                } else if (mouse.button == Button1) {
                    app.selectedMessageId = 0;
                    app.textAnchor.reset();
                    app.textFocus.reset();
                    app.textSelecting = false;
                    app.messageMenu.open = false;
                    app.composer.setFocused(false);
                }
                render(app);
            } else if (event.type == ButtonRelease && event.xbutton.window == app.window
                       && app.page == Page::Main) {
                if (app.textSelecting && event.xbutton.button == Button1) {
                    app.textSelecting = false;
                }
                if (app.composer.buttonRelease(event.xbutton)) render(app);
            } else if (event.type == MotionNotify && event.xmotion.window == app.window
                       && app.page == Page::Main) {
                if (app.textSelecting
                    && (event.xmotion.state & Button1Mask) != 0) {
                    if (const auto position = textPositionAt(
                            app, event.xmotion.x, event.xmotion.y)) {
                        app.textFocus = position;
                        render(app);
                    }
                    continue;
                }
                const int hover = attachmentAt(
                    app, event.xmotion.x, event.xmotion.y);
                const bool hoverChanged = hover != app.attachmentHover;
                app.attachmentHover = hover;
                if (app.composer.motion(event.xmotion) || hoverChanged) {
                    render(app);
                }
            } else if (event.type == LeaveNotify && event.xcrossing.window == app.window) {
                app.composer.pointerLeft();
                if (app.attachmentHover != -1) {
                    app.attachmentHover = -1;
                    render(app);
                }
            } else if ((event.type == FocusIn || event.type == FocusOut)
                       && event.xfocus.window == app.window && event.xfocus.detail != NotifyInferior
                       && event.xfocus.mode != NotifyGrab && event.xfocus.mode != NotifyUngrab) {
                app.windowFocused = event.type == FocusIn;
                app.composer.setWindowFocused(event.type == FocusIn);
                if (app.windowFocused && app.selectedChat >= 0
                    && static_cast<std::size_t>(app.selectedChat)
                           < app.chats.size()) {
                    app.chats[app.selectedChat].unreadCount = 0;
                }
                if (app.page == Page::Main) render(app);
            } else if (event.type == KeyPress && event.xkey.window == app.window) {
                if (app.page == Page::Login) {
                    if (XLookupKeysym(&event.xkey, 0) == XK_Escape) running = false;
                    continue;
                }
                if (groupReadOnly(app)) continue;
                if (app.mentionOpen) {
                    const KeySym key = XLookupKeysym(&event.xkey, 0);
                    if (key == XK_Escape) {
                        app.mentionOpen = false;
                        app.mentionDismissed = true;
                        render(app);
                        continue;
                    }
                    if (key == XK_Up || key == XK_Down) {
                        if (!app.mentionRows.empty()) {
                            const int count =
                                static_cast<int>(app.mentionRows.size());
                            app.mentionSelected =
                                (app.mentionSelected
                                 + (key == XK_Down ? 1 : count - 1))
                                % count;
                        }
                        render(app);
                        continue;
                    }
                    if ((key == XK_Return || key == XK_KP_Enter
                         || key == XK_Tab)
                        && !(event.xkey.state & ShiftMask)
                        && !app.mentionRows.empty()) {
                        chooseMention(
                            app, app.mentionRows[std::clamp(
                                app.mentionSelected, 0,
                                static_cast<int>(app.mentionRows.size()) - 1)]);
                        render(app);
                        continue;
                    }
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
    app.fileDownloader.shutdown();
    stopVoicePlayback(app);
    app.voiceAudio.shutdown();
    closeAllForwardWindows(app);
    closePhotoViewer(app);
    if (app.qrImage) {
        app.qrImage->data = nullptr;
        XDestroyImage(app.qrImage);
    }
    for (const auto &[side, mask] : app.avatarMasks) {
        (void)side;
        XFreePixmap(app.display, mask);
    }
    if (app.smallFont) XftFontClose(app.display, app.smallFont);
    if (app.titleFont) XftFontClose(app.display, app.titleFont);
    if (app.bodyFont) XftFontClose(app.display, app.bodyFont);
    if (app.emojiTitleFont) XftFontClose(app.display, app.emojiTitleFont);
    if (app.emojiBodyFont) XftFontClose(app.display, app.emojiBodyFont);
    app.notifier.shutdown();
    app.composer.shutdown();
    XftDrawDestroy(app.textDraw);
    if (app.mainBuffer) XFreePixmap(app.display, app.mainBuffer);
    XFreeGC(app.display, app.gc);
    XDestroyWindow(app.display, app.window);
    XCloseDisplay(app.display);
    return relogin ? 2 : 0;
}

int main()
{
    // A fresh app owns all account-scoped queues, drafts and media workers.
    int result = runClient(true);
    while (result == 2) result = runClient(false);
    return result;
}
