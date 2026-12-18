#pragma once

#include <QDialog>
#include <functional>

class Action;
class QLabel;
class QMediaPlayer;
class QVBoxLayout;

class MediaViewer final : public QDialog
{
  public:
    explicit MediaViewer(QWidget *parent);
    std::function<void(int)> navigate;
    void setNavigation(int index, int count, const QString &title);
    void loading(const QString &message);
    void image(const QPixmap &pix, const QByteArray &bytes);
    void video(const QUrl &url, const QByteArray &bytes = {});

  protected:
    void changeEvent(QEvent *) override;
    bool eventFilter(QObject *, QEvent *) override;

  private:
    void replace(QWidget *page);
    QLabel *counter;
    Action *previous, *next;
    QWidget *page = nullptr;
    QVBoxLayout *stage;
    QMediaPlayer *player = nullptr;
};
