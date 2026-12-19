#pragma once
#include <QCache>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMovie>
#include <QNetworkAccessManager>
#include <QPushButton>

#include <functional>

class Stickers final : public QFrame
{
  public:
    explicit Stickers(QWidget *parent);
    void setFavorites(const QStringList &urls, const QString &error);
    void reloadFavorites();
    void cancelSelection()
    {
        selected.clear();
        sendSelected = {};
    }
    std::function<void()> requestFavorites;
    using SendFavorite = std::function<bool(const QByteArray &)>;
    std::function<SendFavorite()> prepareFavorite;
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
    QNetworkAccessManager network;
    QCache<QString, QByteArray> originals{12 * 1024};
    QSet<QString> failed;
    bool loaded = false, loading = false;
    QString problem, selected;
    SendFavorite sendSelected;
    QLineEdit *search;
    QListWidget *grid, *strip;
    QLabel *heading, *empty;
    QPushButton *emoji, *stickers, *refresh;
    QCache<QString, QPixmap> thumbs{4096};
    QSet<QString> pending;
    QMovie *animation = nullptr;
    QString hover;
    int pack = 1;
    void populate();
    void rebuild();
    void stopAnimation();
    void preview(QListWidgetItem *item);
    void pick(QListWidgetItem *item);
    void remember(const QString &key);
    void fetch(const QString &key);
    void received(const QString &key, const QByteArray &bytes);
    void animate(const QByteArray &data);
    QPixmap thumbnail(const QString &path);
    bool eventFilter(QObject *, QEvent *) override;
    void hideEvent(QHideEvent *) override;
};
