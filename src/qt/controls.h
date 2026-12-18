#pragma once
#include <QListWidget>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStyledItemDelegate>
#include <QVariantAnimation>

class Action final : public QPushButton
{
  public:
    enum Symbol { Menu, Search, Send, Attach, Down, Close, Back, Next, Refresh, Smile };
    Action(Symbol symbol, const QString &name);

  private:
    Symbol symbol;
    QVariantAnimation hover;
    void enterEvent(QEnterEvent *) override;
    void leaveEvent(QEvent *) override;
    void paintEvent(QPaintEvent *) override;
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
        Day,
        Quote,
        Media,
        Failed,
        Hit,
        Joined,
        Last,
        Draft,
        Caption
    };
    using Picture = std::function<QPixmap(const QString &)>;
    Rows(QListWidget *view, bool messages, Picture picture);
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override;
    void paint(QPainter *, const QStyleOptionViewItem &, const QModelIndex &) const override;

  private:
    int bubble(QPainter *, const QRect &, const QModelIndex &) const;
    void avatar(QPainter &, QRect, const QModelIndex &) const;
    QListWidget *view;
    bool messages;
    Picture picture;
};
