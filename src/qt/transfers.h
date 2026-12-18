#pragma once
#include "ui/file_downloader.h"
#include <QDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <functional>

struct Transfer {
    using State = qq::ui::FileDownloader::State;
    State state = State::Idle;
    QString name, chat, path, error, phase;
    quint64 bytes = 0, total = 0;
    double speed = 0;
    bool upload = false;
    bool active() const;
    QString status() const;
    QString action() const;
    void paint(QPainter &p, QRect area, bool detailed = false) const;
};
Q_DECLARE_METATYPE(Transfer)

QString byteCount(quint64 size);
class TransferWindow final : public QDialog
{
  public:
    explicit TransferWindow(QWidget *parent, bool chatMode = false);
    void removeTask(quint64 id);
    std::function<void(quint64)> activate;
    void updateTask(quint64 id, const Transfer &task);

  private:
    void filter();
    QListWidget *list;
    QLineEdit *search;
    QLabel *empty;
    QHash<quint64, QListWidgetItem *> rows;
    QList<QPushButton *> tabs;
    int category = 0;
    bool chatMode;
};
