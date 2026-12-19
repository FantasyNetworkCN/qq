#pragma once
#include <QListWidget>
#include <QMovie>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStyledItemDelegate>
#include <QVariantAnimation>

bool copyPicture(const QImage &image, const QByteArray &encoded = {});
QMovie *makeMovie(const QByteArray &data, QObject *parent = nullptr);

class Action final : public QPushButton
{
  public:
    enum Symbol {
        Menu,
        Search,
        Send,
        Attach,
        Down,
        Close,
        Back,
        Next,
        Refresh,
        Smile,
        Download,
        Gallery,
        More
    };
    Action(Symbol symbol, const QString &name);

  private:
    Symbol symbol;
    QVariantAnimation hover;
    void enterEvent(QEnterEvent *) override;
    void leaveEvent(QEvent *) override;
    void paintEvent(QPaintEvent *) override;
};

struct ReplyPreview {
    QString author, summary, thumbnail;
    bool media = false;
    int preferredWidth() const;
    void paint(QPainter &, QRect, const QPixmap &) const;
};
Q_DECLARE_METATYPE(ReplyPreview)

class ReplyButton final : public QPushButton
{
  public:
    void display(ReplyPreview value, QPixmap picture);

  private:
    void paintEvent(QPaintEvent *) override;
    ReplyPreview preview;
    QPixmap pix;
};

class Transcript final : public QListWidget
{
  public:
    void alignBottom();

  protected:
    void resizeEvent(QResizeEvent *event) override;
};

class Editor final : public QPlainTextEdit
{
  public:
    std::function<void()> submit;
    std::function<void(const QMimeData *)> attach;
    Editor();

  protected:
    void keyPressEvent(QKeyEvent *) override;
    void insertFromMimeData(const QMimeData *) override;
    bool canInsertFromMimeData(const QMimeData *) const override;
};

// Delegates paint only visible rows; no per-message child widgets or web view.
class Rows final : public QStyledItemDelegate
{
  public:
    enum Role {
        Id = Qt::UserRole,
        Name,
        Preview,
        Time,
        Badge,
        Pin,
        Muted,
        Avatar,
        Out,
        Sender,
        RoleBadge,
        SpecialTitle,
        Day,
        Quote,
        Media,
        Failed,
        Hit,
        Joined,
        Last,
        Draft,
        Sent,
        ImageSize,
        Animated,
        Voice,
        Video,
        Group,
        File,
        Faces
    };
    void setPlayback(quint64 id, bool loading, bool playing, qint64 position, qint64 duration);
    QRect hitBox(const QModelIndex &index) const;
    QRect quoteBox(const QModelIndex &index) const;
    void highlight(quint64 id);
    using Picture = std::function<QPixmap(const QString &)>;
    Rows(QListWidget *view, bool messages, Picture picture);
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override;
    void paint(QPainter *, const QStyleOptionViewItem &, const QModelIndex &) const override;

  private:
    struct Playback {
        quint64 id;
        bool loading, playing;
        qint64 position, duration;
    } playback{};
    void drawVoice(QPainter &, QRect, const QModelIndex &) const;
    int bubble(QPainter *, const QRect &, const QModelIndex &, QRect *hit = nullptr,
               QRect *quoteHit = nullptr) const;
    QVariantAnimation pulse;
    quint64 highlighted = 0;
    void avatar(QPainter &, QRect, const QModelIndex &) const;
    QListWidget *view;
    bool messages;
    Picture picture;
};
