#include "qt/client.h"
#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QMenu>
#include <QMimeData>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSlider>
#include <QTemporaryDir>
#include <QTest>
#include <QVideoWidget>
#include <iostream>
#include <stdexcept>

struct ClientTest {
    static void check(bool ok, const char *message)
    {
        if (!ok)
            throw std::runtime_error(message);
    }
    static void testUploadScheduling()
    {
        QqLoginApi api;
        QqLoginApi::OutgoingMessage next;
        api.sendFile(102, "", "first.zip", 82, 1);
        api.sendFile(102, "", "second.zip", 82, 2);
        api.sendBatch(102, "", "", {{{1}, 1, 1, 1001}}, 82, 3);
        api.sendBatch(101, "u_peer", "", {{{2}, 1, 1, 2000}}, 166, 4);
        api.sendMessage(102, "", "text", 82);
        check(api.takeOutgoing(next, false, false) && next.localId == 1, "first file skipped");
        check(api.takeOutgoing(next, true, false) && next.batchMessage && next.localId == 3,
              "uploading file blocked photo behind queued file");
        check(api.takeOutgoing(next, true, true) && next.text == "text", "uploads blocked text");
        check(!api.takeOutgoing(next, true, true), "busy upload was overwritten");
        check(api.takeOutgoing(next, true, false) && next.localId == 4, "file blocked sticker");
        check(api.takeOutgoing(next, false, true) && next.localId == 2, "image blocked file");
        check(!api.takeOutgoing(next, false, false), "duplicate dispatch");
    }
    static void run()
    {
        testUploadScheduling();
        Client c;
        c.show();
        QTest::qWait(40);
        auto capture = [&](QString name) {
            if (qEnvironmentVariableIsSet("QQ_TEST_SCREENSHOTS"))
                c.grab().save(qEnvironmentVariable("QQ_TEST_SCREENSHOTS") + "/" + name + ".png");
        };
        using State = QqLoginApi::State;
        auto &api = c.api;
        api.onState(State::WaitingForScan, "请使用手机 QQ 扫描客户端二维码");
        check(c.pages->currentWidget() == c.login, "no login page");
        capture("login");
        api.onState(State::Succeeded, "已登录");
        api.onLogin("uin=12345678\tdevice=test");
        const QStringList names = {"设计讨论组", "林夏", "产品公告", "周雨",
                                   "开发者交流", "小北", "摄影分享", "文件传输助手"};
        const QStringList previews = {
            "下午四点过一下新版交互", "好的，明天见！", "本周更新内容", "[图片]",
            "文档已经整理好了",       "周末去爬山吗？", "[图片]",       "项目进度.pdf"};
        const auto now = QDateTime::currentSecsSinceEpoch();
        for (int i = 0; i < names.size(); ++i) {
            if (i % 2)
                api.onContact(100 + i, names[i].toStdString(), "uid");
            api.onRecent(100 + i, i % 2 ? 166 : 82, names[i].toStdString(),
                         previews[i].toStdString(), now - i * 80, 10,
                         i == 1   ? 3
                         : i == 4 ? 26
                                  : 0,
                         i == 4, true);
        }
        api.onPinned(0, 82, 100, {});
        QTest::qWait(80);
        check(c.list->count() == 8, "dialogs not loaded");
        c.list->setCurrentRow(2);
        check(c.current && c.current->key.first == 102, "wrong selection");
        int i = 0;
        for (auto text :
             {"大家下午好！", "新版 QQ 客户端已经可以体验了。",
              "请大家留意群公告，明天开始分批开放测试。", "收到，谢谢。",
              "本周更新内容：\n1. 优化搜索和会话列表，支持按群聊、私聊和未读消息筛选。\n2. 增加 QQ "
              "网络连接状态提示，修复断线后界面没有反馈的问题。\n大家有问题可以随时反馈。"}) {
            ++i;
            api.onMessage(102, 82,
                          i == 4   ? 12345678
                          : i == 5 ? 55
                                   : 42,
                          now - 400 + 60 * i, "产品公告", i == 5 ? "小林" : "夏天", text, i == 4,
                          true, qq::MediaKind::NoMedia, {}, {}, false, false, i, {}, std::nullopt,
                          {}, 0, {}, {}, {}, {}, {}, {}, 0, 0, 0, 0);
        }
        api.onHistoryDone(102, 82, {}, {});
        QTest::qWait(80);
        check(c.messages->count() == 5, "history missing");
        api.onGroupStatus(102, false, 378, 42);
        api.onGroupRole(102, 42, "夏天", 1, "发起人");
        api.onGroupRole(102, 55, "小林", 2, "产品体验官");
        api.onGroupRole(104, 55, "另一群", 1, "不要串群");
        QTest::qWait(70);
        auto checkBadge = [&](int row, QString role, QString title) {
            auto item = c.messages->item(row);
            check(item && item->data(Rows::RoleBadge).toString() == role &&
                      item->data(Rows::SpecialTitle).toString() == title, "wrong role or title");
        };
        checkBadge(0, "群主", "发起人");
        checkBadge(1, "", "");
        checkBadge(4, "管理员", "产品体验官");
        capture("group-badges");
        api.onGroupRolesReset(102);
        api.onGroupRole(102, 55, "小林", 0, "普通成员头衔");
        QTest::qWait(70);
        checkBadge(0, "群主", "");
        checkBadge(4, "", "普通成员头衔");
        c.editor->setPlainText("保留这份草稿");
        api.onGroupStatus(102, true, 378, 101);
        check(c.lock->isVisible() && !c.composer->isVisible(), "mute ignored");
        c.submit();
        check(!c.editor->toPlainText().isEmpty(), "mute lost draft");
        QTest::qWait(80);
        capture("chat");
        api.onGroupRole(102, 12345678, "", 2, "值班中");
        check(c.writable(), "admin blocked");
        QTest::qWait(70);
        checkBadge(3, "管理员", "值班中");
        api.onGroupRole(102, 12345678, "", 0, "");
        api.onGroupStatus(102, false, 378, 101);
        c.setFolder(2);
        check(c.list->count() == 4, "group filter");
        c.search->setText("林夏");
        check(c.list->count() == 1, "chat search");
        c.select(c.visible.front());
        c.setFolder(0);
        c.select(&c.chats.at({102, 82}));
        QTest::qWait(60);
        check(c.editor->toPlainText() == "保留这份草稿", "switched draft");
        QTest::keyClick(c.editor, Qt::Key_F, Qt::ControlModifier);
        c.query->setText("qq");
        check(c.find.count == 2, "message search");
        c.locate(1);
        check(c.find.position == 2, "message navigation");
        QTest::keyClick(c.query, Qt::Key_Escape);
        QTest::qWait(40);
        capture("write");
        c.toggleMenu(true);
        QTest::qWait(280);
        check(c.drawer->x() == 0, "drawer failed");
        capture("drawer");
        c.toggleMenu(false);
        QTest::qWait(280);
        check(!c.drawer->isVisible(), "drawer stuck");
        api.onState(State::Reconnecting, "正在重连");
        check(!c.send->isEnabled(), "offline sending");
        api.onState(State::Succeeded, "连接已恢复");
        check(c.send->isEnabled(), "draft not restored");
        QTest::keyClick(c.editor, Qt::Key_Return);
        check(c.current->messages.back().pending, "send not queued");
        api.onMessage(102, 82, 12345678, now, "", "", "保留这份草稿", true, false,
                      qq::MediaKind::NoMedia, {}, {}, false, false, 12, {}, std::nullopt, {}, 0, {},
                      {}, {}, {}, {}, {}, 0, 0, 0, 0);
        check(c.current->messages.size() == 6 && !c.current->messages.back().pending,
              "duplicate echo");
        // Synthetic content only: long, unbroken words used to lose the final line.
        c.select(&c.chats.at({101, 166}));
        auto push = [&](int seq, const std::string &text, qq::MediaKind kind) {
            api.onMessage(101, 166, 12345678, now + seq, "", "", text, true, true, kind,
                          kind == qq::MediaKind::Image ? "local" : "", "",
                          kind != qq::MediaKind::NoMedia, false, seq, {}, std::nullopt, {}, 0, {},
                          {}, {}, {}, {}, {}, 0, 0, 0, kind == qq::MediaKind::Voice ? 9 : 0);
        };
        push(11, "[语音]", qq::MediaKind::Voice);
        const auto voiceId = c.current->messages.back().uiId;
        push(12, "换行测试\n" + std::string(170, 'W') + "\n末行完整显示", qq::MediaKind::NoMedia);
        push(13, "[图片]", qq::MediaKind::Image);
        QPixmap portrait(180, 360);
        portrait.fill(QColor("#4b9277"));
        c.images.insert("m" + QString::number(c.current->messages.back().uiId),
                        new QPixmap(portrait), 256);
        c.redraw();
        QTest::qWait(70);
        auto model = c.messages->model();
        check(model->index(0, 0).data(Rows::Voice).toInt() == 9, "voice duration lost");
        auto photo = c.messageRows->hitBox(model->index(2, 0));
        check(photo.height() == 2 * photo.width() && photo.height() > 144,
              "portrait forced into landscape box");
        check(c.messages->viewport()->geometry().bottom() <= c.messages->height() - 10,
              "no composer gutter");
        capture("portrait");
        QTimer::singleShot(0, &c, [] {
            if (auto menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                QTest::keyClick(menu, Qt::Key_Down);
                QTest::keyClick(menu, Qt::Key_Return);
            }
        });
        c.messageMenu(photo.center());
        check(QApplication::clipboard()->image().size() == portrait.size(),
              "copied placeholder instead of image");
        c.clipboardRequest = 99;
        QApplication::clipboard()->setText("newer copy");
        c.finishImageCopy(99, {});
        check(QApplication::clipboard()->text() == "newer copy", "old image overwrote clipboard");
        c.messages->scrollToTop();
        QTest::qWait(40);
        capture("voice");
        auto voiceBox = c.messageRows->hitBox(model->index(0, 0));
        check(c.voice.start(), "voice worker failed");
        QTest::mouseClick(c.messages->viewport(), Qt::LeftButton, {}, voiceBox.center());
        check(c.activeVoice == voiceId && c.recoveringVoice, "voice single click ignored");
        api.onVoiceUrl(voiceId, {}, "模拟不可用");
        check(!c.activeVoice, "failed recovery left voice loading");
        const auto wide = c.messages->sizeHintForRow(1);
        c.resize(780, 540);
        QTest::qWait(80);
        check(c.messages->sizeHintForRow(1) > wide, "narrow transcript did not reflow");
        c.messages->scrollToBottom();
        QTest::qWait(50);
        capture("narrow");
        // Two frames, red and blue, 90 ms each. Test the delegate and preview separately.
        const auto gif = QByteArray::fromBase64(
            "R0lGODlhIAAgAPAAAP8AAAAAACH/"
            "C05FVFNDQVBFMi4wAwEAAAAh+QQACQAAACwAAAAAIAAgAAACHoSPqcvtD6OctNqLs968+w+"
            "G4kiW5omm6sq27gubBQAh+QQACQAAACwAAAAAIAAgAIAAAP8AAAACHoSPqcvtD6OctNqLs968+w+"
            "G4kiW5omm6sq27gubBQA7");
        const auto portraitId = c.current->messages.back().uiId;
        push(14, "不应进入媒体查看器", qq::MediaKind::NoMedia);
        push(15, "[动画表情]", qq::MediaKind::Image);
        const auto gifId = c.current->messages.back().uiId;
        const auto gifKey = "m" + QString::number(gifId);
        c.storeImage(gifId, gif);
        c.schedule(true);
        QTest::qWait(75);
        auto movie = c.movies.object(gifKey);
        check(movie && movie->state() == QMovie::Running, "visible GIF stopped");
        QSignalSpy frames(movie, &QMovie::frameChanged);
        check(frames.wait(650), "chat GIF did not advance");
        check(c.picture(gifKey).toImage().pixelColor(0, 0) ==
                  movie->currentImage().pixelColor(0, 0),
              "wrong GIF frame");
        c.messages->scrollToTop();
        QTest::qWait(40);
        check(movie->state() == QMovie::Paused, "offscreen GIF still playing");
        c.messages->scrollToBottom();
        QTest::qWait(40);
        check(movie->state() == QMovie::Running, "GIF did not resume");
        c.activate(c.current->messages.back());
        auto preview = c.gallery.data();
        auto full = preview ? preview->findChild<QMovie *>() : nullptr;
        check(full && QSignalSpy(full, &QMovie::frameChanged).wait(650), "preview did not animate");
        QTest::keyClick(preview, Qt::Key_C, Qt::ControlModifier);
        check(QApplication::clipboard()->mimeData()->data("image/gif") == gif &&
                  QApplication::clipboard()->mimeData()->hasImage(),
              "viewer copy lost animation");
        auto previous = preview->findChild<QPushButton *>("previousMedia");
        auto next = preview->findChild<QPushButton *>("nextMedia");
        check(previous && next && previous->isEnabled() && !next->isEnabled(), "gallery boundary");
        QTest::keyClick(preview, Qt::Key_Left);
        check(c.previewId == portraitId && !previous->isEnabled() &&
                  !preview->findChild<QMovie *>(),
              "left did not replace GIF with portrait");
        QTest::keyClick(preview, Qt::Key_Left);
        check(c.previewId == portraitId, "left wrapped at start");
        QTest::keyClick(preview, Qt::Key_Right);
        check(c.previewId == gifId && preview->findChild<QMovie *>(), "right did not restore GIF");
        QTest::mouseClick(previous, Qt::LeftButton);
        check(c.previewId == portraitId, "previous button failed");
        QTest::mouseClick(next, Qt::LeftButton);
        check(c.previewId == gifId, "next button failed");
        api.onMessage(101, 166, 101, now + 16, "", "", "[视频]", false, true, qq::MediaKind::Video,
                      "https://example.invalid/poster.jpg",
                      "https://example.invalid/video.mp4#qqcookie=00", true, false, 16, {},
                      std::nullopt, {}, 0, {}, {}, {}, {}, {}, {}, 0, 0, 0, 0);
        auto videoId = c.current->messages.back().uiId;
        QPixmap cover(320, 180);
        cover.fill(QColor("#3b7991"));
        if (qEnvironmentVariableIsSet("QQ_TEST_COVER"))
            check(cover.load(qEnvironmentVariable("QQ_TEST_COVER")), "cannot read extracted frame");
        c.images.insert("m" + QString::number(videoId), new QPixmap(cover), 225);
        c.schedule(true);
        QTest::qWait(50);
        const auto last = model->index(c.messages->count() - 1, 0);
        check(last.data(Rows::Video).toBool() && !last.data(Rows::Media).toString().isEmpty() &&
                  last.data(Rows::Preview).toString().isEmpty(),
              "video still rendered as placeholder text");
        auto coverBox = c.messageRows->hitBox(last);
        check(coverBox.width() > 200 && coverBox.height() > 100, "video preview size");
        capture("video-bubble");
        if (qEnvironmentVariableIsSet("QQ_TEST_SCREENSHOTS"))
            preview->grab().save(qEnvironmentVariable("QQ_TEST_SCREENSHOTS") + "/gallery.png");
        QTest::keyClick(preview, Qt::Key_Right);
        check(c.previewId == videoId && !next->isEnabled(), "new video missing from gallery");
        c.select(&c.chats.at({102, 82}));
        QTest::keyClick(preview, Qt::Key_Left);
        check(c.previewId == gifId, "gallery crossed into another conversation");
        preview->close();
        check(!c.gallery && c.previewId == 0, "pending preview survived close");
        // Optional fixture for headless playback checks with a local video.
        if (qEnvironmentVariableIsSet("QQ_TEST_VIDEO")) {
            QFile clip(qEnvironmentVariable("QQ_TEST_VIDEO"));
            check(clip.open(QIODevice::ReadOnly), "cannot open video fixture");
            c.select(&c.chats.at({101, 166}));
            c.activate(c.current->messages.back());
            c.gallery->video({}, clip.readAll());
            auto player = c.gallery->findChild<QMediaPlayer *>();
            check(player && c.gallery->findChild<QVideoWidget *>(), "missing Qt video output");
            for (int n = 0; n < 100 && !player->hasVideo(); ++n)
                QTest::qWait(30);
            check(player->hasVideo() && player->error() == QMediaPlayer::NoError,
                  "video stream did not load");
            auto slider = c.gallery->findChild<QSlider *>();
            check(slider && slider->maximum() > 0, "video has no seek range");
            slider->setValue(slider->maximum() / 2);
            slider->sliderReleased();
            check(player->position() > 0, "seeking failed");
            auto fullscreen = c.gallery->findChild<QPushButton *>("fullscreen");
            check(fullscreen, "missing fullscreen control");
            fullscreen->click();
            check(c.gallery->isFullScreen(), "fullscreen failed");
            QTest::keyClick(c.gallery, Qt::Key_Escape);
            check(c.gallery && !c.gallery->isFullScreen(), "Esc closed fullscreen viewer");
            QPointer<QMediaPlayer> playing = player;
            QTest::keyClick(c.gallery, Qt::Key_Left);
            check(!playing && c.previewId == gifId, "video continued after switching");
        }
        // Downloads are started explicitly; a reply for a cancelled lookup must be ignored.
        c.select(&c.chats.at({102, 82}));
        check(c.downloads.start(), "download worker not started");
        auto sendFile = [&](int seq, const std::string &name) {
            api.onMessage(102, 82, 42, now + seq, "", "夏天", "[文件]", false, true,
                          qq::MediaKind::File, "", "", true, false, seq, {}, std::nullopt, name,
                          12345678, "file-id", {}, {}, {}, {}, {}, 0, 0, 0, 0);
            return c.current->messages.back().uiId;
        };
        const auto fileId = sendFile(101, "项目进度 2026.pdf");
        c.resize(1080, 720);
        c.schedule(true);
        QTest::qWait(80);
        auto row = c.messages->model()->index(c.messages->count() - 1, 0);
        check(row.data(Rows::File).value<Transfer>().name == "项目进度 2026.pdf" &&
                  !c.tasks.contains(fileId),
              "file card not idle");
        auto card = c.messageRows->hitBox(row);
        QTest::mouseClick(c.messages->viewport(), Qt::LeftButton, {}, card.center());
        auto token = c.resolving.value(fileId);
        check(token && c.tasks[fileId].active(), "click did not start lookup");
        c.fileAction(fileId);
        check(c.tasks[fileId].state == Transfer::State::Cancelled, "lookup was not cancelled");
        c.fileAction(fileId);
        api.onFileUrl(token, "https://example.invalid/ignored", {});
        check(!c.downloading.contains(fileId) && c.resolving.value(fileId) != token,
              "stale callback started download");
        api.onFileUrl(c.resolving.value(fileId), {}, "链接已过期");
        check(c.tasks[fileId].state == Transfer::State::Failed, "missing resolve error");
        const auto second = sendFile(102, "旅行相册.zip");
        c.activate(c.current->messages.back());
        auto &task = c.tasks[second];
        task.state = Transfer::State::Downloading;
        task.bytes = 5242880;
        task.speed = 1032000;
        c.publishTransfer(second);
        sendFile(103, "季度预算表.xlsx");
        c.schedule(true);
        QTest::qWait(80);
        capture("files");
        c.showTransfers();
        QTest::qWait(40);
        check(c.transferWindow->findChild<QListWidget *>()->count() == 2,
              "transfer list out of sync");
        if (qEnvironmentVariableIsSet("QQ_TEST_SCREENSHOTS"))
            c.transferWindow->grab().save(qEnvironmentVariable("QQ_TEST_SCREENSHOTS") +
                                          "/transfers.png");
        c.transferWindow->hide();
        c.showChatFiles();
        QTest::qWait(30);
        auto fileList = c.chatFiles->findChild<QListWidget *>();
        check(fileList->count() == 3, "chat files missing idle document");
        auto fileSearch = c.chatFiles->findChild<QLineEdit *>();
        fileSearch->setText("xlsx");
        check(!fileList->item(0)->isHidden() && fileList->item(1)->isHidden(), "chat file filter");
        c.chatFiles->hide();
        if (const char *base = std::getenv("QQ_TEST_FILE_URL")) {
            QTemporaryDir temp;
            check(temp.isValid(), "temp download directory");
            qputenv("XDG_DOWNLOAD_DIR", temp.path().toUtf8());
            c.select(&c.chats.at({101, 166}));
            c.fileAction(fileId);
            api.onFileUrl(c.resolving.value(fileId), std::string(base) + "/ok", {});
            for (int n = 0; n < 200 && c.tasks[fileId].active(); ++n) {
                QTest::qWait(10);
                c.readDownloads();
            }
            check(c.tasks[fileId].state == Transfer::State::Completed &&
                      QFileInfo(c.tasks[fileId].path).size() == 65536,
                  "UI did not receive completed download");
            c.fileAction(fileId);
            check(QApplication::clipboard()->mimeData()->urls().first().toLocalFile() ==
                      c.tasks[fileId].path,
                  "file copy failed");
        }
        c.select(&c.chats.at({102, 82}));
        QTemporaryDir staging;
        check(staging.isValid(), "temporary attachment directory");
        auto path = staging.filePath("原图.png");
        check(portrait.save(path), "image fixture");
        QMimeData attachment;
        attachment.setUrls({QUrl::fromLocalFile(path)});
        c.stage(&attachment);
        c.asFile->setChecked(true);
        c.editor->clear();
        c.submit();
        const auto upload = c.serial;
        const auto sent = std::find_if(c.current->messages.begin(), c.current->messages.end(),
                                       [upload](const auto &msg) { return msg.uiId == upload; });
        check(sent != c.current->messages.end() && sent->kind == qq::MediaKind::File &&
                  c.tasks[upload].upload,
              "raw file was converted to a photo");
        api.onFileProgress(upload, 32, 64, 128, 3, {});
        check(c.tasks[upload].bytes == 32 && c.tasks[upload].active(), "upload progress missing");
        c.stage(&attachment);
        check(!c.asFile->isChecked() && c.send->isEnabled(), "file mode persisted for next photo");
        c.submit();
        const auto photoId = c.serial;
        check(photoId != upload && c.tasks[upload].active(), "photo displaced active file");
        api.onImageSent(102, 82, photoId, {200, 0});
        const auto &timeline = c.current->messages;
        check(std::any_of(timeline.begin(), timeline.end(), [photoId](const auto &m) {
                  return m.uiId == photoId && m.kind == qq::MediaKind::Image && !m.pending;
              }) && c.tasks[upload].active(), "photo receipt changed pending file");
        api.onFileSent(upload, 102, 82, "原图.png", 64, "id", "uuid", "hash", "md5", 201);
        check(c.tasks[upload].state == Transfer::State::Completed &&
                  std::any_of(timeline.begin(), timeline.end(), [upload](const auto &m) {
                      return m.uiId == upload && !m.pending;
                  }),
              "upload receipt missing");
        // The whole horizontal strip is a reply target, not just the bubble.
        if (c.gallery)
            c.gallery->close();
        c.activateWindow();
        QTest::qWait(60);
        c.resize(1080, 720);
        c.select(&c.chat({100, 82}));
        auto post = [&](int seq, quint64 sender, QString text,
                        qq::MediaKind kind = qq::MediaKind::NoMedia,
                        std::optional<qq::ReplyQuote> reply = std::nullopt) {
            api.onMessage(100, 82, sender, now - 600 + seq, "设计讨论组",
                          sender == 42 ? "夏天" : "我", text.toStdString(), sender == 12345678,
                          true, kind, kind == qq::MediaKind::Image ? "local" : "", "", false, false,
                          seq, {}, reply, {}, 0, {}, {}, {}, {}, {}, {}, 1000 + seq, 0, 0, 0);
        };
        post(1, 42, "第一条原消息");
        for (int n = 2; n <= 15; ++n)
            post(n, 42, QString("消息 %1").arg(n));
        post(16, 42, "[图片]", qq::MediaKind::Image);
        const auto key = "m" + QString::number(c.current->messages.back().uiId);
        QPixmap thumb(240, 130);
        thumb.fill(QColor("#447aa1"));
        c.images.insert(key, new QPixmap(thumb), 128);
        post(17, 12345678, "收到", qq::MediaKind::NoMedia,
             qq::ReplyQuote{16, 42, 1016, {}, "[图片]"});
        post(18, 12345678, "稍后确认", qq::MediaKind::NoMedia,
             qq::ReplyQuote{1, 42, 1001, {}, "第一条原消息"});
        c.schedule(true);
        QTest::qWait(100);
        auto viewport = c.messages->viewport();
        auto quoteAt = [&](int n) {
            return c.messageRows->quoteBox(c.messages->model()->index(n, 0));
        };
        auto previewData = c.messages->item(16)->data(Rows::Quote).value<ReplyPreview>();
        check(previewData.author == "夏天" && previewData.summary == "图片" &&
                  previewData.thumbnail == key,
              "photo reply lost thumbnail");
        auto lastBox = c.messageRows->hitBox(c.messages->model()->index(17, 0));
        check(lastBox.left() > 30, "outgoing bubble alignment");
        c.editor->setPlainText("草稿不丢失");
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, QPoint(12, lastBox.center().y()));
        QTest::qWait(60);
        check(c.current->reply && c.current->reply->sequence == 18 && c.replyRow->isVisible(),
              "full width reply ignored");
        c.messages->scrollToBottom();
        QTest::qWait(50);
        capture("replies");
        QTest::keyClick(c.editor, Qt::Key_Escape);
        check(!c.current->reply && c.editor->toPlainText() == "草稿不丢失", "Esc lost the draft");
        QTest::qWait(60);
        c.messages->scrollToBottom();
        const auto quotePoint = quoteAt(17).center();
        check(viewport->rect().contains(quotePoint), "quote not visible");
        QTest::mouseClick(viewport, Qt::LeftButton, {}, quotePoint);
        QTest::qWait(200);
        check(c.messages->visualItemRect(c.messages->item(0)).intersects(viewport->rect()),
              "quote did not jump");
        capture("jump-highlight");
        QTest::mouseDClick(
            viewport, Qt::LeftButton, {},
            QPoint(viewport->width() - 5,
                   c.messageRows->hitBox(c.messages->model()->index(0, 0)).center().y()));
        check(c.current->reply && c.current->reply->sender == 42, "incoming row reply failed");
        c.current->reply.reset();
        c.updateComposer();
        c.messages->scrollToBottom();
        QTest::qWait(60);
        auto imageBox = c.messageRows->hitBox(c.messages->model()->index(15, 0));
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, imageBox.center());
        check(c.gallery && !c.current->reply, "photo double click did not open the viewer");
        c.gallery->close();
        QTest::mouseDClick(viewport, Qt::LeftButton, {},
                           QPoint(viewport->width() - 8, imageBox.center().y()));
        check(c.current->reply && c.current->reply->sequence == 16,
              "photo whitespace did not reply");
        c.current->reply.reset();
        c.updateComposer();
        c.current->history.state = qq::ui::ChatHistory::State::Ready;
        c.current->history.cursor = qq::HistoryCursor{10, 0};
        c.jumpToReply({50, 42, 1050, {}, "更早的消息"});
        check(c.pendingReplyJump && c.current->history.state == qq::ui::ChatHistory::State::Loading,
              "missing source did not load history");
        api.onHistoryDone(100, 82, {5, 0}, {});
        check(c.jumpPages == 2, "stopped looking after one page");
        api.onMessage(100, 82, 42, now - 800, "设计讨论组", "夏天", "更早的消息", false, true,
                      qq::MediaKind::NoMedia, {}, {}, false, false, 50, {}, std::nullopt, {}, 0, {},
                      {}, {}, {}, {}, {}, 1050, 0, 0, 0);
        api.onHistoryDone(100, 82, {}, {});
        check(!c.pendingReplyJump &&
                  c.messages->visualItemRect(c.messages->item(0)).intersects(viewport->rect()),
              "history jump failed");
        c.jumpToReply({999, 42, {}, {}, {}});
        check(!c.pendingReplyJump && c.hint->text().contains("未找到"),
              "missing quote silently ignored");
        int syncs = 0;
        c.picker->requestFavorites = [&] { ++syncs; };
        c.activateWindow();
        QTest::qWait(40);
        const auto local = c.smile->rect().center();
        const auto global = c.smile->mapToGlobal(local);
        if (QGuiApplication::platformName() == "xcb") {
            QCursor::setPos(c.mapToGlobal(QPoint(100, 100)));
            QTest::qWait(60);
            QCursor::setPos(global);
        } else {
            QEnterEvent enter(local, c.smile->mapTo(&c, local), global);
            QApplication::sendEvent(c.smile, &enter);
        }
        QTest::qWait(410);
        check(c.picker->isVisible() && !c.picker->docked, "hover did not open picker");
        check(c.picker->strip->count() == 3 && c.picker->grid->count() >= 190,
              "wrong pack order or missing faces");
        capture("hover");
        QTest::mouseClick(c.smile, Qt::LeftButton);
        QTest::qWait(320);
        check(c.picker->docked && c.picker->isVisible() &&
                  c.picker->x() >= c.panel->geometry().right(),
              "not docked on right");
        capture("docked");
        c.picker->search->setText("微笑");
        check(c.picker->grid->count() > 0, "face search");
        c.editor->clear();
        QTest::qWait(40);
        auto tile = c.picker->grid->visualItemRect(c.picker->grid->item(0));
        QTest::mouseClick(c.picker->grid->viewport(), Qt::LeftButton, {}, tile.center());
        check(c.editor->toPlainText().contains("微笑"), "face not inserted");
        c.submit();
        auto chosen = std::find_if(c.current->messages.begin(), c.current->messages.end(),
                                   [&](const auto &m) { return m.uiId == c.serial; });
        check(chosen != c.current->messages.end() && !chosen->faces.empty() &&
                  chosen->faces.front().id == 14,
              "face not encoded");
        c.picker->showPack(0);
        check(c.picker->grid->count() == 1, "recent face missing");
        c.picker->showPack(2);
        check(syncs == 1 && c.picker->loading, "favorites not requested on demand");
        api.onFavoriteFaces({}, "服务暂时不可用");
        check(!c.picker->loading && !c.picker->problem.isEmpty(),
              "failed request reported as empty");
        c.picker->reloadFavorites();
        api.onFavoriteFaces({}, {});
        check(c.picker->loaded && c.picker->grid->count() == 0 && c.picker->problem.isEmpty(),
              "empty favorites");
        c.picker->reloadFavorites();
        const QString keyUrl = "https://p.qpic.cn/fixture/12345678/one/0";
        api.onFavoriteFaces({keyUrl.toStdString(), keyUrl.toStdString(), "file:///tmp/ignored"},
                            {});
        check(c.picker->grid->count() == 1 && syncs == 3, "favorite list did not validate sources");
        c.picker->received(keyUrl, gif);
        c.editor->setPlainText("不应一起发送");
        c.current->attachment = "unsent.txt";
        const auto before = c.current->messages.size();
        QTest::qWait(40);
        const auto favoriteTile = c.picker->grid->visualItemRect(c.picker->grid->item(0));
        QTest::mouseClick(c.picker->grid->viewport(), Qt::LeftButton, {}, favoriteTile.center());
        check(c.current->messages.size() == before + 1 &&
                  c.movies.contains("m" + QString::number(c.serial)),
              "favorite did not send immediately");
        check(c.editor->toPlainText() == "不应一起发送" && c.current->attachment == "unsent.txt" &&
                  c.current->image.isNull(),
              "favorite altered draft");
        const auto &sentItems = c.current->messages;
        check(std::any_of(sentItems.begin(), sentItems.end(),
                          [&](const auto &msg) {
                              return msg.uiId == c.serial && msg.pending && msg.text == "[图片]" &&
                                     msg.kind == qq::MediaKind::Image;
                          }),
              "favorite leaked caption");
        c.picker->originals.remove(keyUrl);
        c.picker->pending.insert(keyUrl);
        c.picker->pick(c.picker->grid->item(0));
        check(c.current->messages.size() == before + 1, "sent before download");
        c.picker->received(keyUrl, gif);
        check(c.current->messages.size() == before + 2, "downloaded sticker did not send");
        auto delayed = c.picker->prepareFavorite();
        c.select(&c.chats.at({101, 166}));
        check(!delayed(gif), "delayed favorite sent to different chat");
        // A single direct sticker can be echoed before or after its send receipt.
        const auto initial = c.current->messages.size();
        auto sendSticker = [&] {
            auto send = c.picker->prepareFavorite();
            check(send && send(gif), "private sticker send failed");
            const auto &messages = c.current->messages;
            const auto it = std::find_if(messages.begin(), messages.end(),
                                         [&](const auto &msg) { return msg.uiId == c.serial; });
            check(it != messages.end() && it->random, "missing wire nonce");
            return std::pair(it->uiId, it->random);
        };
        auto echo = [&](quint64 seq, quint64 random, quint64 ntSeq, bool history = false,
                        quint64 sender = 12345678) {
            api.onMessage(101, 166, sender, now, "", "", "[图片]", sender == 12345678, history,
                          qq::MediaKind::Image, "https://example.invalid/image", {}, true, true,
                          seq, {}, std::nullopt, {}, 0, {}, {}, {}, {}, {}, {}, seq + 9000, random,
                          ntSeq, 0);
        };
        const auto [first, nonce1] = sendSticker();
        api.onImageSent(101, 166, first, {701, 501});
        echo(501, nonce1, 701);
        echo(501, nonce1, 701, true);
        check(c.current->messages.size() == initial + 1, "ack-first sticker duplicated");
        const auto [secondSticker, nonce2] = sendSticker();
        echo(502, nonce2, 702);
        api.onImageSent(101, 166, secondSticker, {702, 0});
        check(c.current->messages.size() == initial + 2,
              "push-first sticker duplicated or real resend lost");
        const auto [third, nonce3] = sendSticker();
        echo(503, 0, 703, true);
        api.onImageSent(101, 166, third, {703, 0});
        check(c.current->messages.size() == initial + 3, "early history not reconciled");
        const auto [fourth, nonce4] = sendSticker();
        api.onImageSent(101, 166, fourth, {704, 0});
        echo(504, 0, 704);
        echo(505, nonce4, 704, false, 101);
        check(c.current->messages.size() == initial + 5,
              "private echo or peer sticker incorrectly merged");
        c.redraw();
        check(c.messages->count() == int(initial + 5), "duplicate bubbles after redraw");

        c.select(&c.chats.at({100, 82}));
        api.onGroupStatus(100, true, 20, 42);
        check(!c.picker->prepareFavorite(), "muted favorite sent");
        api.onGroupStatus(100, false, 20, 42);
        c.setPicker(true, true);
        c.picker->showPack(0);
        check(c.picker->grid->count() == 2, "recent cloud sticker missing");
        api.onFavoriteFaces({}, {});
        check(c.picker->grid->count() == 1, "removed cloud sticker still present in recent");
        QTest::mouseClick(c.smile, Qt::LeftButton);
        check(!c.picker->isVisible(), "click did not close panel");
        api.onTemporaryPeer(333, "", "u_temp");
        check(c.chats.at({333, 166}).nicknamePending, "missing name did not trigger lookup");
        api.onMessage(333, 166, 333, now, "", "", "临时会话测试", false,
                      false, qq::MediaKind::NoMedia, {}, {}, false, false, 7, {}, std::nullopt, {},
                      0, {}, {}, {}, {}, {}, "u_temp", 77, 0, 0, 0);
        c.setFolder(3);
        auto &temp = c.chats.at({333, 166});
        check(temp.temporary && temp.uid == "u_temp" && temp.unread == 1 &&
              std::find(c.visible.begin(), c.visible.end(), &temp) != c.visible.end(),
              "temporary chat absent from private list");
        c.select(&temp);
        QTest::qWait(60);
        check(c.subtitle->text().contains("临时会话") && c.messages->count() == 1 &&
                  temp.history.state == Client::History::State::Loading,
              "temporary chat did not show message or request history");
        api.onNickname(333, "小夏");
        api.onRecent(333, 166, "QQ 333", "临时会话测试", now, 7, 0, false, false);
        QTest::qWait(60);
        check(c.title->text() == "小夏" && c.list->currentItem() &&
                  c.list->currentItem()->data(Rows::Name).toString() == "小夏" && !temp.nicknamePending,
              "nickname did not replace QQ number in both locations");
        capture("temporary");
        api.onMessage(333, 166, 333, now, "", "", "临时会话测试", false,
                      true, qq::MediaKind::NoMedia, {}, {}, false, false, 7, {}, std::nullopt, {},
                      0, {}, {}, {}, {}, {}, "u_temp", 77, 0, 0, 0);
        api.onContact(333, "好友备注", "u_temp");
        api.onTemporaryPeer(333, "旧昵称", "u_temp");
        api.onNickname(333, "迟到的昵称");
        check(!temp.temporary && temp.name == "好友备注" && temp.messages.size() == 1,
              "friend conversion lost or duplicated a temporary chat");
        api.onState(State::SignedOut, "账号已被强制下线");
        check(c.pages->currentWidget() == c.signedOut && !c.writable(), "signout not terminal");
        capture("signedout");
    }
};
int main(int argc, char **argv)
{
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent");
    QTemporaryDir home;
    if (!home.isValid())
        return 1;
    qputenv("HOME", home.path().toUtf8());
    QApplication app(argc, argv);
    try {
        ClientTest::run();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
