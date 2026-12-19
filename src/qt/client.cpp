#include "client.h"
#include "protocol/qqavatar.h"
#include <QAudioOutput>
#include <QtWidgets>

namespace
{
using Loader = qq::ui::ImageLoader;
using Kind = Loader::Kind;
QString str(const std::string &s)
{
    return QString::fromStdString(s);
}
QString avatarKey(std::uint64_t id, bool group)
{
    return (group ? "g" : "u") + QString::number(id);
}
QLabel *label(QString text = {}, QString name = {})
{
    auto l = new QLabel(text);
    l->setObjectName(name);
    l->setTextFormat(Qt::PlainText);
    l->setAlignment(Qt::AlignCenter);
    l->setMinimumWidth(0);
    return l;
}
QPushButton *button(QString title)
{
    auto b = new QPushButton(title);
    b->setCursor(Qt::PointingHandCursor);
    return b;
}
QBoxLayout *box(QWidget *parent, bool horizontal = false, int margin = 0, int gap = 0)
{
    auto l = new QBoxLayout(horizontal ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom, parent);
    l->setContentsMargins(margin, margin, margin, margin);
    l->setSpacing(gap);
    return l;
}
QWidget *row(QBoxLayout *parent, int height = 0, int margin = 0)
{
    auto w = new QWidget;
    parent->addWidget(w);
    if (height)
        w->setFixedHeight(height);
    box(w, true, margin);
    return w;
}
QString stamp(qint64 time)
{
    if (!time)
        return {};
    auto d = QDateTime::fromSecsSinceEpoch(time);
    return d.toString(d.date() == QDate::currentDate() ? "HH:mm" : "MM/dd");
}
} // namespace

Client::Client(QWidget *parent)
    : QWidget(parent), loader([](Loader::Key k, const std::string &url) {
          switch (k.kind) {
          case Kind::GroupAvatar:
              return qq::avatar::fetchGroupPng(k.id);
          case Kind::UserAvatar:
              return qq::avatar::fetchPng(k.id);
          case Kind::Video:
              // Authenticated URLs require the protocol transport to strip the private cookie.
              return qq::avatar::fetchMediaBytes(url, 32 * 1024 * 1024);
          case Kind::Clipboard:
          case Kind::AnimatedThumbnail:
              return qq::avatar::fetchMediaPng(url, true);
          case Kind::VideoThumbnail:
              return qq::avatar::fetchVideoThumbnailPng(url);
          default:
              return qq::avatar::fetchMediaPng(url, k.kind == Kind::Preview);
          }
      })
{
    connect(QApplication::clipboard(), &QClipboard::dataChanged, this,
            [this] { clipboardRequest = 0; });
    buildUi();
    bind();
    bindMedia();
    refresh.setSingleShot(true);
    connect(&refresh, &QTimer::timeout, this, &Client::redraw);
}
Client::~Client()
{
    for (auto n : findChildren<QSocketNotifier *>(QString(), Qt::FindDirectChildrenOnly))
        n->setEnabled(false);
    api.shutdown();
    loader.shutdown();
    downloads.shutdown();
    stopAudio();
    voice.shutdown();
}
void Client::watch(int fd, std::function<void()> fn)
{
    if (fd < 0)
        return;
    auto n = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(n, &QSocketNotifier::activated, this, [fn = std::move(fn)] { fn(); });
}
void Client::start(bool resume)
{
    if (loader.start())
        watch(loader.eventFd(), [this] {
            for (auto &result : loader.takeResults()) {
                const auto [kind, id] = result.key;
                if (kind == Kind::Video) {
                    if (!gallery || id != previewId || !logged)
                        continue;
                    if (result.bytes.empty())
                        gallery->loading("视频下载失败或超过 32 MiB 预览限制");
                    else
                        gallery->video(
                            {}, QByteArray(reinterpret_cast<const char *>(result.bytes.data()),
                                           result.bytes.size()));
                    continue;
                }
                const auto bytes = QByteArray::fromRawData(
                    reinterpret_cast<const char *>(result.bytes.data()), result.bytes.size());
                if (kind == Kind::Clipboard) {
                    finishImageCopy(id, bytes);
                    continue;
                }
                if (kind == Kind::Preview) {
                    if (gallery && id == previewId && logged) {
                        auto pix = QPixmap::fromImage(QImage::fromData(bytes));
                        if (pix.isNull()) {
                            if (auto fallback = images.object("m" + QString::number(id)))
                                pix = *fallback;
                        }
                        gallery->image(pix, bytes);
                    }
                } else if (kind == Kind::Thumbnail && bytes.isEmpty() &&
                           videoSources.contains(id)) {
                    loader.request({Kind::VideoThumbnail, id}, videoSources.value(id));
                } else if (kind == Kind::UserAvatar || kind == Kind::GroupAvatar) {
                    auto pix = QPixmap::fromImage(QImage::fromData(bytes));
                    if (!pix.isNull())
                        pix = pix.scaled(100, 100, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                    images.insert(avatarKey(id, kind == Kind::GroupAvatar), new QPixmap(pix),
                                  qMax(1, pix.width() * pix.height() / 256));
                } else if (logged)
                    storeImage(id, bytes);
            }
            list->viewport()->update();
            messages->viewport()->update();
            updateComposer();
        });
    if (downloads.start())
        watch(downloads.eventFd(), [this] { readDownloads(); });
    if (voice.start())
        watch(voice.eventFd(), [this] {
            voice.readEvents();
            playVoice();
        });
    if (api.start(resume))
        watch(api.eventFd(), [this] { api.readEvents(); });
}
void Client::storeImage(Id id, const QByteArray &data)
{
    const auto key = "m" + QString::number(id);
    auto pix = QPixmap::fromImage(QImage::fromData(data));
    if (!pix.isNull()) {
        if (auto movie = makeMovie(data)) {
            const int cost = qMax(1, int(data.size() / 1024) + pix.width() * pix.height() / 256);
            if (movies.insert(key, movie, cost)) {
                if (pix.width() > 720 || pix.height() > 720)
                    movie->setScaledSize(pix.size().scaled(720, 720, Qt::KeepAspectRatio));
                connect(movie, &QMovie::frameChanged, this, [this, key](int) {
                    const int row = mediaRows.value(key, -1);
                    if (row >= 0 && row < messages->count())
                        messages->viewport()->update(messages->visualItemRect(messages->item(row)));
                });
            }
        }
        if (pix.width() > 720 || pix.height() > 720)
            pix = pix.scaled(720, 720, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    images.insert(key, new QPixmap(pix), qMax(1, pix.width() * pix.height() / 256));
    if (current && media.contains(id)) {
        for (auto &m : current->messages)
            if (m.uiId == id) {
                if (m.imageSize != pix.size()) {
                    m.imageSize = pix.size();
                    schedule();
                }
                break;
            }
        syncMovies();
    }
}

void Client::syncMovies()
{
    for (const auto &key : movies.keys()) {
        auto movie = movies.object(key);
        const int row = mediaRows.value(key, -1);
        const bool visibleNow =
            logged && messages->isVisible() && !isMinimized() && row >= 0 &&
            row < messages->count() &&
            messages->viewport()->rect().intersects(messages->visualItemRect(messages->item(row)));
        if (!visibleNow && movie->state() == QMovie::Running)
            movie->setPaused(true);
        if (visibleNow && movie->state() == QMovie::Paused)
            movie->setPaused(false);
        if (visibleNow && movie->state() == QMovie::NotRunning)
            movie->start();
    }
}

QPixmap Client::picture(const QString &key)
{
    if (key.isEmpty())
        return {};
    if (auto movie = movies.object(key); movie && !movie->currentPixmap().isNull())
        return movie->currentPixmap();
    if (auto p = images.object(key))
        return *p;
    const auto id = key.mid(1).toULongLong();
    if (key.startsWith('m')) {
        if (videoSources.contains(id) && media.value(id) == videoSources.value(id))
            loader.request({Kind::VideoThumbnail, id}, videoSources.value(id));
        else if (media.contains(id) && media.value(id) != "local")
            loader.request(
                {animatedIds.contains(id) ? Kind::AnimatedThumbnail : Kind::Thumbnail, id},
                media.value(id));
    } else
        loader.request({key.startsWith('g') ? Kind::GroupAvatar : Kind::UserAvatar, id});
    return {};
}
void Client::buildUi()
{
    setWindowTitle("QQ");
    resize(450, 600);
    setMinimumSize(390, 540);
    setStyleSheet(R"(
        QWidget {background:#17212b;color:#edf4fa;font:15px 'Noto Sans CJK SC';}
        QLabel {background:transparent; border:none;}
        QLabel#heading {font-size:21px;font-weight:700;}
        QLabel#title {font-weight:700;font-size:16px;}
        QLabel#muted {color:#9bafc2;font-size:13px;}
        QLabel#qr {background:#fff;color:#245577;border-radius:14px;}
        QPushButton {border:none;color:#a7bbcd;min-height:36px;padding:0 8px;}
        QPushButton:hover, QPushButton:focus {background:#213140;color:white;}
        QPushButton:checked {color:#64baff;border-bottom:3px solid #55aeee;}
        QPushButton#primary {background:#329bdf;color:white;border-radius:9px;min-height:44px;font-weight:bold;}
        QPushButton#primary:hover {background:#43aaef;}
        QLineEdit {background:#242f3d;border:1px solid transparent;border-radius:18px;padding:0 14px;height:36px;selection-background-color:#2b5278;}
        QLineEdit:focus {border-color:#539cd2;}
        QListWidget,QPlainTextEdit {border:none;outline:none;selection-background-color:#375a78;}
        QListWidget#messages,QWidget#canvas,QWidget#messages QWidget {background:#0e1621;}
        QPlainTextEdit#editor {padding:6px 2px;}
        QScrollBar:vertical {width:5px;background:transparent;}
        QScrollBar::handle:vertical {background:#47627a;min-height:32px;border-radius:2px;}
        QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical {height:0;}
        QSplitter::handle {background:#101923;}
        QMenu {background:#233342;border:1px solid #394d61;padding:5px;}
        QMenu::item {padding:8px 22px;} QMenu::item:selected {background:#345574;}
        QWidget#shade {background:rgba(0,0,0,110);}
        QWidget#drawer QPushButton {text-align:left;padding:6px 24px;}
        QLabel#account {background:#2b5278;font-size:17px;font-weight:bold;padding:20px;}
        QLabel#hint {color:#b0cce2;background:#233847;padding:6px;}
    )");
    pages = new QStackedWidget;
    box(this)->addWidget(pages);
    login = new QWidget;
    pages->addWidget(login);
    auto sign = box(login, false, 28, 14);
    sign->addStretch();
    sign->addWidget(label("登录 QQ", "heading"));
    sign->addWidget(label("打开手机 QQ，使用扫一扫", "muted"));
    qr = label("正在获取二维码…", "qr");
    qr->setFixedSize(300, 300);
    sign->addWidget(qr, 0, Qt::AlignCenter);
    stateText = label({}, "muted");
    stateText->setWordWrap(true);
    sign->addWidget(stateText);
    auto renew = button("刷新二维码");
    renew->setObjectName("primary");
    renew->setFixedWidth(220);
    sign->addWidget(renew, 0, Qt::AlignCenter);
    sign->addStretch();
    connect(renew, &QPushButton::clicked, this, [this] { api.refresh(); });
    signedOut = new QWidget;
    pages->addWidget(signedOut);
    auto offline = box(signedOut, false, 24, 18);
    offline->addStretch();
    offline->addWidget(label("已下线", "heading"));
    reason = label();
    reason->setWordWrap(true);
    offline->addWidget(reason);
    offline->addWidget(label("重新登录将清空本次未发送的草稿", "muted"));
    auto again = button("重新扫码登录");
    again->setObjectName("primary");
    again->setFixedWidth(230);
    offline->addWidget(again, 0, Qt::AlignCenter);
    offline->addStretch();
    connect(again, &QPushButton::clicked, this, [] { QApplication::exit(Relogin); });
    mainPage = new QWidget;
    pages->addWidget(mainPage);
    auto splitter = new QSplitter;
    splitter->setChildrenCollapsible(false);
    splitter->setHandleWidth(1);
    box(mainPage, true)->addWidget(splitter);
    auto side = new QWidget;
    sidebar = side;
    side->setMinimumWidth(266);
    side->setMaximumWidth(500);
    splitter->addWidget(side);
    auto left = box(side);
    auto toolbar = row(left, 56, 6);
    auto menu = new Action(Action::Menu, "主菜单 (Ctrl+M)");
    toolbar->layout()->addWidget(menu);
    search = new QLineEdit;
    search->setClearButtonEnabled(true);
    search->setPlaceholderText("搜索会话    Ctrl+K");
    toolbar->layout()->addWidget(search);
    transferIcon = new Action(Action::Download, "文件传输 (Ctrl+J)");

    toolbar->layout()->addWidget(transferIcon);
    transferWindow = new TransferWindow(this);
    transferWindow->activate = [this](quint64 id) { fileAction(id); };
    connect(transferIcon, &QPushButton::clicked, this, &Client::showTransfers);
    auto bar = row(left, 41);
    for (auto name : {"全部", "未读", "群聊", "私聊"}) {
        auto tab = button(name);
        tab->setCheckable(true);
        bar->layout()->addWidget(tab);
        connect(tab, &QPushButton::clicked, this, [this, n = int(tabs.size())] { setFolder(n); });
        tabs.push_back(tab);
    }
    tabs.front()->setChecked(true);
    list = new QListWidget;
    list->setUniformItemSizes(true);
    left->addWidget(list, 1);
    new Rows(list, false, [this](auto &id) { return picture(id); });
    connect(list, &QListWidget::currentRowChanged, this, [this](int n) {
        if (!rebuilding && n >= 0 && n < int(visible.size()))
            select(visible[n]);
    });
    connect(search, &QLineEdit::textChanged, this, [this] { redrawList(); });
    connect(search, &QLineEdit::returnPressed, this, [this] {
        if (!visible.empty())
            select(visible[0]);
    });
    panel = new QWidget;
    panel->setMinimumWidth(440);
    splitter->addWidget(panel);
    splitter->setSizes({336, 744});
    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);
    auto right = box(panel);
    notice = row(right, 44);
    noticeText = label({}, "hint");
    notice->layout()->addWidget(noticeText);
    retry = button("重试  F5");
    notice->layout()->addWidget(retry);
    notice->hide();
    connect(retry, &QPushButton::clicked, this, [this] { api.retryConnection(); });
    header = new QStackedWidget;
    header->setFixedHeight(56);
    right->addWidget(header);
    auto normal = new QWidget;
    header->addWidget(normal);
    auto h = box(normal, true, 6, 2);
    avatar = label();
    avatar->setFixedSize(40, 40);
    h->addWidget(avatar);
    h->addSpacing(8);
    auto titles = new QVBoxLayout;
    titles->setSpacing(0);
    h->addLayout(titles, 1);
    title = label("会话", "title");
    subtitle = label({}, "muted");
    for (auto l : {title, subtitle}) {
        l->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
        l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        titles->addWidget(l);
    }
    auto findButton = new Action(Action::Search, "搜索已加载的消息 (Ctrl+F)");
    h->addWidget(findButton);
    auto mediaButton = new Action(Action::Gallery, "查看最近的图片和视频");
    h->addWidget(mediaButton);
    connect(mediaButton, &QPushButton::clicked, this, [this] {
        if (!current)
            return;
        for (auto it = current->messages.rbegin(); it != current->messages.rend(); ++it) {
            if (it->viewable()) {
                openMedia(*it);
                return;
            }
        }
        report("当前会话尚未加载图片或视频");
    });
    auto more = new Action(Action::More, "会话操作");
    h->addWidget(more);
    connect(more, &QPushButton::clicked, this, [this, more, findButton] {
        if (!current)
            return;
        QMenu menu(this);
        auto copy = menu.addAction(current->isGroup() ? "复制群号" : "复制 QQ 号");
        auto searchAction = menu.addAction("搜索聊天记录");
        auto files = menu.addAction("会话文件");
        auto latest = menu.addAction("回到最新消息");
        auto result = menu.exec(
            more->mapToGlobal(QPoint(more->width() - menu.sizeHint().width(), more->height())));
        if (!logged || !result)
            return;
        if (result == copy)
            QApplication::clipboard()->setText(QString::number(current->key.first));
        if (result == searchAction)
            findButton->click();
        if (result == files)
            showChatFiles();
        if (result == latest)
            messages->scrollToBottom();
    });
    auto finder = new QWidget;
    header->addWidget(finder);
    auto f = box(finder, true, 6, 3);
    query = new QLineEdit;
    query->setPlaceholderText("搜索已加载的消息");
    query->setClearButtonEnabled(true);
    f->addWidget(query, 1);
    counter = label({}, "muted");
    f->addWidget(counter);
    auto prev = new Action(Action::Back, "较早的消息");
    auto next = new Action(Action::Next, "较新的消息");
    auto close = new Action(Action::Close, "关闭搜索");
    for (auto b : {prev, next, close})
        f->addWidget(b);
    connect(findButton, &QPushButton::clicked, this, [this] {
        if (current) {
            header->setCurrentIndex(1);
            query->setFocus();
        }
    });
    connect(query, &QLineEdit::textChanged, this, [this] { locate(0); });
    connect(query, &QLineEdit::returnPressed, this,
            [this] { locate(QApplication::keyboardModifiers() & Qt::ShiftModifier ? -1 : 1); });
    connect(prev, &QPushButton::clicked, this, [this] { locate(1); });
    connect(next, &QPushButton::clicked, this, [this] { locate(-1); });
    connect(close, &QPushButton::clicked, this, [this] {
        query->clear();
        header->setCurrentIndex(0);
        editor->setFocus();
    });
    older = button("加载更早的消息");
    right->addWidget(older);
    older->hide();
    connect(older, &QPushButton::clicked, this, [this] { load(History::Trigger::Older); });
    empty = label("正在同步会话…", "muted");
    right->addWidget(empty, 1);
    messages = new Transcript;
    messages->setObjectName("messages");
    messages->setSelectionMode(QAbstractItemView::NoSelection);
    messageRows = new Rows(messages, true, [this](auto &id) { return picture(id); });
    right->addWidget(messages, 3);
    messages->hide();
    messages->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(messages, &QWidget::customContextMenuRequested, this, &Client::messageMenu);
    messages->viewport()->setMouseTracking(true);
    jump = new Action(Action::Down, "回到最新消息");
    jump->setParent(messages->viewport());
    jump->hide();
    jump->setStyleSheet("background:#2b4057;border-radius:22px;");

    connect(jump, &QPushButton::clicked, messages, &QListWidget::scrollToBottom);
    connect(messages->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int v) {
        if (!rebuilding)
            syncMovies();
        auto scroll = messages->verticalScrollBar();
        jump->setVisible(scroll->maximum() - v > 60);
        if (!rebuilding && v == 0 && scroll->maximum() > 0)
            load(History::Trigger::Older);
    });
    lock = label("本群已开启全员禁言", "muted");
    lock->setFixedHeight(56);
    right->addWidget(lock);
    lock->hide();
    hint = label({}, "hint");
    hint->setWordWrap(true);
    right->addWidget(hint);
    hint->hide();
    composer = new QWidget;
    right->addWidget(composer);
    auto bottom = box(composer);
    replyRow = row(bottom, 52);
    replyButton = new ReplyButton;
    replyButton->setFixedHeight(52);
    replyButton->setCursor(Qt::PointingHandCursor);
    replyButton->setToolTip("跳转到原消息");
    replyRow->layout()->addWidget(replyButton);
    auto dismissReply = new Action(Action::Close, "取消回复 (Esc)");
    replyRow->layout()->addWidget(dismissReply);
    replyRow->hide();
    connect(replyButton, &QPushButton::clicked, this, [this] {
        if (current && current->reply)
            jumpToReply(*current->reply);
    });
    connect(dismissReply, &QPushButton::clicked, this, [this] {
        if (current)
            current->reply.reset();
        updateComposer();
        editor->setFocus();
    });
    draftInfo = label({}, "hint");
    auto draftRow = row(bottom);
    draftRow->layout()->addWidget(draftInfo);
    asFile = new QCheckBox("以文件发送");
    asFile->setToolTip("保留原始文件，不转换成图片消息");
    draftRow->layout()->addWidget(asFile);
    asFile->hide();
    connect(asFile, &QCheckBox::toggled, this, [this](bool checked) {
        if (current)
            current->asFile = checked;
    });
    draftInfo->hide();
    auto input = row(bottom, 0, 1);
    auto attach = new Action(Action::Attach, "添加文件或图片");
    input->layout()->addWidget(attach);
    editor = new Editor;
    input->layout()->addWidget(editor);
    editor->submit = [this] { submit(); };
    editor->attach = [this](auto data) { stage(data); };
    smile = new Action(Action::Smile, "悬停预览，点击展开表情");
    input->layout()->addWidget(smile);
    picker = new Stickers(mainPage);
    picker->dismiss = [this] { setPicker(false, false); };
    picker->requestFavorites = [this] {
        if (logged)
            api.loadFavoriteFaces();
    };
    api.onFavoriteFaces = [this](const std::vector<std::string> &urls, const std::string &error) {
        if (!logged)
            return;
        QStringList list;
        for (const auto &url : urls)
            list.append(str(url));
        picker->setFavorites(list, str(error));
    };
    picker->prepareFavorite = [this]() -> Stickers::SendFavorite {
        if (!writable()) {
            report("当前会话暂时无法发送表情");
            return {};
        }
        const auto target = current->key;
        const auto reply = current->reply;
        return [this, target, reply](const QByteArray &data) {
            // Never re-target a delayed download or pick up a newer reply/draft.
            if (!writable() || current->key != target || current->reply != reply)
                return false;
            QImage image = QImage::fromData(data);
            if (image.isNull() || image.sizeInBytes() > 12 * 1024 * 1024) {
                report("收藏表情过大或无法读取");
                return false;
            }
            Message m;
            m.uiId = ++serial;
            m.time = QDateTime::currentSecsSinceEpoch();
            m.outgoing = true;
            m.sender = self;
            m.pending = true;
            m.reply = reply;
            if (stored + m.bytes() + 128 > 32 * 1024 * 1024) {
                report("消息缓存已满，请重新登录");
                return false;
            }
            queueImage(*current, m, data, image.size(), {});
            insert(*current, std::move(m));
            current->reply.reset();
            updateComposer();
            editor->setFocus();
            schedule(true);
            if (!picker->docked)
                setPicker(false, false);
            return true;
        };
    };
    picker->choose = [this](QString value, int face) {
        if (!logged || !current || locked())
            return false;
        if (face >= 0) {
            auto token = "[" + Stickers::faceName(face) + "]";
            current->faceTokens[token] = face;
            editor->insertPlainText(token);
        } else
            editor->insertPlainText(value);
        editor->setFocus();
        if (!picker->docked)
            setPicker(false, false);
        return true;
    };
    hoverOpen.setSingleShot(true);
    hoverClose.setSingleShot(true);
    connect(&hoverOpen, &QTimer::timeout, this, [this] {
        if (!picker->docked && smile->isVisible())
            setPicker(true, false);
    });
    connect(&hoverClose, &QTimer::timeout, this, [this] {
        if (!picker->docked && !picker->underMouse() && !smile->underMouse() &&
            !QApplication::activeModalWidget())
            picker->hide();
    });
    smile->installEventFilter(this);
    picker->installEventFilter(this);
    connect(smile, &QPushButton::clicked, this,
            [this] { setPicker(!picker->docked, !picker->docked); });
    send = new Action(Action::Send, "发送 (Enter)");
    input->layout()->addWidget(send);
    connect(send, &QPushButton::clicked, this, &Client::submit);
    connect(editor, &QPlainTextEdit::textChanged, this, [this] {
        send->setEnabled(writable() &&
                         (!editor->toPlainText().trimmed().isEmpty() ||
                          !current->attachment.isEmpty() || !current->image.isNull()));
    });
    connect(attach, &QPushButton::clicked, this, [this] {
        auto target = current;
        auto path = QFileDialog::getOpenFileName(this, "添加图片或文件", {}, {}, nullptr,
                                                 QFileDialog::DontUseNativeDialog);
        if (logged && current == target && !path.isEmpty()) {
            QMimeData data;
            data.setUrls({QUrl::fromLocalFile(path)});
            stage(&data);
        }
    });
    composer->hide();
    shade = new QWidget(mainPage);
    shade->setObjectName("shade");
    shade->hide();
    drawer = new QWidget(mainPage);
    drawer->setObjectName("drawer");
    drawer->hide();
    auto d = box(drawer);
    account = label({}, "account");
    account->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    account->setFixedHeight(134);
    d->addWidget(account);
    for (int n = 0; n < 4; n++) {
        auto b = button(tabs[n]->text());
        d->addWidget(b);
        connect(b, &QPushButton::clicked, this, [this, n] {
            setFolder(n);
            toggleMenu(false);
        });
    }
    auto searchItem = button("搜索会话                  Ctrl+K");
    d->addWidget(searchItem);
    transferButton = button("文件传输                  Ctrl+J");
    d->addWidget(transferButton);
    connect(transferButton, &QPushButton::clicked, this, &Client::showTransfers);
    d->addStretch();
    connect(searchItem, &QPushButton::clicked, this, [this] {
        toggleMenu(false);
        search->setFocus();
    });
    slide = new QPropertyAnimation(drawer, "pos", this);
    slide->setEasingCurve(QEasingCurve::OutCubic);
    slide->setDuration(210);
    connect(slide, &QPropertyAnimation::finished, this, [this] {
        if (drawer->x() < 0) {
            shade->hide();
            drawer->hide();
        }
    });
    connect(menu, &QPushButton::clicked, this, [this] { toggleMenu(!drawer->isVisible()); });
    auto shortcut = [this](QString key, auto action) {
        connect(new QShortcut(QKeySequence(key), this), &QShortcut::activated, this, action);
    };
    shortcut("Ctrl+J", [this] { showTransfers(); });
    shortcut("Ctrl+K", [this] {
        toggleMenu(false);
        search->setFocus();
        search->selectAll();
    });
    shortcut("Ctrl+M", [menu] { menu->click(); });
    shortcut("Ctrl+F", [findButton] { findButton->click(); });
    shortcut("F5", [this] {
        if (state == State::Offline)
            api.retryConnection();
    });
    shortcut("Esc", [this, close] {
        if (!logged) {
            this->close();
            return;
        }
        if (picker->isVisible())
            setPicker(false, false);
        else if (drawer->isVisible())
            toggleMenu(false);
        else if (header->currentIndex())
            close->click();
        else if (current && current->reply) {
            current->reply.reset();
            updateComposer();
        } else
            search->clear();
    });
    for (auto control : QList<QWidget *>{query, shade, draftInfo, messages->viewport()})
        control->installEventFilter(this);
    shortcut("Ctrl+Return", [this] {
        if (state == State::SignedOut)
            QApplication::exit(Relogin);
    });
}

void Client::setPicker(bool show, bool dock)
{
    hoverOpen.stop();
    hoverClose.stop();
    if (show && (!logged || !current || locked()))
        return;
    auto *layout = static_cast<QBoxLayout *>(mainPage->layout());
    if (picker->docked && !dock) {
        layout->removeWidget(picker);
        picker->setMaximumHeight(QWIDGETSIZE_MAX);
        panel->setMinimumWidth(440);
        sidebar->setMinimumWidth(266);
    }
    picker->docked = dock;
    smile->setProperty("transferring", dock);
    smile->update();
    if (!show) {
        picker->hide();
        if (!locked())
            editor->setFocus();
        return;
    }
    if (dock) {
        sidebar->setMinimumWidth(200);
        panel->setMinimumWidth(300);
        picker->setFixedWidth(qBound(250, width() - 720, 296));
        picker->setMinimumHeight(0);
        picker->setMaximumHeight(QWIDGETSIZE_MAX);
        layout->addWidget(picker);
    } else {
        picker->setFixedSize(346, qMin(425, mainPage->height() - 90));
        const auto anchor = smile->mapTo(mainPage, QPoint(0, 0));
        picker->move(
            qBound(6, anchor.x() + 88 - picker->width(), mainPage->width() - picker->width() - 6),
            qMax(4, anchor.y() - picker->height() - 6));
    }
    picker->show();
    picker->raise();
}

void Client::toggleMenu(bool show)
{
    if (!logged || (!show && !drawer->isVisible()))
        return;
    slide->stop();
    if (show) {
        if (picker->isVisible() && !picker->docked)
            setPicker(false, false);
        shade->setGeometry(mainPage->rect());
        shade->show();
        shade->raise();
        drawer->setFixedSize(274, mainPage->height());
        if (!drawer->isVisible())
            drawer->move(-274, 0);
        drawer->show();
        drawer->raise();
    }
    slide->setStartValue(drawer->pos());
    slide->setEndValue(QPoint(show ? 0 : -274, 0));
    slide->start();
}
void Client::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    if (picker && picker->isVisible()) {
        if (picker->docked)
            picker->setFixedWidth(qBound(250, width() - 720, 296));
        else
            setPicker(true, false);
    }
    if (drawer->isVisible()) {
        shade->setGeometry(mainPage->rect());
        drawer->setFixedHeight(mainPage->height());
    }
}
bool Client::eventFilter(QObject *o, QEvent *e)
{
    if (picker && !picker->docked && (o == smile || o == picker)) {
        if (e->type() == QEvent::Enter) {
            hoverClose.stop();
            if (o == smile && !picker->isVisible())
                hoverOpen.start(180);
        }
        if (e->type() == QEvent::Leave) {
            hoverOpen.stop();
            hoverClose.start(260);
        }
    }
    if (picker && !picker->docked && picker->isVisible() && o == messages->viewport() &&
        e->type() == QEvent::MouseButtonPress)
        picker->hide();
    if (e->type() == QEvent::MouseButtonPress) {
        if (o == shade) {
            toggleMenu(false);
            return true;
        }
        if (o == draftInfo && current) {
            current->attachment.clear();
            current->image = {};
            updateComposer();
            return true;
        }
    }
    if (o == query && e->type() == QEvent::KeyPress) {
        const auto key = static_cast<QKeyEvent *>(e)->key();
        if (key == Qt::Key_Up || key == Qt::Key_Down) {
            locate(key == Qt::Key_Up ? 1 : -1);
            return true;
        }
    }
    if (o == messages->viewport() && e->type() == QEvent::MouseMove) {
        const auto point = static_cast<QMouseEvent *>(e)->position().toPoint();
        auto index = messages->indexAt(point);
        const bool link = index.isValid() && messageRows->quoteBox(index).contains(point);
        messages->viewport()->setCursor(link ? Qt::PointingHandCursor : Qt::ArrowCursor);
    }
    if (o == messages->viewport() && e->type() == QEvent::MouseButtonPress) {
        skipMessageRelease = false;
        auto mouse = static_cast<QMouseEvent *>(e);
        const auto point = mouse->position().toPoint();
        auto index = messages->indexAt(point);
        pressedQuote =
            mouse->button() == Qt::LeftButton && messageRows->quoteBox(index).contains(point)
                ? index.data(Rows::Id).toULongLong()
                : 0;
    }
    if (o == messages->viewport() && e->type() == QEvent::MouseButtonDblClick) {
        auto mouse = static_cast<QMouseEvent *>(e);
        const auto point = mouse->position().toPoint();
        auto index = messages->indexAt(point);
        if (mouse->button() == Qt::LeftButton && index.isValid()) {
            skipMessageRelease = true;
            auto m = messageAt(messages->item(index.row()));
            const auto box = messageRows->hitBox(index);
            if (!m || (index.data(Rows::Day).isValid() && point.y() < box.top()) ||
                messageRows->quoteBox(index).contains(point))
                return true;
            // Only the actual attachment consumes a double-click. The blank
            // space on either side of its bubble belongs to the message row.
            if (box.contains(point) && (m->kind != qq::MediaKind::NoMedia || !m->forward.empty())) {
                if (m->kind == qq::MediaKind::Image || m->kind == qq::MediaKind::Sticker ||
                    !m->forward.empty())
                    activate(*m);
            } else
                beginReply(*m);
            return true;
        }
    }
    if (o == messages->viewport() && e->type() == QEvent::MouseButtonRelease) {
        if (std::exchange(skipMessageRelease, false))
            return true;
        auto mouse = static_cast<QMouseEvent *>(e);
        const auto point = mouse->position().toPoint();
        auto index = messages->indexAt(point);
        const auto pressed = std::exchange(pressedQuote, Id(0));
        if (mouse->button() == Qt::LeftButton && index.isValid()) {
            if (messageRows->quoteBox(index).contains(point)) {
                if (pressed && pressed == index.data(Rows::Id).toULongLong()) {
                    if (auto m = messageAt(messages->item(index.row())); m && m->reply)
                        jumpToReply(*m->reply);
                }
                return true;
            }
            if (!pressed &&
                (index.data(Rows::Voice).isValid() || index.data(Rows::Video).toBool() ||
                 index.data(Rows::File).isValid()) &&
                messageRows->hitBox(index).contains(point)) {
                if (auto m = messageAt(messages->item(index.row())))
                    activate(*m);
            }
        }
    }
    if (o == messages->viewport() &&
        (e->type() == QEvent::Resize || e->type() == QEvent::Show || e->type() == QEvent::Hide))
        QTimer::singleShot(0, this, &Client::syncMovies);
    if (o == messages->viewport() && e->type() == QEvent::Resize)
        jump->move(messages->viewport()->width() - 58, messages->viewport()->height() - 58);
    if (o == messages->viewport() && e->type() == QEvent::Wheel &&
        messages->verticalScrollBar()->value() == 0 &&
        static_cast<QWheelEvent *>(e)->angleDelta().y() > 0)
        load(History::Trigger::Older);
    return QWidget::eventFilter(o, e);
}
void Client::report(QString text)
{
    hint->setText(text);
    hint->show();
    QTimer::singleShot(5000, this, [this, text] {
        if (hint->text() == text)
            hint->hide();
    });
}
void Client::updateState(State next, QString text)
{
    state = next;
    if (next != State::Succeeded)
        picker->cancelSelection();
    stateText->setText(text);
    if (next == State::SignedOut) {
        setPicker(false, false);
        logged = false;
        clipboardRequest = 0;
        pendingReplyJump.reset();
        resolving.clear();
        for (auto id : std::as_const(downloading))
            downloads.cancel(id);
        movies.clear();
        refresh.stop();
        stopAudio();
        if (auto popup = QApplication::activePopupWidget())
            popup->close();
        for (auto child : findChildren<QDialog *>())
            child->reject();
        reason->setText(text);
        pages->setCurrentWidget(signedOut);
        setWindowTitle("QQ · 已下线");
        notifications.notify("QQ 已下线", text.toStdString(), 0);
        return;
    }
    if (!logged)
        return;
    const bool online = next == State::Succeeded;
    setWindowTitle(online ? "QQ" : "QQ · " + text);
    noticeText->setText(text);
    notice->setVisible(!online);
    retry->setVisible(next == State::Offline);
    account->setText(QString::number(self) + "\n" + (online ? QString("在线") : text));
    if (online) {
        if (current) resolveName(*current, {}, true);
        load();
    }
    if (next == State::Offline)
        notifications.notify("QQ 连接中断", text.toStdString(), 0);
    updateComposer();
}
Client::Chat &Client::chat(Key key)
{
    auto [it, created] = chats.try_emplace(key);
    auto &c = it->second;
    if (created) {
        c.key = key;
        auto &info = contacts[key];
        c.uid = info.first;
        c.name = info.second;
        if (c.name.isEmpty())
            c.name = (c.isGroup() ? "群聊 " : "QQ ") + QString::number(key.first);
    }
    return c;
}
void Client::resolveName(Chat &c, const QString &candidate, bool prioritize)
{
    const auto peer = c.key.first;
    if (c.isGroup()) {
        if (!candidate.isEmpty() && contacts[c.key].second.isEmpty()) c.name = candidate;
        return;
    }
    const auto number = QString::number(peer);
    const auto usable = [&](const QString &value) {
        const auto name = value.trimmed();
        return !name.isEmpty() && name != number && name != "QQ " + number
            && name != "QQ号 " + number && name != "QQ" + number;
    };
    const auto &contact = contacts[c.key].second;
    if (usable(contact))
        c.name = contact;
    else if (!usable(c.name) && usable(candidate))
        c.name = candidate.simplified();
    if (usable(c.name) || !peer || !logged || state != State::Succeeded || c.nicknamePending ||
        QDateTime::currentSecsSinceEpoch() < c.nicknameRetryAt)
        return;
    c.nicknamePending = true;
    api.requestNickname(peer, prioritize);
}

void Client::bind()
{
    api.onState = [this](State s, const std::string &text) { updateState(s, str(text)); };
    api.onQrCode = [this](auto data, const auto &) {
        auto pix = QPixmap::fromImage(QImage::fromData(data.data(), int(data.size())));
        if (pix.isNull())
            qr->setText("请刷新二维码");
        else
            qr->setPixmap(pix.scaled(272, 272, Qt::KeepAspectRatio, Qt::FastTransformation));
    };
    api.onLogin = [this](const auto &payload) {
        self = str(payload).section('\t', 0, 0).section('=', 1).toULongLong();
        qr->clear();
        logged = true;
        pages->setCurrentWidget(mainPage);
        setMinimumSize(760, 500);
        resize(1080, 720);
        updateState(State::Succeeded, "在线");
    };
    api.onNickname = [this](Id id, const std::string &name) {
        const auto it = chats.find({id, 166});
        if (!logged || it == chats.end()) return;
        auto &c = it->second;
        c.nicknamePending = false;
        c.nicknameRetryAt = QDateTime::currentSecsSinceEpoch() + 60;
        resolveName(c, str(name));
        schedule();
    };
    api.onTemporaryPeer = [this](Id id, const std::string &name, const std::string &uid) {
        if (!id || id == self) return;
        auto &c = chat({id, 166});
        if (!contacts[c.key].first.empty()) return;
        c.temporary = true;
        resolveName(c, str(name), current == &c);
        if (!uid.empty()) {
            c.uid = uid;
            byUid[uid] = id;
        }
        if (current == &c) load();
        schedule();
    };
    api.onContact = [this](Id id, const auto &name, const auto &uid) {
        Key k{id, 166};
        contacts[k] = {uid, str(name)};
        if (!uid.empty())
            byUid[uid] = id;
        if (auto it = chats.find(k); it != chats.end()) {
            it->second.temporary = false;
            it->second.uid = uid;
            resolveName(it->second, str(name));
            if (current == &it->second)
                load();
            schedule();
        }
    };
    api.onGroup = [this](Id id, const auto &name) {
        Key k{id, 82};
        contacts[k].second = str(name);
        if (chats.contains(k)) {
            chats[k].name = str(name);
            schedule();
        }
    };
    api.onContactsDone = [this](auto, const auto &) {
        if (!current)
            empty->setText("选择左侧会话开始聊天");
        schedule();
    };
    api.onRecent = [this](Id id, int type, const auto &name, const auto &last, qint64 time, Id seq,
                          int unread, bool muted, bool known) {
        if (!id)
            return;
        auto &c = chat({id, type});
        resolveName(c, str(name));
        if (time >= c.time) {
            c.time = time;
            if (!last.empty())
                c.preview = str(last);
        }
        c.sequence = std::max(seq, c.sequence);
        if (known)
            c.muted = muted;
        if (current != &c || !isActiveWindow())
            c.unread = std::max(c.unread, unread);
        if (current == &c)
            load();
        schedule();
    };
    api.onPinned = [this](int rank, int type, Id id, const auto &uid) {
        if (!id && byUid.contains(uid))
            id = byUid.at(uid);
        if (!id)
            return;
        auto &c = chat({id, type});
        c.pin = rank;
        if (!uid.empty())
            c.uid = uid;
        schedule();
    };
    api.onGroupStatus = [this](Id group, bool muted, Id members, Id owner) {
        auto &c = chat({group, 82});
        c.group = {muted, members, owner};
        if (current == &c) {
            updateComposer();
            schedule();
        }
    };
    api.onGroupRolesReset = [this](Id group) {
        auto &c = chat({group, 82});
        c.members.clear();
        if (current == &c) schedule();
    };
    api.onGroupRole = [this](Id group, Id member, const std::string &name, int role,
                              const std::string &specialTitle) {
        auto &c = chat({group, 82});
        c.members[member] = {str(name).simplified(), str(specialTitle).simplified(), role};
        if (current == &c) {
            if (member == self) updateComposer();
            schedule();
        }
    };
    api.onHistoryDone = [this](Id id, int type, qq::HistoryCursor next, const auto &error) {
        auto &c = chat({id, type});
        c.history.finish(next, !error.empty(), false);
        if (current == &c) {
            schedule();
            if (!error.empty()) {
                pendingReplyJump.reset();
                report("历史消息加载失败，请重试");
            } else if (pendingReplyJump)
                continueReplyJump();
        }
    };
    api.onMessage = [this](Id id, int type, Id sender, qint64 time, const auto &name,
                           const auto &from, const std::string &text, bool out, bool history,
                           qq::MediaKind kind, const auto &url, const auto &download, bool,
                           bool animated, Id seq, auto faces, auto reply, const auto &file,
                           Id fileSize, const auto &fileId, const auto &uuid, const auto &hash,
                           const auto &md5, const auto &forward, const auto &uid, Id serverId,
                           Id random, Id clientSeq, unsigned seconds) {
        if (!id)
            return;
        auto &c = chat({id, type});
        const auto candidate = !c.isGroup() && !out && sender == id && !from.empty()
            ? str(from) : str(name);
        resolveName(c, candidate);
        if (kind == qq::MediaKind::Voice) {
            for (auto &existing : c.messages) {
                if (existing.kind != kind ||
                    !qq::sameVoiceMessage(existing.voiceKey(),
                                          {sender, time, seq, serverId, random, clientSeq}))
                    continue;
                if (!url.empty() && stored + url.size() <= 32 * 1024 * 1024) {
                    stored -= existing.bytes();
                    existing.url = url;
                    stored += existing.bytes();
                }
                if (seconds)
                    existing.voiceSeconds = seconds;
                schedule();
                return;
            }
        }
        if (out && sender == self &&
            (kind == qq::MediaKind::Image || kind == qq::MediaKind::Sticker)) {
            // Reconcile only our own outgoing media in this conversation. Never
            // collapse by caption or time: two clicks can send identical stickers.
            for (auto it = c.messages.rbegin(); it != c.messages.rend(); ++it) {
                auto &local = *it;
                if (!local.outgoing || local.kind != qq::MediaKind::Image || !local.random ||
                    (!local.imageEcho && local.url != "local"))
                    continue;
                if (local.serverId && serverId && local.serverId != serverId)
                    continue;
                const auto &ack = local.imageReceipt;
                const bool matched =
                    (serverId && local.serverId == serverId) ||
                    (random && std::uint32_t(random) == std::uint32_t(local.random)) ||
                    ack.matches(seq, clientSeq);
                if (!matched)
                    continue;
                stored -= local.bytes();
                local.imageEcho = true;
                local.pending = local.failed = false;
                if (seq)
                    local.seq = seq;
                if (serverId)
                    local.serverId = serverId;
                if (clientSeq)
                    local.clientSeq = clientSeq;
                if (!uid.empty())
                    local.senderUid = uid;
                if (!url.empty())
                    local.url = url;
                if (!download.empty())
                    local.download = download;
                if (stored + local.bytes() > 32 * 1024 * 1024) {
                    local.url = "local";
                    local.download = {};
                }
                stored += local.bytes();
                c.sequence = std::max(c.sequence, seq);
                schedule();
                return;
            }
        }
        if (seq && std::any_of(c.messages.begin(), c.messages.end(),
                               [&](auto &m) { return m.seq == seq && m.sender == sender; }))
            return;
        if (out && !history && kind == qq::MediaKind::NoMedia) {
            for (auto &m : c.messages)
                if (m.pending && m.text == text && m.kind == qq::MediaKind::NoMedia) {
                    m.pending = false;
                    m.seq = seq;
                    m.serverId = serverId;
                    m.random = random;
                    m.clientSeq = clientSeq;
                    schedule();
                    return;
                }
        }
        Message m;
        m.uiId = ++serial;
        m.sender = sender;
        m.name = str(from);
        m.outgoing = out;
        m.time = time > 0 ? time : QDateTime::currentSecsSinceEpoch();
        m.seq = seq;
        m.text = text;
        m.kind = kind;
        m.animated = animated || kind == qq::MediaKind::Sticker;
        m.url = url;
        m.download = download;
        m.reply = std::move(reply);
        m.faces = std::move(faces);
        m.file = str(file);
        m.size = fileSize;
        m.fileId = fileId;
        m.uuid = uuid;
        m.hash = hash;
        m.md5 = md5;
        m.forward = forward;
        m.senderUid = uid;
        m.serverId = serverId;
        m.random = random;
        m.clientSeq = clientSeq;
        m.voiceSeconds = seconds;
        if (m.text.empty())
            m.text = !m.file.isEmpty()              ? m.file.toStdString()
                     : kind == qq::MediaKind::Voice ? "[语音]"
                     : kind == qq::MediaKind::Video ? "[视频]"
                     : !forward.empty()             ? "[聊天记录]"
                                                    : "[图片]";
        if (!out && !history && (current != &c || !isActiveWindow())) {
            ++c.unread;
            if (!c.muted && !isActiveWindow() && logged)
                notifications.notify(c.name.toStdString(), str(m.text).left(90).toStdString(), 0);
        }
        insert(c, std::move(m));
    };
    api.onSendError = [this](Id id, int type, const auto &text, const auto &error) {
        auto &c = chat({id, type});
        for (auto &m : c.messages)
            if (m.pending && m.text == text && m.kind == qq::MediaKind::NoMedia) {
                m.pending = false;
                m.failed = true;
                break;
            }
        report("发送失败：" + str(error));
        schedule();
    };
    api.onRecall = [this](Id id, int type, Id seq, const auto &error) {
        if (!error.empty()) {
            report("撤回失败：" + str(error));
            return;
        }
        for (auto &m : chat({id, type}).messages)
            if (m.seq == seq && m.outgoing) {
                m.recalled = true;
                if (chatFiles && filesKey == Key{id, type})
                    chatFiles->removeTask(m.uiId);
                m.text = "你撤回了一条消息";
                m.reply.reset();
                m.kind = qq::MediaKind::NoMedia;
                m.forward.clear();
                if (gallery && galleryKey == Key{id, type})
                    navigateMedia(0, true);
                break;
            }
        schedule();
    };
}
std::size_t Client::Message::bytes() const
{
    return sizeof(*this) + text.capacity() + senderUid.capacity() + url.capacity() +
           download.capacity() + fileId.capacity() + uuid.capacity() + hash.capacity() +
           md5.capacity() + forward.capacity() + 2 * (name.size() + file.size()) +
           faces.capacity() * sizeof(qq::FaceSpan) + (reply ? reply->text.size() : 0);
}
void Client::insert(Chat &c, Message m)
{
    constexpr auto limit = 32 * 1024 * 1024;
    if (stored + m.bytes() > limit) {
        report("消息缓存已满，请重新登录后加载");
        return;
    }
    stored += m.bytes();
    c.sequence = std::max(c.sequence, m.seq);
    if (m.time >= c.time) {
        c.time = m.time;
        c.preview = m.kind == qq::MediaKind::File && !m.file.isEmpty() ? "[文件] " + m.file
                                                                       : str(m.text).left(128);
    }
    auto pos = std::upper_bound(c.messages.begin(), c.messages.end(), m.time,
                                [](auto time, const auto &item) { return time < item.time; });
    if (chatFiles && c.key == filesKey && m.kind == qq::MediaKind::File) {
        auto t = fileInfo(m);
        t.chat = c.name;
        chatFiles->updateTask(m.uiId, t);
    }
    c.messages.insert(pos, std::move(m));
    if (gallery && galleryKey == c.key)
        navigateMedia(0, true);
    schedule();
}
void Client::setFolder(int n)
{
    folder = n;
    search->clear();
    for (int i = 0; i < 4; ++i)
        tabs[i]->setChecked(i == n);
    redrawList();
    list->scrollToTop();
}
void Client::select(Chat *c)
{
    if (!c)
        return;
    if (current != c) {
        if (!picker->docked)
            picker->hide();
        pendingReplyJump.reset();
        pressedQuote = 0;
        messageRows->highlight(0);
        stopAudio();
        mediaRows.clear();
        syncMovies();
        if (current)
            current->draft = editor->toPlainText();
        header->setCurrentIndex(0);
        query->clear();
        find = {};
        picker->cancelSelection();
        current = c;
        editor->setPlainText(c->draft);
        editor->moveCursor(QTextCursor::End);
        api.watchGroup(c->isGroup() ? c->key.first : 0);
        messages->clear();
        hint->hide();
    }
    c->unread = 0;
    if (c->nicknamePending) api.prioritizeNickname(c->key.first);
    else resolveName(*c, {}, true);
    load(History::Trigger::Reselect);
    schedule(true);
    updateComposer();
    editor->setFocus();
}
void Client::load(History::Trigger trigger)
{
    if (!current || state != State::Succeeded)
        return;
    auto &c = *current;
    std::optional<qq::HistoryCursor> initial;
    if (c.isGroup() && c.sequence)
        initial = {c.sequence, 0};
    if (!c.isGroup() && !c.uid.empty())
        initial = qq::HistoryCursor{};
    if (auto cursor = c.history.begin(trigger, initial))
        api.loadHistory(c.key.first, c.uid, c.key.second, *cursor);
}
void Client::schedule(bool bottom)
{
    toBottom |= bottom;
    if (!refresh.isActive())
        refresh.start(16);
}
void Client::redraw()
{
    if (!logged)
        return;
    redrawList();
    updateComposer();
    redrawMessages();
    toBottom = false;
}
void Client::redrawList()
{
    rebuilding = true;
    auto scroll = list->verticalScrollBar()->value();
    list->clear();
    visible.clear();
    auto key = search->text().trimmed();
    int unread = 0;
    for (auto &[id, c] : chats) {
        if (c.unread)
            ++unread;
        if (!key.isEmpty()) {
            if (!c.name.contains(key, Qt::CaseInsensitive) &&
                !QString::number(id.first).contains(key))
                continue;
        } else if ((folder == 1 && !c.unread) || (folder == 2 && !c.isGroup()) ||
                   (folder == 3 && c.isGroup()))
            continue;
        visible.push_back(&c);
    }
    tabs[1]->setText(unread ? "未读 " + QString::number(unread) : "未读");
    std::stable_sort(visible.begin(), visible.end(), [](auto a, auto b) {
        if ((a->pin >= 0) != (b->pin >= 0))
            return a->pin >= 0;
        if (a->pin >= 0 && a->pin != b->pin)
            return a->pin < b->pin;
        return a->time > b->time;
    });
    for (auto c : visible) {
        auto item = new QListWidgetItem;
        const bool draft = c != current && !c->draft.isEmpty();
        item->setData(Rows::Name, c->name);
        item->setData(Rows::Draft, draft);
        item->setData(Rows::Preview, draft ? "草稿：" + c->draft
                                           : c->temporary ? "临时会话 · " + c->preview : c->preview);
        item->setData(Rows::Time, stamp(c->time));
        item->setData(Rows::Badge, c->unread);
        item->setData(Rows::Pin, c->pin >= 0);
        item->setData(Rows::Group, c->isGroup());
        item->setData(Rows::Muted, c->muted);
        item->setData(Rows::Avatar, avatarKey(c->key.first, c->isGroup()));
        item->setData(Qt::AccessibleTextRole, c->name);
        list->addItem(item);
        if (c == current)
            list->setCurrentItem(item);
    }
    list->doItemsLayout();
    list->verticalScrollBar()->setValue(scroll);
    rebuilding = false;
}
bool Client::locked() const
{
    return current && current->isGroup() && current->group.readOnly(self, current->roleOf(self));
}
bool Client::writable() const
{
    return logged && current && state == State::Succeeded && !locked() &&
           (current->isGroup() || !current->uid.empty());
}
void Client::updateComposer()
{
    if (!current)
        return;
    auto &c = *current;
    title->setText(c.name);
    QString detail = c.isGroup()
                         ? (c.group.members ? QString::number(c.group.members) + " 位成员" : "群聊")
                         : c.temporary ? "临时会话" : "好友";
    if (c.group.allMuted)
        detail += "  ·  全员禁言";
    if (c.pin >= 0)
        detail += "  ·  已置顶";
    subtitle->setText(detail);
    auto pic = picture(avatarKey(c.key.first, c.isGroup()));
    if (pic.isNull()) {
        avatar->setStyleSheet("background:#3573a6;border-radius:20px;font-weight:bold;");
        avatar->setText(c.name.left(1));
    } else {
        avatar->setStyleSheet("");
        QPixmap round(40, 40);
        round.fill(Qt::transparent);
        QPainter p(&round);
        p.setRenderHint(QPainter::Antialiasing);
        QPainterPath clip;
        clip.addEllipse(0, 0, 40, 40);
        p.setClipPath(clip);
        p.drawPixmap(round.rect(), pic);
        p.end();
        avatar->setPixmap(round);
    }
    if (locked())
        picker->cancelSelection();
    if (locked() && picker->isVisible())
        setPicker(false, false);
    lock->setVisible(locked());
    composer->setVisible(!locked());
    replyRow->setVisible(c.reply.has_value());
    if (c.reply) {
        indexReplies();
        const auto preview = describeReply(*c.reply);
        replyButton->display(preview,
                             preview.thumbnail.isEmpty() ? QPixmap{} : picture(preview.thumbnail));
    }
    const QString desc = !c.attachment.isEmpty() ? QFileInfo(c.attachment).fileName()
                         : !c.image.isNull()     ? "剪贴板图片"
                                                 : QString{};
    draftInfo->setVisible(!desc.isEmpty());
    asFile->setVisible(!c.attachment.isEmpty());
    asFile->setChecked(c.asFile);
    draftInfo->parentWidget()->setVisible(!desc.isEmpty());
    const auto size =
        c.attachment.isEmpty() ? QString{} : "  ·  " + byteCount(QFileInfo(c.attachment).size());
    draftInfo->setText(draftInfo->fontMetrics().elidedText(desc.simplified(), Qt::ElideMiddle,
                                                           qMax(70, panel->width() - 300)) +
                       size + "   ×");
    draftInfo->setToolTip("点击取消附件");
    send->setEnabled(writable() && (!editor->toPlainText().trimmed().isEmpty() ||
                                    !c.attachment.isEmpty() || !c.image.isNull()));
}
void Client::redrawMessages()
{
    if (!current)
        return;
    auto &c = *current;
    auto &items = c.messages;
    indexReplies();
    auto scroll = messages->verticalScrollBar();
    const bool bottom = toBottom || scroll->value() >= scroll->maximum() - 3;
    const int distance = scroll->maximum() - scroll->value();
    rebuilding = true;
    older->setVisible(c.history.state == History::State::Failed ||
                      (c.history.state == History::State::Ready && scroll->maximum() == 0));
    empty->setVisible(items.empty());
    empty->setText(c.history.state == History::State::Loading ? "正在加载消息…" : "暂无消息");
    messages->setVisible(!items.empty());
    messages->setUpdatesEnabled(false);
    messages->clear();
    media.clear();
    mediaRows.clear();
    fileRows.clear();
    animatedIds.clear();
    videoSources.clear();
    if (!find.query.empty())
        find.find(items);
    counter->setText(find.query.empty() ? QString()
                                        : QString("%1 / %2").arg(find.position).arg(find.count));
    auto together = [](const Message &a, const Message &b) {
        return !a.recalled && !b.recalled && a.sender == b.sender && a.outgoing == b.outgoing &&
               b.time - a.time <= 300 &&
               QDateTime::fromSecsSinceEpoch(a.time).date() ==
                   QDateTime::fromSecsSinceEpoch(b.time).date();
    };
    QDate last;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto &m = items[i];
        auto row = new QListWidgetItem;
        const auto date = QDateTime::fromSecsSinceEpoch(m.time);
        if (last != date.date()) {
            last = date.date();
            row->setData(Rows::Day,
                         last == QDate::currentDate() ? "今天" : last.toString("yyyy年M月d日"));
        }
        bool joined = i && together(items[i - 1], m);
        row->setData(Rows::Last, i + 1 == items.size() || !together(m, items[i + 1]));
        row->setData(Rows::Joined, joined);
        row->setData(Rows::Out, m.outgoing);
        row->setData(Rows::Id, qulonglong(m.uiId));
        row->setData(Rows::Hit, m.uiId == find.hit);
        if (c.isGroup()) {
            const auto member = c.members.value(m.sender);
            const auto role = c.roleOf(m.sender);
            const QString badge = role == 1 ? "群主" : role == 2 ? "管理员" : "";
            const auto name = !member.name.isEmpty() ? member.name
                             : m.outgoing ? QString("我")
                             : m.name.isEmpty() ? QString::number(m.sender) : m.name;
            row->setData(Rows::Name, name);
            if (!m.outgoing) row->setData(Rows::Avatar, avatarKey(m.sender, false));
            if (!joined && (!m.outgoing || !badge.isEmpty() || !member.title.isEmpty())) {
                row->setData(Rows::Sender, name);
                row->setData(Rows::RoleBadge, badge);
                row->setData(Rows::SpecialTitle, member.title);
                if (!badge.isEmpty() || !member.title.isEmpty()) {
                    const auto identity = (name + "  " + badge + "  " + member.title).trimmed();
                    row->setToolTip(identity.toHtmlEscaped());
                    row->setData(Qt::AccessibleDescriptionRole, identity);
                }
            }
        }
        if (m.reply)
            row->setData(Rows::Quote, QVariant::fromValue(describeReply(*m.reply)));
        auto text = str(m.text);
        if (!m.faces.empty()) {
            QVariantMap icons;
            QString rendered;
            std::size_t offset = 0;
            for (const auto &face : m.faces) {
                if (face.offset < offset || face.offset >= m.text.size() ||
                    !std::string_view(m.text).substr(face.offset).starts_with(qq::facePlaceholder))
                    continue;
                if (!QFileInfo::exists(Stickers::facePath(face.id)))
                    continue;
                rendered += QString::fromUtf8(m.text.data() + offset, face.offset - offset);
                icons[QString::number(rendered.size())] = face.id;
                rendered += QChar(0x3000);
                offset = face.offset + qq::facePlaceholder.size();
            }
            rendered += QString::fromUtf8(m.text.data() + offset, m.text.size() - offset);
            if (!icons.isEmpty()) {
                text = rendered;
                row->setData(Rows::Faces, icons);
            }
        }
        if (m.kind == qq::MediaKind::Voice) {
            row->setData(Rows::Voice, m.voiceSeconds);
            if (text == "[语音]")
                text.clear();
        }
        if (m.kind == qq::MediaKind::File) {
            const auto t = fileInfo(m);
            fileRows[m.uiId] = int(i);
            row->setData(Rows::File, QVariant::fromValue(t));
            row->setToolTip((t.name + "\n" + t.status() + "\n" + t.action()).toHtmlEscaped());
            text.clear();
        }
        const bool isVideo = m.kind == qq::MediaKind::Video;
        if (isVideo || ((m.kind == qq::MediaKind::Image || m.kind == qq::MediaKind::Sticker) &&
                        (!m.url.empty() || !m.download.empty()))) {
            media[m.uiId] = m.url.empty() ? m.download : m.url;
            if (isVideo) {
                row->setData(Rows::Video, true);
                if (text == "[视频]" || text == "视频")
                    text.clear();
                const auto &source = m.download.empty() ? m.url : m.download;
                if (!source.empty())
                    videoSources[m.uiId] = source;
                else
                    row->setData(Rows::ImageSize, QSize(0, 0));
            }
            const auto key = "m" + QString::number(m.uiId);
            row->setData(Rows::Media, key);
            row->setData(Rows::Animated, m.animated || movies.contains(key));
            mediaRows[key] = int(i);
            if (m.animated)
                animatedIds.insert(m.uiId);
            if (m.imageSize.isValid())
                row->setData(Rows::ImageSize, m.imageSize);
            else if (auto pix = images.object(key))
                row->setData(Rows::ImageSize, pix->size());
            if (text == "[图片]" || text == "[动画表情]")
                text.clear();
        }
        row->setData(Rows::Preview, text);
        row->setData(Qt::AccessibleTextRole, m.kind == qq::MediaKind::File
                                                 ? fileInfo(m).name + " " + fileInfo(m).status()
                                             : m.kind == qq::MediaKind::Voice
                                                 ? QString("播放语音，%1 秒").arg(m.voiceSeconds)
                                                 : str(m.text));
        row->setData(Rows::Time, m.failed ? "发送失败"
                                 : m.pending && m.kind != qq::MediaKind::File
                                     ? (m.status.isEmpty() ? "发送中…" : m.status)
                                     : date.toString("HH:mm"));
        row->setData(Rows::Failed, m.failed);
        row->setData(Rows::Sent,
                     m.outgoing && !m.failed && !m.pending && !m.recalled && m.seq != 0);
        messages->addItem(row);
    }
    messages->doItemsLayout();
    messages->alignBottom();
    if (bottom)
        messages->scrollToBottom();
    else
        scroll->setValue(scroll->maximum() - distance);
    syncMovies();
    messages->setUpdatesEnabled(true);
    rebuilding = false;
}
void Client::locate(int step)
{
    if (!current)
        return;
    find.query = query->text().toStdString();
    if (!step)
        find.hit = 0;
    auto offset = find.find(current->messages, step);
    redrawMessages();
    if (find.hit)
        messages->scrollToItem(messages->item(messages->count() - 1 - int(offset)),
                               QAbstractItemView::PositionAtCenter);
}
void Client::stage(const QMimeData *data)
{
    if (!current || locked())
        return;
    auto &c = *current;
    if (data->hasImage()) {
        const auto img = qvariant_cast<QImage>(data->imageData());
        if (img.isNull() || img.sizeInBytes() > 12 * 1024 * 1024) {
            report("剪贴板图片过大或无法读取");
            return;
        }
        for (const auto &[key, other] : chats)
            if (&other != current && !other.image.isNull()) {
                report("请先发送或取消其他会话中的剪贴板图片");
                return;
            }
        c.image = img;
        c.attachment.clear();
    } else if (data->hasUrls() && !data->urls().isEmpty()) {
        if (data->urls().size() != 1) {
            report("请一次选择一个文件");
            return;
        }
        auto path = data->urls().first().toLocalFile();
        if (!QFileInfo(path).isFile()) {
            report("请选择本地文件");
            return;
        }
        c.attachment = path;
        c.asFile = false;
        c.image = {};
    }
    updateComposer();
}
void Client::queueImage(Chat &c, Message &m, const QByteArray &encoded, QSize size,
                        const std::vector<qq::MentionTarget> &mentions)
{
    QqLoginApi::ImageSend data;
    data.bytes.assign(encoded.begin(), encoded.end());
    data.width = size.width();
    data.height = size.height();
    data.pictureFormat = encoded.startsWith("GIF8")       ? 2000
                         : encoded.startsWith("RIFF")     ? 1002
                         : encoded.startsWith("\xff\xd8") ? 1000
                                                          : 1001;
    std::vector<QqLoginApi::ImageSend> images;
    images.push_back(std::move(data));
    m.random = api.sendBatch(c.key.first, c.uid, m.text, std::move(images), c.key.second, m.uiId,
                             m.reply, mentions);
    m.kind = qq::MediaKind::Image;
    m.url = "local";
    m.animated = encoded.startsWith("GIF8") || encoded.startsWith("RIFF");
    m.imageSize = size;
    storeImage(m.uiId, encoded);
    if (m.text.empty())
        m.text = "[图片]";
}

void Client::submit()
{
    if (!writable())
        return;
    auto &c = *current;
    const auto [id, type] = c.key;
    auto text = editor->toPlainText().toStdString();
    std::vector<qq::FaceSpan> faces;
    if (text.size() > 65536) {
        report("消息太长，请分段发送");
        return;
    }
    if (!c.faceTokens.isEmpty()) {
        const auto input = editor->toPlainText();
        std::string converted;
        int last = 0;
        for (int pos = 0; pos < input.size(); ++pos) {
            if (input[pos] != '[')
                continue;
            int end = input.mid(pos, 41).indexOf(']');
            if (end < 0)
                continue;
            end += pos;
            auto it = c.faceTokens.constFind(input.mid(pos, end - pos + 1));
            if (it == c.faceTokens.cend())
                continue;
            converted += input.mid(last, pos - last).toStdString();
            faces.push_back({converted.size(), std::uint32_t(it.value())});
            converted += qq::facePlaceholder;
            last = end + 1;
            pos = end;
        }
        converted += input.mid(last).toStdString();
        text = std::move(converted);
    }
    if (faces.size() > 256) {
        report("单条消息最多 256 个表情");
        return;
    }
    if (!faces.empty() && (!c.attachment.isEmpty() || !c.image.isNull())) {
        report("请将 QQ 黄豆和附件分开发送");
        return;
    }
    std::erase_if(c.mentions, [&](const auto &mention) {
        return text.find("@" + mention.name) == std::string::npos;
    });
    if (stored + text.size() + sizeof(Message) + 4096 > 32 * 1024 * 1024) {
        report("消息缓存已满，请重新登录");
        return;
    }
    if (text.size() > 65536) {
        report("消息太长，请分段发送");
        return;
    }
    if (editor->toPlainText().trimmed().isEmpty() && c.attachment.isEmpty() && c.image.isNull())
        return;
    Message m;
    m.uiId = ++serial;
    m.text = text;
    m.time = QDateTime::currentSecsSinceEpoch();
    m.outgoing = true;
    m.sender = self;
    m.pending = true;
    m.reply = c.reply;
    QImage image = c.image;
    QByteArray gif;
    if (!c.attachment.isEmpty() &&
        (!QFileInfo(c.attachment).isFile() || !QFileInfo(c.attachment).isReadable())) {
        report("文件已移动或无法读取，请重新选择");
        return;
    }
    if (!c.asFile && !c.attachment.isEmpty() && QFileInfo(c.attachment).size() <= 8 * 1024 * 1024) {
        QImageReader reader(c.attachment);
        reader.setAutoTransform(true);
        reader.setDecideFormatFromContent(true);
        if (reader.canRead() && reader.format() == "gif") {
            QFile file(c.attachment);
            if (file.open(QIODevice::ReadOnly))
                gif = file.read(8 * 1024 * 1024 + 1);
            if (gif.size() <= 8 * 1024 * 1024)
                image = reader.read();
        } else if (reader.canRead() && !reader.supportsAnimation())
            image = reader.read();
    }
    if (!image.isNull()) {
        QByteArray encoded = gif;
        QBuffer buffer(&encoded);
        const bool encode = encoded.isEmpty();
        if (encode)
            buffer.open(QIODevice::WriteOnly);
        if ((encode && !image.save(&buffer, "PNG")) || encoded.size() > 8 * 1024 * 1024) {
            report("图片超过 8 MiB，请以文件发送");
            return;
        }
        queueImage(c, m, encoded, image.size(), c.mentions);
    } else if (!c.attachment.isEmpty()) {
        if (!text.empty() || c.reply) {
            report("文件请单独发送，先移除文字和回复");
            return;
        }
        m.kind = qq::MediaKind::File;
        m.file = QFileInfo(c.attachment).fileName();
        m.text = ("[文件] " + m.file).toStdString();
        m.size = QFileInfo(c.attachment).size();
        auto t = fileInfo(m);
        t.chat = c.name;
        t.upload = true;
        t.state = Transfer::State::Queued;
        t.phase = "等待发送…";
        t.path = c.attachment;
        tasks[m.uiId] = t;
        taskChats[m.uiId] = c.key;
        publishTransfer(m.uiId);
        api.sendFile(id, c.uid, c.attachment.toStdString(), type, m.uiId);
    } else
        api.sendMessage(id, c.uid, text, type, c.reply, c.mentions, faces);
    m.faces = std::move(faces);
    c.faceTokens.clear();
    insert(c, std::move(m));
    c.attachment.clear();
    c.image = {};
    c.reply.reset();
    c.mentions.clear();
    c.draft.clear();
    editor->clear();
    updateComposer();
    schedule(true);
}
Client::Message *Client::messageAt(QListWidgetItem *item)
{
    if (!current || !item)
        return nullptr;
    const auto id = item->data(Rows::Id).toULongLong();
    for (auto &m : current->messages)
        if (m.uiId == id)
            return &m;
    return nullptr;
}
void Client::beginReply(const Message &m)
{
    if (!writable() || m.recalled)
        return;
    if (m.pending || m.failed || (!m.seq && !m.serverId)) {
        report("该消息尚未确认，暂时无法回复");
        return;
    }
    const bool atBottom =
        messages->verticalScrollBar()->value() == messages->verticalScrollBar()->maximum();
    current->reply = qq::ReplyQuote{m.seq, m.sender, m.serverId, m.senderUid,
                                    str(m.text).left(80).toStdString()};
    if (atBottom)
        schedule(true);
    updateComposer();
    editor->setFocus();
}

void Client::indexReplies()
{
    byServer.clear();
    bySequence.clear();
    for (int n = 0; n < int(current->messages.size()); ++n) {
        const auto &m = current->messages[n];
        if (m.serverId)
            byServer.insert(m.serverId, n);
        if (m.seq)
            bySequence.insert(m.seq, n);
    }
}

int Client::replyTarget(const qq::ReplyQuote &quote) const
{
    // A direct chat may contain the same sequence in both directions.
    auto lookup = [&](const auto &map, Id key, bool byId) {
        if (!key)
            return -1;
        int found = -1;
        for (auto it = map.constFind(key); it != map.cend() && it.key() == key; ++it) {
            const auto &m = current->messages.at(it.value());
            if (quote.sender && m.sender != quote.sender)
                continue;
            if (!quote.senderUid.empty() && !m.senderUid.empty() && quote.senderUid != m.senderUid)
                continue;
            if (!byId && quote.messageId && quote.messageId != quote.sequence && m.serverId &&
                m.serverId != quote.messageId)
                continue;
            if (found >= 0)
                return -1;
            found = it.value();
        }
        return found;
    };
    const int exact = lookup(byServer, quote.messageId, true);
    if (exact >= 0)
        return exact;
    return lookup(bySequence, quote.sequence, false);
}

ReplyPreview Client::describeReply(const qq::ReplyQuote &quote) const
{
    ReplyPreview preview;
    const int index = replyTarget(quote);
    const Message *source = index >= 0 ? &current->messages[index] : nullptr;
    auto sender = source ? source->sender : quote.sender;
    if (!sender && byUid.contains(quote.senderUid))
        sender = byUid.at(quote.senderUid);
    if ((source && source->outgoing) || (sender && sender == self))
        preview.author = "我";
    else if (source && !source->name.isEmpty())
        preview.author = source->name;
    else if (!current->isGroup() && sender == current->key.first)
        preview.author = current->name;
    else if (auto contact = contacts.find({sender, 166}); contact != contacts.end())
        preview.author = contact->second.second;
    if (preview.author.isEmpty())
        preview.author = sender ? QString::number(sender) : QString("原消息");
    preview.summary = str(quote.text).simplified();
    if (source) {
        using Media = qq::MediaKind;
        if (source->recalled)
            preview.summary = "消息已撤回";
        else {
            preview.media = source->kind != Media::NoMedia;
            if (source->viewable())
                preview.thumbnail = "m" + QString::number(source->uiId);
            switch (source->kind) {
            case Media::Image:
                preview.summary = "图片";
                break;
            case Media::Sticker:
                preview.summary = "动画表情";
                break;
            case Media::Video:
                preview.summary = "视频";
                break;
            case Media::Voice:
                preview.summary = "语音";
                break;
            case Media::File:
                preview.summary = source->file.isEmpty() ? QString("文件") : source->file;
                break;
            default:
                preview.summary = str(source->text).left(160).simplified();
                break;
            }
        }
    }
    if (preview.summary.isEmpty())
        preview.summary = "查看原消息";
    return preview;
}

void Client::jumpToReply(const qq::ReplyQuote &quote)
{
    if (!current || !logged)
        return;
    pendingReplyJump = quote;
    jumpPages = 0;
    continueReplyJump();
}

void Client::continueReplyJump()
{
    if (!pendingReplyJump || !current || !logged)
        return;
    indexReplies();
    const int index = replyTarget(*pendingReplyJump);
    if (index >= 0) {
        pendingReplyJump.reset();
        if (hint->text() == "正在查找原消息…")
            hint->hide();
        const auto &target = current->messages[index];
        if (target.recalled) {
            report("原消息已撤回");
            return;
        }
        refresh.stop();
        toBottom = false;
        redraw();
        messages->scrollToItem(messages->item(index), QAbstractItemView::PositionAtCenter);
        messageRows->highlight(target.uiId);
        return;
    }
    using H = History::State;
    if (current->history.state == H::Loading)
        return;
    if ((pendingReplyJump->sequence || pendingReplyJump->messageId) && jumpPages < 8 &&
        state == State::Succeeded && current->history.state != H::Exhausted &&
        current->history.state != H::Limited) {
        ++jumpPages;
        load(History::Trigger::Older);
        if (current->history.state == H::Loading) {
            if (jumpPages == 1)
                report("正在查找原消息…");
            return;
        }
    }
    pendingReplyJump.reset();
    report(state == State::Succeeded ? "未找到原消息，可加载更早的记录后重试"
                                     : "网络断开，暂时无法查找原消息");
}

void Client::copyMessageImage(const Message &m)
{
    clipboardRequest = 0;
    if (!logged || m.recalled)
        return;
    const auto key = "m" + QString::number(m.uiId);
    auto movie = movies.object(key);
    const auto buffer = movie ? qobject_cast<QBuffer *>(movie->device()) : nullptr;
    const auto &url = m.download.empty() ? m.url : m.download;
    if (buffer || url.empty() || m.url == "local" || loader.eventFd() < 0) {
        const bool ok = copyPicture(picture(key).toImage(), buffer ? buffer->data() : QByteArray{});
        report(ok ? "图片已复制" : "图片不可用，请重新加载后再试");
        return;
    }
    clipboardRequest = m.uiId;
    loader.request({Kind::Clipboard, m.uiId}, url);
    report("正在复制图片…");
}
void Client::finishImageCopy(Id id, const QByteArray &bytes)
{
    if (!logged || !id || id != clipboardRequest)
        return;
    clipboardRequest = 0;
    auto image = QImage::fromData(bytes);
    if (image.isNull()) {
        auto cached = images.object("m" + QString::number(id));
        report(cached && copyPicture(cached->toImage()) ? "原图不可用，已复制预览图"
                                                        : "图片加载失败，未修改剪贴板");
    } else {
        copyPicture(image, QByteArray(bytes.constData(), bytes.size()));
        report("图片已复制");
    }
}
void Client::messageMenu(QPoint point)
{
    if (!current)
        return;
    auto item = messages->itemAt(point);
    if (!item)
        return;
    auto found = messageAt(item);
    if (!found)
        return;
    const auto m = *found;
    auto source = current;
    QMenu menu(this);
    const bool photo = m.kind == qq::MediaKind::Image || m.kind == qq::MediaKind::Sticker;
    auto copy = menu.addAction(photo ? "复制图片" : "复制");
    auto caption = photo && !m.text.empty() && m.text != "[图片]" && m.text != "[动画表情]"
                       ? menu.addAction("复制文字")
                       : nullptr;
    auto reply = writable() && !m.recalled && !m.pending && !m.failed && (m.seq || m.serverId)
                     ? menu.addAction("回复")
                     : nullptr;
    auto mention = writable() && current->isGroup() && !m.outgoing && !m.senderUid.empty()
                       ? menu.addAction("@ 提及")
                       : nullptr;
    auto recall =
        m.outgoing && m.seq && !m.recalled && QDateTime::currentSecsSinceEpoch() - m.time <= 120
            ? menu.addAction("撤回")
            : nullptr;
    const bool isFile = m.kind == qq::MediaKind::File;
    const auto transfer = isFile ? fileInfo(m) : Transfer{};
    auto path = isFile && transfer.state == Transfer::State::Completed
                    ? menu.addAction("复制文件路径")
                    : nullptr;
    auto center = isFile ? menu.addAction("文件传输") : nullptr;
    auto open = m.kind != qq::MediaKind::NoMedia || !m.forward.empty()
                    ? menu.addAction(isFile ? transfer.action() : QString("打开附件"))
                    : nullptr;
    auto action = menu.exec(messages->viewport()->mapToGlobal(point));
    if (!action || !logged || current != source)
        return;
    if (action == copy && photo)
        copyMessageImage(m);
    else if (action == copy || action == caption)
        QApplication::clipboard()->setText(str(m.text));
    else if (action == reply && writable()) {
        beginReply(m);
    } else if (action == mention && writable()) {
        const auto name = m.name.isEmpty() ? QString::number(m.sender) : m.name;
        current->mentions.push_back({m.sender, m.senderUid, name.toStdString()});
        editor->insertPlainText("@" + name + " ");
        editor->setFocus();
    } else if (action == recall && state == State::Succeeded)
        api.recallMessage(current->key.first, current->uid, current->key.second, m.seq, m.random,
                          m.time, m.clientSeq);
    else if (action == path)
        QApplication::clipboard()->setText(transfer.path);
    else if (action == center)
        showTransfers();
    else if (action == open)
        activate(m);
}
void Client::bindMedia()
{
    const auto finish = [this](Id id, bool failed, Id seq, QString progress = {}) {
        for (auto &[key, c] : chats)
            for (auto &m : c.messages)
                if (m.uiId == id) {
                    if (failed && m.imageEcho)
                        return;
                    m.pending = !progress.isEmpty();
                    m.failed = failed;
                    m.status = progress;
                    if (seq)
                        m.seq = seq;
                    schedule();
                    return;
                }
    };
    api.onImageSent = [this](Id peer, int type, Id local, qq::ImageReceipt receipt) {
        auto &items = chat({peer, type}).messages;
        const auto it = std::find_if(items.begin(), items.end(),
                                     [local](const Message &m) { return m.uiId == local; });
        if (it == items.end())
            return;
        it->imageReceipt = receipt;
        it->pending = it->failed = false;
        if (!it->imageEcho) {
            it->seq = receipt.sequence;
            // History may arrive before the receipt without the original nonce.
            auto echo = std::find_if(items.begin(), items.end(), [&](const Message &m) {
                return m.uiId != local && m.outgoing && m.sender == self && !m.pending &&
                       !m.imageEcho && m.url != "local" &&
                       (m.kind == qq::MediaKind::Image || m.kind == qq::MediaKind::Sticker) &&
                       receipt.matches(m.seq, m.clientSeq);
            });
            if (echo != items.end()) {
                stored -= it->bytes() + echo->bytes();
                it->imageEcho = true;
                if (echo->seq)
                    it->seq = echo->seq;
                it->serverId = echo->serverId;
                it->clientSeq = echo->clientSeq;
                it->senderUid = std::move(echo->senderUid);
                if (!echo->url.empty())
                    it->url = std::move(echo->url);
                it->download = std::move(echo->download);
                stored += it->bytes();
                items.erase(echo);
            }
        }
        schedule();
    };
    api.onImageSendError = [this, finish](Id, int, Id local, const auto &error) {
        finish(local, true, 0);
        report(str(error));
    };
    api.onFileProgress = [this, finish](Id id, Id bytes, Id total, double speed, int stage,
                                        const auto &error) {
        if (!tasks.contains(id))
            return;
        auto &t = tasks[id];
        t.bytes = bytes;
        t.speed = speed;
        if (total)
            t.total = total;
        if (stage == 5) {
            t.state = Transfer::State::Failed;
            t.error = str(error);
            finish(id, true, 0);
        } else if (stage == 4)
            t.state = Transfer::State::Completed;
        else if (stage == 3)
            t.state = Transfer::State::Downloading;
        else {
            t.state = Transfer::State::Queued;
            t.phase = stage == 1 ? "正在校验文件…" : "正在准备上传…";
        }
        publishTransfer(id);
    };
    api.onFileSent = [this, finish](Id id, Id peer, int type, const auto &, Id size,
                                    const auto &fileId, const auto &uuid, const auto &hash,
                                    const auto &md5, Id seq) {
        for (auto &m : chat({peer, type}).messages)
            if (m.uiId == id) {
                stored -= m.bytes();
                m.fileId = fileId;
                m.uuid = uuid;
                m.hash = hash;
                m.md5 = md5;
                m.size = size;
                stored += m.bytes();
                break;
            }
        if (tasks.contains(id)) {
            auto &t = tasks[id];
            t.state = Transfer::State::Completed;
            t.total = t.bytes = size;
            publishTransfer(id);
        }
        finish(id, false, seq);
    };
    api.onFileUrl = [this](Id token, const auto &url, const auto &error) {
        // A cancelled URL lookup may finish after a retry. Never enqueue its stale response.
        const auto id = resolving.key(token, 0);
        if (!id || !logged)
            return;
        resolving.remove(id);
        auto &t = tasks[id];
        if (url.empty()) {
            t.state = Transfer::State::Failed;
            t.error = error.empty() ? QString("下载地址不可用") : str(error);
        } else
            queueDownload(id, url);
        publishTransfer(id);
    };
    api.onVoiceUrl = [this](Id id, const auto &url, const auto &error) {
        if (id != activeVoice)
            return;
        if (url.empty()) {
            stopAudio();
            report(error.empty() ? QString("语音地址不可用") : str(error));
        } else
            voice.request(id, url);
    };
    api.onForwardMessage = [this](Id id, Id, bool, const auto &sender, const auto &text, auto...) {
        if (auto viewer = forwards.value(id))
            viewer->appendPlainText(str(sender) + "\n" + str(text) + "\n");
    };
    api.onForwardDone = [this](Id id, auto, const auto &error) {
        if (auto viewer = forwards.value(id); viewer && !error.empty())
            viewer->appendPlainText(str(error));
    };
}
void Client::openMedia(const Message &message)
{
    if (!gallery) {
        gallery = new MediaViewer(this);
        gallery->navigate = [this](int step) { navigateMedia(step); };
        connect(gallery, &QDialog::finished, this, [this] {
            previewId = 0;
            gallery = nullptr;
        });
    }
    galleryKey = current->key;
    previewId = message.uiId;
    navigateMedia(0);
    if (gallery) {
        gallery->show();
        gallery->raise();
        gallery->activateWindow();
    }
}

void Client::navigateMedia(int step, bool refreshOnly)
{
    if (!gallery || !logged)
        return;
    const auto chat = chats.find(galleryKey);
    if (chat == chats.end()) {
        gallery->close();
        return;
    }
    // Resolve by message identity on every navigation. History inserts and new
    // messages may invalidate pointers or shift an index while the viewer is open.
    using Media = qq::MediaKind;
    std::vector<const Message *> entries;
    int index = -1;
    for (const auto &m : chat->second.messages) {
        if (!m.viewable())
            continue;
        if (m.uiId == previewId)
            index = int(entries.size());
        entries.push_back(&m);
    }
    if (index < 0) {
        gallery->close();
        return;
    }
    index += step;
    if (index < 0 || index >= int(entries.size()))
        return;
    const auto &m = *entries[index];
    const bool video = m.kind == Media::Video;
    gallery->setNavigation(index, int(entries.size()), video ? "视频" : "图片");
    if (refreshOnly)
        return;
    previewId = m.uiId;
    const auto key = "m" + QString::number(m.uiId);
    auto movie = movies.object(key);
    auto buffer = movie ? qobject_cast<QBuffer *>(movie->device()) : nullptr;
    if (!video && (m.url == "local" || buffer)) {
        gallery->image(picture(key), buffer ? buffer->data() : QByteArray{});
        return;
    }
    const auto &url = m.download.empty() ? m.url : m.download;
    const QUrl source(str(url));
    if (!source.isValid() || source.scheme() != "https" || source.host().isEmpty()) {
        gallery->loading(video ? "视频地址不可用" : "图片地址不可用");
        return;
    }
    if (video && url.find("#qqcookie=") == std::string::npos) {
        gallery->video(source);
        return;
    }
    if (!video && images.contains(key) && !images.object(key)->isNull())
        gallery->image(*images.object(key), {});
    else
        gallery->loading(video ? "正在加载视频…" : "正在加载图片…");
    loader.request({video ? Kind::Video : Kind::Preview, m.uiId}, url);
}

void Client::updatePlayback()
{
    messageRows->setPlayback(activeVoice, activeVoice && !audio,
                             audio && audio->playbackState() == QMediaPlayer::PlayingState,
                             audio ? audio->position() : 0, audio ? audio->duration() : 0);
}
void Client::stopAudio()
{
    delete audio;
    audio = nullptr;
    activeVoice = 0;
    recoveringVoice = false;
    updatePlayback();
}
void Client::recoverVoice(const Message &m)
{
    if (!current || current->isGroup()) {
        stopAudio();
        report("语音地址不可用");
        return;
    }
    recoveringVoice = true;
    api.recoverVoiceUrl(m.uiId, current->key.first, current->uid, m.voiceKey());
}
void Client::playVoice()
{
    auto cached = voice.snapshot(activeVoice);
    if (!cached || !logged || audio || !activeVoice)
        return;
    if (cached->state == qq::ui::VoiceAudio::State::Failed) {
        if (!recoveringVoice && current && !current->isGroup() && cached->error == "语音下载失败") {
            for (const auto &m : current->messages)
                if (m.uiId == activeVoice) {
                    recoverVoice(m);
                    return;
                }
        }
        stopAudio();
        report(str(cached->error));
        return;
    }
    if (cached->state != qq::ui::VoiceAudio::State::Ready)
        return;
    audio = new QMediaPlayer(this);
    audio->setAudioOutput(new QAudioOutput(audio));
    connect(audio, &QMediaPlayer::positionChanged, this, &Client::updatePlayback);
    connect(audio, &QMediaPlayer::durationChanged, this, &Client::updatePlayback);
    connect(audio, &QMediaPlayer::playbackStateChanged, this, &Client::updatePlayback);
    connect(
        audio, &QMediaPlayer::errorOccurred, this,
        [this] {
            if (sender() != audio)
                return;
            audio->deleteLater();
            audio = nullptr;
            stopAudio();
            report("无法播放语音");
        },
        Qt::QueuedConnection);
    audio->setSource(QUrl::fromLocalFile(str(cached->path)));
    audio->play();
    updatePlayback();
}

void Client::activate(const Message &m)
{
    if (!logged || m.recalled || !current)
        return;
    using Media = qq::MediaKind;
    if (!m.forward.empty()) {
        auto dialog = new QDialog(this);
        dialog->setWindowTitle("聊天记录");
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        auto viewer = new QPlainTextEdit;
        viewer->setReadOnly(true);
        viewer->setMaximumBlockCount(3000);
        box(dialog)->addWidget(viewer);
        dialog->resize(500, 600);
        dialog->show();
        forwards[m.uiId] = viewer;
        api.loadForwarded(m.uiId, m.forward, current->key.first, current->key.second, current->uid);
    } else if (m.kind == Media::Image || m.kind == Media::Sticker || m.kind == Media::Video) {
        openMedia(m);
    } else if (m.kind == Media::File) {
        if (!tasks.contains(m.uiId)) {
            auto t = fileInfo(m);
            t.chat = current->name;
            tasks.insert(m.uiId, t);
            taskChats[m.uiId] = current->key;
        }
        fileAction(m.uiId);
    } else if (m.kind == Media::Voice) {
        if (activeVoice == m.uiId && audio) {
            if (audio->mediaStatus() == QMediaPlayer::EndOfMedia)
                audio->setPosition(0);
            if (audio->playbackState() == QMediaPlayer::PlayingState)
                audio->pause();
            else
                audio->play();
            return;
        }
        if (voice.eventFd() < 0) {
            report("语音服务未启动");
            return;
        }
        if (activeVoice == m.uiId) {
            stopAudio();
            return;
        }
        stopAudio();
        activeVoice = m.uiId;
        updatePlayback();
        if (auto cached = voice.snapshot(activeVoice);
            cached && cached->state == qq::ui::VoiceAudio::State::Ready) {
            playVoice();
            return;
        }
        if (!m.url.empty() || !m.download.empty())
            voice.request(m.uiId, m.url.empty() ? m.download : m.url);
        else
            recoverVoice(m);
    }
}

void Client::showChatFiles()
{
    if (!logged || !current)
        return;
    if (chatFiles)
        chatFiles->close();
    filesKey = current->key;
    chatFiles = new TransferWindow(this, true);
    chatFiles->setAttribute(Qt::WA_DeleteOnClose);
    chatFiles->setWindowTitle(current->name + " · 文件");
    chatFiles->activate = [this, source = current](quint64 id) {
        for (const auto &m : source->messages)
            if (m.uiId == id && !m.recalled) {
                if (!tasks.contains(id)) {
                    auto t = fileInfo(m);
                    t.chat = source->name;
                    tasks.insert(id, t);
                    taskChats[id] = source->key;
                }
                fileAction(id);
                return;
            }
    };
    for (const auto &m : current->messages) {
        if (m.kind != qq::MediaKind::File || m.recalled)
            continue;
        auto t = fileInfo(m);
        if (t.chat.isEmpty())
            t.chat =
                QDateTime::fromSecsSinceEpoch(m.time).toString("yyyy-MM-dd HH:mm") + "  " + m.name;
        chatFiles->updateTask(m.uiId, t);
    }
    chatFiles->show();
}

void Client::showTransfers()
{
    if (!logged)
        return;
    toggleMenu(false);
    transferWindow->show();
    transferWindow->raise();
    transferWindow->activateWindow();
}

Transfer Client::fileInfo(const Message &m) const
{
    if (auto it = tasks.constFind(m.uiId); it != tasks.cend())
        return it.value();
    Transfer t;
    t.name = m.file.isEmpty() ? str(m.text).simplified() : m.file;
    if (t.name.isEmpty())
        t.name = "QQ文件";
    t.total = m.size;
    return t;
}

void Client::publishTransfer(Id id)
{
    const auto &t = tasks[id];
    transferWindow->updateTask(id, t);
    if (chatFiles && taskChats.at(id) == filesKey)
        chatFiles->updateTask(id, t);
    const int row = fileRows.value(id, -1);
    if (auto item = messages->item(row); item && item->data(Rows::Id).toULongLong() == id) {
        item->setData(Rows::File, QVariant::fromValue(t));
        item->setData(Qt::AccessibleTextRole, t.name + " " + t.status() + " " + t.action());
        item->setToolTip((t.name + "\n" + t.status() + "\n" + t.action()).toHtmlEscaped());
    }
    int active = 0;
    for (const auto &task : std::as_const(tasks))
        if (task.active())
            ++active;
    transferButton->setText(active ? QString("文件传输    ·    %1 项进行中").arg(active)
                                   : "文件传输                  Ctrl+J");
    transferIcon->setToolTip(active ? QString("%1 项文件正在传输").arg(active)
                                    : "文件传输 (Ctrl+J)");
    transferIcon->setProperty("transferring", active > 0);
    transferIcon->update();
}

void Client::fileAction(Id id)
{
    if (!logged || !tasks.contains(id))
        return;
    using S = Transfer::State;
    auto &t = tasks[id];
    if (t.state == S::Completed) {
        if (QFileInfo(t.path).isFile()) {
            auto mime = new QMimeData;
            mime->setUrls({QUrl::fromLocalFile(t.path)});
            mime->setText(t.path);
            QApplication::clipboard()->setMimeData(mime);
            QToolTip::showText(QCursor::pos(), "已复制文件和路径");
            return;
        }
        t.state = S::Failed;
        t.error = "本地文件已移走";
        publishTransfer(id);
        return;
    }
    if (t.upload) {
        if (t.state == S::Failed) {
            auto &source = chats.at(taskChats.at(id));
            if (!source.attachment.isEmpty() || !source.image.isNull()) {
                QToolTip::showText(QCursor::pos(), "该会话已有待发送附件");
                return;
            }
            if (!QFileInfo(t.path).isFile()) {
                QToolTip::showText(QCursor::pos(), "源文件不可用，请重新选择");
                return;
            }
            source.attachment = t.path;
            source.asFile = true;
            select(&source);
            transferWindow->hide();
            if (chatFiles)
                chatFiles->hide();
            report("文件已放回输入框，请核对后发送");
        }
        return;
    }
    if (t.active()) {
        if (resolving.remove(id)) {
            t.state = S::Cancelled;
            t.phase.clear();
        } else if (downloads.cancel(id))
            t.state = S::Cancelling;
        publishTransfer(id);
        return;
    }
    auto it = chats.find(taskChats.at(id));
    if (it == chats.end())
        return;
    auto &c = it->second;
    const auto m = std::find_if(c.messages.begin(), c.messages.end(),
                                [id](auto &msg) { return msg.uiId == id; });
    if (m == c.messages.end() || m->recalled) {
        t.state = S::Failed;
        t.error = "文件已撤回";
        publishTransfer(id);
        return;
    }
    const bool retry = t.state == S::Failed;
    t.state = S::Queued;
    t.bytes = 0;
    t.speed = 0;
    t.error.clear();
    t.phase.clear();
    const auto &url = m->download.empty() ? m->url : m->download;
    const bool resolvable = c.isGroup() ? !m->fileId.empty() : !m->uuid.empty();
    if (downloads.eventFd() < 0) {
        t.state = S::Failed;
        t.error = "下载服务不可用";
    } else if ((url.empty() || retry) && resolvable && state == State::Succeeded) {
        const auto token = ++serial;
        resolving[id] = token;
        t.phase = "正在获取下载地址…";
        api.resolveFileUrl(token, c.key.first, c.key.second, c.uid, m->fileId, m->uuid, m->hash,
                           m->md5, t.name.toStdString(), m->size);
    } else if (!url.empty())
        queueDownload(id, url);
    else {
        t.state = S::Failed;
        t.error = resolvable ? "请联网后重试" : "下载地址不可用";
    }
    publishTransfer(id);
}

void Client::queueDownload(Id id, const std::string &url)
{
    auto &t = tasks[id];
    t.phase.clear();
    if (downloads.request(id, url, t.name.toStdString(), t.total))
        downloading.insert(id);
    else {
        t.state = Transfer::State::Failed;
        t.error = "无法加入下载队列";
    }
}

void Client::readDownloads()
{
    downloads.readEvents();
    for (auto id : QSet<quint64>(downloading)) {
        auto info = downloads.snapshot(id);
        if (!info)
            continue;
        auto &t = tasks[id];
        t.state = info->state;
        t.bytes = info->bytes;
        t.total = info->total;
        t.speed = info->bytesPerSecond;
        t.path = str(info->path);
        t.error = str(info->error);
        if (!t.active())
            downloading.remove(id);
        publishTransfer(id);
    }
}
