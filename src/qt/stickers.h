#pragma once
#include <QCache>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMovie>
#include <QPushButton>
#include <QSettings>
#include <QThreadPool>
#include <functional>

class Stickers final : public QFrame
{
  public:
    explicit Stickers(QWidget *parent);
    ~Stickers() override;
    void setAccount(quint64 id, const QString &uid);
    void showPack(int index);
    bool docked = false;
    std::function<bool(QString, int)> choose;
    std::function<void()> dismiss;
    static QString facePath(int id);
    static QString faceName(int id);

  private:
    friend struct ClientTest;
    struct Item {
        QString path, title;
        int face = -1;
    };
    struct Pack {
        QString title;
        QList<Item> items;
    };
    QList<Pack> packs;
    QStringList recent;
    std::unique_ptr<QSettings> settings;
    QLineEdit *search;
    QListWidget *grid, *strip;
    QLabel *heading, *empty;
    QPushButton *emoji, *stickers, *link;
    QCache<QString, QPixmap> thumbs{4096};
    QThreadPool pool;
    QSet<QString> pending;
    QMovie *animation = nullptr;
    QString hover;
    int pack = 1;
    void populate(const QString &path);
    void rebuild();
    void stopAnimation();
    void preview(QListWidgetItem *item);
    void pick(QListWidgetItem *item);
    void associate();
    QPixmap thumbnail(const QString &path);
    bool eventFilter(QObject *, QEvent *) override;
    void hideEvent(QHideEvent *) override;
};
