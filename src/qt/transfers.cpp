#include "transfers.h"
#include "controls.h"
#include <QtWidgets>

QString byteCount(quint64 bytes)
{
    static const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double amount = bytes;
    int unit = 0;
    while (amount >= 1024 && unit < 4) {
        amount /= 1024;
        ++unit;
    }
    return QString::number(amount, 'f', unit && amount < 100 ? 1 : 0) + " " + units[unit];
}
bool Transfer::active() const
{
    return state == State::Queued || state == State::Downloading || state == State::Cancelling;
}
QString Transfer::status() const
{
    const auto size = total ? byteCount(total) : QString("大小未知");
    switch (state) {
    case State::Idle:
        return size + "  ·  点击下载";
    case State::Queued:
        return phase.isEmpty() ? "等待下载…" : phase;
    case State::Cancelling:
        return "正在取消…";
    case State::Cancelled:
        return "已取消  ·  点击重试";
    case State::Failed:
        return (upload ? QString("发送失败") : QString("下载失败")) + "  ·  " + error;
    case State::Completed:
        return (upload ? QString("已发送") : QString("已下载")) + "  ·  " +
               byteCount(total ? total : bytes);
    case State::Downloading: {
        auto text = byteCount(bytes);
        if (total)
            text += " / " + size;
        if (speed > 0)
            text += "  ·  " + byteCount(quint64(speed)) + "/s";
        return text;
    }
    }
    return {};
}
QString Transfer::action() const
{
    if (state == State::Completed)
        return "复制文件";
    if (upload)
        return state == State::Failed ? "重新准备" : "上传中";
    if (state == State::Cancelling)
        return "取消中";
    if (active())
        return "取消下载";
    return state == State::Idle ? "下载" : "重试";
}
void Transfer::paint(QPainter &p, QRect area, bool detailed) const
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.translate(area.topLeft());
    const QColor accent("#63bafa"), secondary("#b1c8da");
    auto ext = QFileInfo(name).suffix().toUpper().left(4);
    const bool done = state == State::Completed;
    QColor bg("#3896d5");
    if (done) {
        if (ext == "PDF")
            bg = QColor("#d35c60");
        else if (ext.startsWith("XLS") || ext == "CSV")
            bg = QColor("#41a47e");
        else if (ext == "ZIP" || ext == "RAR" || ext == "7Z")
            bg = QColor("#ab79cd");
    }
    p.setPen(Qt::NoPen);
    p.setBrush(bg);
    p.drawEllipse(QPoint(22, 22), 22, 22);
    p.setPen(QPen(Qt::white, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    if (active()) {
        const auto arc = total ? qBound(5, qRound(360. * bytes / total), 360) : 90;
        p.drawArc(3, 3, 38, 38, 90 * 16, -arc * 16);
        if (!upload) {
            p.drawLine(16, 16, 28, 28);
            p.drawLine(16, 28, 28, 16);
        }
    }
    if (done) {
        auto font = p.font();
        font.setPixelSize(12);
        font.setBold(true);
        p.setFont(font);
        p.drawText(QRect(2, 2, 40, 40), Qt::AlignCenter, ext.isEmpty() ? "FILE" : ext);
    } else if (state == State::Failed || state == State::Cancelled) {
        p.drawArc(13, 13, 18, 18, 55 * 16, 295 * 16);
        p.drawLine(28, 13, 27, 20);
        p.drawLine(27, 20, 21, 18);
    } else if (!active() || upload) {
        p.save();
        p.translate(22, 22);
        if (upload)
            p.rotate(180);
        p.drawLine(0, -10, 0, 8);
        p.drawPolyline(QPolygon{{-7, 1}, {0, 8}, {7, 1}});
        p.restore();
    }
    auto font = p.font();
    font.setPixelSize(15);
    font.setBold(true);
    p.setFont(font);
    p.setPen(QColor("#f4f8fc"));
    const int width = area.width() - 56 - (detailed ? 86 : 0);
    p.drawText(55, 16, p.fontMetrics().elidedText(name, Qt::ElideMiddle, width));
    font.setPixelSize(13);
    font.setBold(false);
    p.setFont(font);
    p.setPen(state == State::Failed ? QColor("#ffaba9") : secondary);
    p.drawText(55, 37, p.fontMetrics().elidedText(status(), Qt::ElideRight, width));
    if (detailed) {
        p.setPen(accent);
        p.drawText(QRect(area.width() - 84, 0, 84, 44), Qt::AlignRight | Qt::AlignVCenter,
                   action());
        p.setPen(QColor("#91a8bb"));
        p.drawText(55, 56,
                   p.fontMetrics().elidedText(chat + (path.isEmpty() ? "" : "  ·  " + path),
                                              Qt::ElideMiddle, area.width() - 58));
    }
    p.restore();
}
namespace
{
class TaskRow final : public QStyledItemDelegate
{
  public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        return {300, 80};
    }
    void paint(QPainter *p, const QStyleOptionViewItem &opt, const QModelIndex &i) const override
    {
        if (opt.state & (QStyle::State_MouseOver | QStyle::State_Selected))
            p->fillRect(opt.rect, QColor("#233446"));
        i.data(Qt::UserRole + 1)
            .value<Transfer>()
            .paint(*p, opt.rect.adjusted(16, 10, -16, -10), true);
    }
};
} // namespace
TransferWindow::TransferWindow(QWidget *parent, bool chatMode) : QDialog(parent), chatMode(chatMode)
{
    setWindowTitle("文件传输");
    resize(530, 560);
    setMinimumSize(410, 340);
    auto layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 8, 12, 12);
    auto top = new QHBoxLayout;
    layout->addLayout(top);
    auto title = new QLabel(chatMode ? "会话文件" : "文件传输");
    title->setObjectName("heading");
    top->addWidget(title, 1);
    auto close = new Action(Action::Close, "关闭 (Esc)");
    top->addWidget(close);
    connect(close, &QPushButton::clicked, this, &QDialog::hide);
    search = new QLineEdit;
    search->setPlaceholderText(chatMode ? "搜索已加载的文件" : "搜索文件名或会话");
    search->setClearButtonEnabled(true);
    layout->addWidget(search);
    auto filters = new QHBoxLayout;
    layout->addLayout(filters);
    for (auto text : {"全部", "进行中", "已完成", "未完成"}) {
        auto tab = new QPushButton(text);
        tab->setCheckable(true);
        tab->setAutoDefault(false);
        filters->addWidget(tab);
        connect(tab, &QPushButton::clicked, this, [this, n = int(tabs.size())] {
            category = n;
            filter();
        });
        tabs.append(tab);
    }
    list = new QListWidget;
    list->setMouseTracking(true);
    list->setItemDelegate(new TaskRow(list));
    list->setVerticalScrollMode(QListView::ScrollPerPixel);
    layout->addWidget(list, 1);
    empty = new QLabel;
    empty->setObjectName("muted");
    empty->setAlignment(Qt::AlignCenter);
    layout->addWidget(empty, 1);
    auto folder = new QPushButton("复制下载目录");
    folder->setAutoDefault(false);
    layout->addWidget(folder);
    connect(folder, &QPushButton::clicked, this, [this, folder] {
        QApplication::clipboard()->setText(
            QString::fromStdString(qq::ui::FileDownloader::downloadDirectory().string()));
        folder->setText("已复制下载目录");
        QTimer::singleShot(1500, folder, [folder] { folder->setText("复制下载目录"); });
    });
    connect(search, &QLineEdit::textChanged, this, &TransferWindow::filter);
    auto run = [this](QListWidgetItem *item) {
        if (activate && item)
            activate(item->data(Qt::UserRole).toULongLong());
    };
    connect(list, &QListWidget::itemClicked, this, run);
    auto enter = new QShortcut(QKeySequence(Qt::Key_Return), list);
    enter->setContext(Qt::WidgetShortcut);
    connect(enter, &QShortcut::activated, list, [this, run] { run(list->currentItem()); });
    filter();
}
void TransferWindow::removeTask(quint64 id)
{
    delete rows.take(id);
    filter();
}
void TransferWindow::updateTask(quint64 id, const Transfer &task)
{
    auto &row = rows[id];
    if (!row) {
        row = new QListWidgetItem;
        row->setData(Qt::UserRole, id);
        list->insertItem(0, row);
    }
    row->setData(Qt::UserRole + 1, QVariant::fromValue(task));
    row->setData(Qt::AccessibleTextRole, task.name + " " + task.status() + " " + task.action());
    row->setToolTip((task.name + "\n" + task.status() + "\n" + task.path).toHtmlEscaped());
    if (!category && search->text().isEmpty()) {
        empty->hide();
        list->show();
        row->setHidden(false);
    } else
        filter();
}
void TransferWindow::filter()
{
    for (int i = 0; i < tabs.size(); ++i)
        tabs[i]->setChecked(category == i);
    int count = 0;
    const auto key = search->text().trimmed();
    for (auto row : rows) {
        const auto task = row->data(Qt::UserRole + 1).value<Transfer>();
        const int type = task.active() ? 1 : task.state == Transfer::State::Completed ? 2 : 3;
        bool show =
            (!category || category == type) && (task.name.contains(key, Qt::CaseInsensitive) ||
                                                task.chat.contains(key, Qt::CaseInsensitive));
        row->setHidden(!show);
        if (show)
            ++count;
    }
    empty->setText(rows.empty() ? (chatMode ? "已加载的消息中暂无文件" : "本次登录还没有文件传输")
                                : "没有符合条件的文件");
    list->setVisible(count > 0);
    empty->setVisible(!count);
}
