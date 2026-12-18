#include "media_viewer.h"
#include "controls.h"
#include <QAudioOutput>
#include <QBuffer>
#include <QMediaPlayer>
#include <QVideoWidget>
#include <QtWidgets>

namespace
{
class PhotoPane final : public QScrollArea
{
  public:
    PhotoPane(const QPixmap &pix, const QByteArray &bytes) : original(pix)
    {
        setAlignment(Qt::AlignCenter);
        setFrameShape(QFrame::NoFrame);
        setWidget(label);
        animation = makeMovie(bytes, label);
        if (animation) {
            label->setMovie(animation);
            animation->start();
        }
        scale();
    }
    void zoom(bool enabled)
    {
        actual = enabled;
        scale();
    }

  private:
    void resizeEvent(QResizeEvent *e) override
    {
        QScrollArea::resizeEvent(e);
        if (!actual)
            scale();
    }
    void scale()
    {
        const auto area = maximumViewportSize();
        if (area.isEmpty())
            return;
        const auto size =
            actual ? original.size()
                   : original.size().scaled(area.boundedTo(original.size()), Qt::KeepAspectRatio);
        if (size == displayed)
            return;
        displayed = size;
        if (animation)
            animation->setScaledSize(size);
        else
            label->setPixmap(original.scaled(size, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        label->resize(size);
    }
    QLabel *label = new QLabel;
    QPixmap original;
    QSize displayed;
    QMovie *animation = nullptr;
    bool actual = false;
};
QString timeText(qint64 ms)
{
    const auto t = qMax<qint64>(0, ms / 1000);
    return QString("%1:%2").arg(t / 60).arg(t % 60, 2, 10, QChar('0'));
}
} // namespace

MediaViewer::MediaViewer(QWidget *parent) : QDialog(parent)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setMinimumSize(420, 300);
    resize(QSize(1040, 800).boundedTo(parent->screen()->availableSize() * .88));
    setStyleSheet(R"(
        QWidget { background:#0c131c; }
        QLabel { color:#e7eef6; }
        QPushButton { color:#d3e5f6; border-radius:12px; padding:0 8px; }
        QPushButton:hover { background:#273748; }
        QSlider::groove:horizontal { height:4px; background:#33475c; }
        QSlider::sub-page:horizontal { background:#66bcfb; }
        QSlider::handle:horizontal { width:12px; margin:-4px 0; background:#d8f0ff; border-radius:6px; }
    )");
    auto outer = new QVBoxLayout(this);
    outer->setContentsMargins(4, 0, 4, 4);
    outer->setSpacing(0);
    auto top = new QHBoxLayout;
    counter = new QLabel;
    counter->setTextFormat(Qt::PlainText);
    counter->setMargin(12);
    top->addWidget(counter, 1);
    auto fullscreen = new QPushButton("全屏");
    fullscreen->setToolTip("切换全屏 (F11)");
    fullscreen->setAutoDefault(false);
    top->addWidget(fullscreen);
    connect(fullscreen, &QPushButton::clicked, this, [this] {
        if (isFullScreen())
            showNormal();
        else
            showFullScreen();
    });
    connect(new QShortcut(QKeySequence(Qt::Key_F11), this), &QShortcut::activated, fullscreen,
            &QPushButton::click);
    fullscreen->setObjectName("fullscreen");
    auto close = new Action(Action::Close, "关闭 (Esc)");
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    top->addWidget(close);
    outer->addLayout(top);
    auto body = new QHBoxLayout;
    previous = new Action(Action::Back, "上一个 (←)");
    next = new Action(Action::Next, "下一个 (→)");
    previous->setObjectName("previousMedia");
    next->setObjectName("nextMedia");
    stage = new QVBoxLayout;
    body->addWidget(previous);
    body->addLayout(stage, 1);
    body->addWidget(next);
    outer->addLayout(body, 1);
    connect(previous, &QPushButton::clicked, this, [this] {
        if (navigate)
            navigate(-1);
    });
    connect(next, &QPushButton::clicked, this, [this] {
        if (navigate)
            navigate(1);
    });
    connect(this, &QDialog::finished, this, [this] {
        if (player)
            player->stop();
    });
    // Catch arrow keys before scroll areas and seek sliders consume them.
    qApp->installEventFilter(this);
}

void MediaViewer::changeEvent(QEvent *e)
{
    QDialog::changeEvent(e);
    if (e->type() == QEvent::WindowStateChange) {
        if (auto button = findChild<QPushButton *>("fullscreen"))
            button->setText(isFullScreen() ? "退出全屏" : "全屏");
    }
}

bool MediaViewer::eventFilter(QObject *target, QEvent *e)
{
    if (isVisible() && e->type() == QEvent::KeyPress) {
        const auto widget = qobject_cast<QWidget *>(target);
        const auto key = static_cast<QKeyEvent *>(e);
        if (widget && widget->window() == this && key->modifiers() == Qt::NoModifier) {
            switch (key->key()) {
            case Qt::Key_Escape:
                if (isFullScreen())
                    showNormal();
                else
                    reject();
                return true;
            case Qt::Key_Left:
                previous->click();
                return true;
            case Qt::Key_Right:
                next->click();
                return true;
            case Qt::Key_Space:
                if (player) {
                    if (player->isPlaying())
                        player->pause();
                    else
                        player->play();
                    return true;
                }
                break;
            default:
                break;
            }
        }
    }
    return false;
}
void MediaViewer::setNavigation(int index, int count, const QString &title)
{
    previous->setEnabled(index > 0);
    next->setEnabled(index + 1 < count);
    setWindowTitle(title);
    counter->setText(QString("%1    ·    %2 / %3").arg(title).arg(index + 1).arg(count));
}
void MediaViewer::replace(QWidget *content)
{
    if (player)
        player->stop();
    player = nullptr;
    delete page;
    page = content;
    stage->addWidget(page);
}
void MediaViewer::loading(const QString &message)
{
    auto text = new QLabel(message);
    text->setAlignment(Qt::AlignCenter);
    replace(text);
}
void MediaViewer::image(const QPixmap &pix, const QByteArray &bytes)
{
    if (pix.isNull()) {
        loading("图片加载失败");
        return;
    }
    replace(new QWidget);
    auto layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto photo = new PhotoPane(pix, bytes);
    layout->addWidget(photo, 1);
    auto copy = new QAction("复制图片", photo);
    copy->setShortcut(QKeySequence::Copy);
    photo->addAction(copy);
    photo->setContextMenuPolicy(Qt::ActionsContextMenu);
    connect(copy, &QAction::triggered, photo,
            [pix, encoded = QByteArray(bytes.constData(), bytes.size())] {
                copyPicture(pix.toImage(), encoded);
                QToolTip::showText(QCursor::pos(), "图片已复制");
            });
    auto zoom = new QPushButton("查看原始尺寸");
    zoom->setCheckable(true);
    layout->addWidget(zoom, 0, Qt::AlignHCenter);
    connect(zoom, &QPushButton::toggled, photo, [photo, zoom](bool actual) {
        photo->zoom(actual);
        zoom->setText(actual ? "适应窗口" : "查看原始尺寸");
    });
}
void MediaViewer::video(const QUrl &source, const QByteArray &data)
{
    replace(new QWidget);
    auto layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto surface = new QVideoWidget(page);
    layout->addWidget(surface, 1);
    auto controls = new QHBoxLayout;
    layout->addLayout(controls);
    auto toggle = new QPushButton("暂停");
    auto seek = new QSlider(Qt::Horizontal);
    auto time = new QLabel("0:00");
    auto mute = new QPushButton("静音");
    mute->setCheckable(true);
    controls->addWidget(toggle);
    controls->addWidget(seek, 1);
    controls->addWidget(time);
    controls->addWidget(mute);
    player = new QMediaPlayer(page);
    auto audio = new QAudioOutput(player);
    player->setAudioOutput(audio);
    player->setVideoOutput(surface);
    connect(mute, &QPushButton::toggled, audio, &QAudioOutput::setMuted);
    connect(mute, &QPushButton::toggled, mute,
            [mute](bool on) { mute->setText(on ? "取消静音" : "静音"); });
    connect(player, &QMediaPlayer::playbackStateChanged, toggle, [toggle](auto state) {
        toggle->setText(state == QMediaPlayer::PlayingState ? "暂停" : "播放");
    });
    connect(player, &QMediaPlayer::errorOccurred, toggle, [toggle] {
        toggle->setEnabled(false);
        toggle->setText("视频播放失败");
    });
    connect(toggle, &QPushButton::clicked, player, [p = player] {
        if (p->isPlaying())
            p->pause();
        else
            p->play();
    });
    seek->setRange(0, 0);
    connect(player, &QMediaPlayer::durationChanged, seek,
            [seek](qint64 duration) { seek->setRange(0, int(duration)); });
    connect(player, &QMediaPlayer::positionChanged, seek, [seek, time, p = player](qint64 pos) {
        if (!seek->isSliderDown())
            seek->setValue(int(pos));
        time->setText(timeText(pos) + " / " + timeText(p->duration()));
    });
    connect(seek, &QSlider::sliderReleased, player,
            [seek, p = player] { p->setPosition(seek->value()); });
    connect(seek, &QSlider::actionTriggered, player, [seek, p = player](int) {
        if (!seek->isSliderDown())
            p->setPosition(seek->sliderPosition());
    });
    if (!data.isEmpty()) {
        auto buffer = new QBuffer(player);
        buffer->setData(data);
        buffer->open(QIODevice::ReadOnly);
        player->setSourceDevice(buffer);
    } else
        player->setSource(source);
    player->play();
}
