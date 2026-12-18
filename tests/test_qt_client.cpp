#include "qt/client.h"
#include <QApplication>
#include <QScrollBar>
#include <QDialog>
#include <QFile>
#include <QVideoWidget>
#include <QTest>
#include <iostream>
#include <stdexcept>

struct ClientTest {
    static void check(bool ok, const char *message)
    {
        if (!ok)
            throw std::runtime_error(message);
    }
    static void run()
    {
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
        c.editor->setPlainText("保留这份草稿");
        api.onGroupStatus(102, true, 378, 101);
        check(c.lock->isVisible() && !c.composer->isVisible(), "mute ignored");
        c.submit();
        check(!c.editor->toPlainText().isEmpty(), "mute lost draft");
        QTest::qWait(80);
        capture("chat");
        api.onGroupRole(102, 12345678, "", "", 2);
        check(c.writable(), "admin blocked");
        api.onGroupRole(102, 12345678, "", "", 0);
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
        // Optional fixture for headless playback checks with a local video.
        if (qEnvironmentVariableIsSet("QQ_TEST_VIDEO")) {
            QFile clip(qEnvironmentVariable("QQ_TEST_VIDEO"));
            check(clip.open(QIODevice::ReadOnly), "cannot open video fixture");
            c.showVideo({}, clip.readAll());
            auto player = c.video->findChild<QMediaPlayer *>();
            check(player && c.video->findChild<QVideoWidget *>(), "missing Qt video output");
            for (int n = 0; n < 100 && !player->hasVideo(); ++n)
                QTest::qWait(30);
            check(player->hasVideo() && player->error() == QMediaPlayer::NoError,
                  "video stream did not load");
        }
        api.onState(State::SignedOut, "账号已被强制下线");
        check(c.pages->currentWidget() == c.signedOut && !c.writable(), "signout not terminal");
        capture("signedout");
    }
};
int main(int argc, char **argv)
{
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent");
    QApplication app(argc, argv);
    try {
        ClientTest::run();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
