#pragma once
#include "controls.h"
#include "login/qqloginapi.h"
#include "media_viewer.h"
#include "protocol/qqwtlogin.h"
#include "stickers.h"
#include "transfers.h"
#include "ui/chat_history.h"
#include "ui/chat_search.h"
#include "ui/desktop_notify.h"
#include "ui/file_downloader.h"
#include "ui/image_loader.h"
#include "ui/voice_audio.h"
#include <QCache>
#include <QCheckBox>
#include <QLabel>
#include <QLineEdit>
#include <QMediaPlayer>
#include <QMovie>
#include <QPointer>
#include <QPropertyAnimation>
#include <QSocketNotifier>
#include <QStackedWidget>
#include <QTimer>
#include <map>

class Client : public QWidget
{
  public:
    explicit Client(QWidget *parent = nullptr);
    ~Client() override;
    void start(bool resume);
    static constexpr int Relogin = 42;

  private:
    friend struct ClientTest;
    using Id = std::uint64_t;
    using Key = std::pair<Id, int>;
    using State = QqLoginApi::State;
    using Loader = qq::ui::ImageLoader;
    using History = qq::ui::ChatHistory;
    struct Message {
        Id uiId = 0, sender = 0, seq = 0, serverId = 0, random = 0, clientSeq = 0, size = 0;
        qq::ImageReceipt imageReceipt;
        bool imageEcho = false;
        bool animated = false;
        QSize imageSize;
        unsigned voiceSeconds = 0;
        qq::VoiceMessageKey voiceKey() const
        {
            return {sender, time, seq, serverId, random, clientSeq};
        }
        qint64 time = 0;
        std::string text, senderUid, url, download, fileId, uuid, hash, md5, forward;
        QString name, file, status;
        bool outgoing = false, recalled = false, pending = false, failed = false;
        qq::MediaKind kind = qq::MediaKind::NoMedia;
        std::optional<qq::ReplyQuote> reply;
        std::vector<qq::FaceSpan> faces;
        bool viewable() const
        {
            return !recalled && forward.empty() &&
                   (kind == qq::MediaKind::Image || kind == qq::MediaKind::Sticker ||
                    kind == qq::MediaKind::Video);
        }
        std::size_t bytes() const;
    };
    struct Chat {
        Key key;
        QString name, preview, draft, attachment;
        QHash<QString, int> faceTokens;
        std::string uid;
        Id sequence = 0;
        qint64 time = 0;
        int unread = 0, pin = -1;
        struct Member {
            QString name, title;
            int role = 0;
        };
        QHash<quint64, Member> members;
        int roleOf(Id member) const
        {
            if (group.owner && group.owner == member) return 1;
            const auto role = members.value(member).role;
            return group.owner && role == 1 ? 0 : role;
        }
        bool temporary = false;
        bool nicknamePending = false;
        qint64 nicknameRetryAt = 0;
        bool muted = false, asFile = false;
        qq::wtlogin::GroupStatus group;
        History history;
        std::vector<Message> messages;
        std::optional<qq::ReplyQuote> reply;
        std::vector<qq::MentionTarget> mentions;
        QImage image;
        bool isGroup() const
        {
            return key.second == 82;
        }
    };
    QqLoginApi api;
    Loader loader;
    qq::ui::DesktopNotifier notifications;
    qq::ui::FileDownloader downloads;
    qq::ui::VoiceAudio voice;
    QMediaPlayer *audio = nullptr;
    QPointer<MediaViewer> gallery;
    Key galleryKey{};
    Id self = 0, serial = 0, activeVoice = 0, previewId = 0;
    std::size_t stored = 0;
    State state = State::Starting;
    std::map<Key, Chat> chats;
    std::map<Key, std::pair<std::string, QString>> contacts;
    std::map<std::string, Id> byUid;
    std::vector<Chat *> visible;
    Chat *current = nullptr;
    QCache<QString, QPixmap> images{12 * 1024};
    QHash<quint64, std::string> media;
    QSet<quint64> animatedIds;
    QHash<quint64, std::string> videoSources;
    QCache<QString, QMovie> movies{16 * 1024};
    QHash<QString, int> mediaRows;
    void storeImage(Id id, const QByteArray &data);
    void syncMovies();
    QHash<quint64, QPointer<QPlainTextEdit>> forwards;
    qq::ui::ChatSearch find;
    int folder = 0;
    bool logged = false, rebuilding = false, toBottom = false;
    QTimer refresh;
    QStackedWidget *pages, *header;
    QWidget *login, *mainPage, *signedOut, *panel, *composer, *drawer, *shade, *notice;
    QLabel *qr, *stateText, *title, *subtitle, *avatar, *reason, *account, *counter, *lock, *hint,
        *noticeText, *empty, *draftInfo;
    QLineEdit *search, *query;
    QPushButton *retry, *older;
    Action *send, *jump;
    Editor *editor;
    QWidget *sidebar;
    Stickers *picker = nullptr;
    Action *smile;
    QTimer hoverOpen, hoverClose;
    void setPicker(bool show, bool dock);
    QListWidget *list;
    Transcript *messages;
    Rows *messageRows;
    bool recoveringVoice = false;
    void updatePlayback();
    void recoverVoice(const Message &m);
    QSet<quint64> downloading;
    QHash<quint64, quint64> resolving;
    QHash<quint64, Transfer> tasks;
    std::map<Id, Key> taskChats;
    QHash<quint64, int> fileRows;
    Action *transferIcon;
    QPushButton *transferButton;
    TransferWindow *transferWindow;
    Transfer fileInfo(const Message &) const;
    void showTransfers();
    void showChatFiles();
    QPointer<TransferWindow> chatFiles;
    Key filesKey{};
    QCheckBox *asFile;
    bool skipMessageRelease = false;
    Id pressedQuote = 0;
    QWidget *replyRow;
    ReplyButton *replyButton;
    QMultiHash<quint64, int> byServer, bySequence;
    std::optional<qq::ReplyQuote> pendingReplyJump;
    int jumpPages = 0;
    void beginReply(const Message &m);
    void indexReplies();
    int replyTarget(const qq::ReplyQuote &) const;
    ReplyPreview describeReply(const qq::ReplyQuote &) const;
    void jumpToReply(const qq::ReplyQuote &);
    void continueReplyJump();
    void fileAction(Id id);
    void publishTransfer(Id id);
    void queueDownload(Id id, const std::string &url);
    void readDownloads();
    void openMedia(const Message &message);
    void navigateMedia(int step, bool refreshOnly = false);
    void playVoice();
    void stopAudio();
    Message *messageAt(QListWidgetItem *item);
    QPropertyAnimation *slide;
    std::vector<QPushButton *> tabs;
    void buildUi();
    void bind();
    void bindMedia();
    void watch(int fd, std::function<void()> fn);
    void updateState(State, QString);
    void toggleMenu(bool);
    void setFolder(int);
    void select(Chat *);
    Chat &chat(Key);
    void resolveName(Chat &c, const QString &candidate = {}, bool prioritize = false);
    void load(History::Trigger trigger = History::Trigger::Automatic);
    void schedule(bool bottom = false);
    void redraw();
    void redrawList();
    void redrawMessages();
    void updateComposer();
    void locate(int step);
    void insert(Chat &, Message);
    void queueImage(Chat &chat, Message &message, const QByteArray &bytes, QSize size,
                    const std::vector<qq::MentionTarget> &mentions);
    void submit();
    void stage(const QMimeData *);
    Id clipboardRequest = 0;
    void copyMessageImage(const Message &m);
    void finishImageCopy(Id id, const QByteArray &bytes);
    void messageMenu(QPoint);
    void activate(const Message &);
    void report(QString);
    bool locked() const;
    bool writable() const;
    QPixmap picture(const QString &key);
    void resizeEvent(QResizeEvent *) override;
    bool eventFilter(QObject *, QEvent *) override;
};
