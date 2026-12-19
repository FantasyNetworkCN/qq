#include "stickers.h"
#include "controls.h"
#include <QNetworkReply>
#include <QtWidgets>

namespace
{
constexpr int Path = Qt::UserRole, Face = Qt::UserRole + 1, Name = Qt::UserRole + 2;
class Tile final : public QStyledItemDelegate
{
  public:
    std::function<QPixmap(const QString &)> image;
    explicit Tile(QListWidget *list) : QStyledItemDelegate(list)
    {
        list->setItemDelegate(this);
    }
    void paint(QPainter *p, const QStyleOptionViewItem &opt, const QModelIndex &i) const override
    {
        p->save();
        p->setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        const auto rect = opt.rect.adjusted(2, 2, -2, -2);
        const bool active = opt.state & QStyle::State_Selected;
        if (active || (opt.state & QStyle::State_MouseOver)) {
            p->setPen(Qt::NoPen);
            p->setBrush(QColor(active ? "#35526c" : "#26394d"));
            p->drawRoundedRect(rect, 8, 8);
        }
        const auto path = i.data(Path).toString();
        if (path.isEmpty()) {
            p->setPen(QColor("#e1f3ff"));
            auto font = p->font();
            font.setPixelSize(24);
            p->setFont(font);
            p->drawText(rect, Qt::AlignCenter, i.data(Qt::DisplayRole).toString());
        } else {
            auto pix = image(path);
            if (!pix.isNull()) {
                auto size = pix.size().scaled(rect.size() - QSize(6, 6), Qt::KeepAspectRatio);
                QRect target({}, size);
                target.moveCenter(rect.center());
                p->drawPixmap(target, pix);
            } else {
                p->setPen(Qt::NoPen);
                p->setBrush(QColor("#23384b"));
                p->drawRoundedRect(rect, 9, 9);
                p->setPen(QColor("#9bb6cc"));
                p->drawText(rect, Qt::AlignCenter, "…");
            }
        }
        p->restore();
    }
};
const auto emojiList =
    QStringLiteral(
        "😀 😃 😄 😁 😆 😅 😂 🤣 🥲 😊 😇 🙂 🙃 😉 😌 😍 🥰 😘 😗 😙 😚 😋 😛 😝 😜 🤪 🤨 🧐 🤓 😎 "
        "🥸 🤩 🥳 😏 😒 😞 😔 😟 😕 🙁 😣 😖 😫 😩 🥺 😢 😭 😤 😠 😡 🤬 🤯 😳 🥵 🥶 😱 😨 😰 😥 🤗 "
        "🤔 🤭 🫢 🫡 🤫 🤥 😶 😐 😑 😬 🙄 😯 😴 🤤 😪 🤧 😷 🤒 🤑 🤠 😈 👻 💀 👽 🤖 🐱 🐶 🐧 🐰 🐼 "
        "🦊 🐣 🦋 🌱 🌸 🌹 🌞 🌙 ⭐ ✨ 🔥 💧 🌈 ❤️ 🧡 💛 💚 💙 💜 🖤 🤍 💔 💕 👍 👎 👌 ✌️ 👋 👏 🙌 "
        "🤝 🙏 💪 🎉 🎁 🎂 🍰 🍎 🍔 🍜 🍺 ☕ 🎵 🎮 🚀 💡 📷 ✅ ❌ ❗ ❓")
        .split(' ');
QString stockRoot()
{
    return ":/resources/qq-faces";
}
} // namespace
QString Stickers::facePath(int id)
{
    return stockRoot() + "/" + QString::number(id) + ".png";
}
QString Stickers::faceName(int id)
{
    static const auto names = [] {
        QFile f(stockRoot() + "/names.json");
        return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object()
                                           : QJsonObject{};
    }();
    return names.value(QString::number(id)).toString("QQ " + QString::number(id));
}
Stickers::Stickers(QWidget *parent) : QFrame(parent)
{

    setObjectName("stickers");
    setAttribute(Qt::WA_StyledBackground);
    setStyleSheet(R"(
        QFrame#stickers {background:#17212b;border:1px solid #263747;border-radius:12px;}
        QFrame#stickers QPushButton {font-size:14px;min-height:34px;}
        QFrame#stickers QListWidget {background:transparent;}
        QFrame#stickers QLineEdit {font-size:13px;height:32px;min-height:32px;border-radius:16px;}
        QFrame#stickers QLabel {font-size:13px;color:#98aec3;}
    )");
    auto layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setSpacing(5);
    auto tabs = new QHBoxLayout;
    tabs->setSpacing(3);
    layout->addLayout(tabs);
    emoji = new QPushButton("Emoji");
    stickers = new QPushButton("表情");
    for (auto b : {emoji, stickers}) {
        tabs->addWidget(b, 1);
        b->setCheckable(true);
        b->setCursor(Qt::PointingHandCursor);
    }
    auto close = new Action(Action::Close, "收起表情面板");
    tabs->addWidget(close);
    connect(close, &QPushButton::clicked, this, [this] {
        if (dismiss)
            dismiss();
    });
    search = new QLineEdit;
    search->setClearButtonEnabled(true);
    search->setPlaceholderText("搜索表情或表情包");
    layout->addWidget(search);
    heading = new QLabel;
    heading->setTextFormat(Qt::PlainText);
    layout->addWidget(heading);
    grid = new QListWidget;
    strip = new QListWidget;
    for (auto list : {grid, strip}) {
        list->setViewMode(QListView::IconMode);
        list->setMovement(QListView::Static);
        list->setResizeMode(QListView::Adjust);
        list->setMouseTracking(true);
        list->setCursor(Qt::PointingHandCursor);
        list->setUniformItemSizes(true);
        list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        list->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
        list->viewport()->installEventFilter(this);
        auto delegate = new Tile(list);
        delegate->image = [this](const QString &path) { return thumbnail(path); };
    }
    grid->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    grid->setSelectionMode(QListWidget::NoSelection);
    layout->addWidget(grid, 1);
    empty = new QLabel;
    empty->setWordWrap(true);
    empty->setAlignment(Qt::AlignCenter);
    layout->addWidget(empty, 1);
    strip->setWrapping(false);
    strip->setGridSize({40, 40});
    strip->setFixedHeight(42);
    strip->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    strip->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto footer = new QHBoxLayout;
    footer->setSpacing(0);
    layout->addLayout(footer);
    footer->addWidget(strip, 1);
    refresh = new Action(Action::Refresh, "刷新我的收藏");
    footer->addWidget(refresh);
    connect(refresh, &QPushButton::clicked, this, &Stickers::reloadFavorites);
    connect(emoji, &QPushButton::clicked, this, [this] {
        cancelSelection();
        emoji->setChecked(true);
        stickers->setChecked(false);
        search->clear();
        rebuild();
    });
    connect(stickers, &QPushButton::clicked, this, [this] { showPack(pack); });
    connect(search, &QLineEdit::textChanged, this, &Stickers::rebuild);
    connect(strip, &QListWidget::itemClicked, this,
            [this](auto item) { showPack(strip->row(item)); });
    connect(grid, &QListWidget::itemClicked, this, &Stickers::pick);
    auto enter = new QShortcut(QKeySequence(Qt::Key_Return), grid);
    enter->setContext(Qt::WidgetShortcut);
    connect(enter, &QShortcut::activated, this, [this] {
        if (auto item = grid->currentItem())
            pick(item);
    });
    connect(search, &QLineEdit::returnPressed, this, [this] {
        if (grid->count() == 1)
            pick(grid->item(0));
    });
    connect(grid, &QListWidget::itemEntered, this, &Stickers::preview);
    connect(grid->verticalScrollBar(), &QScrollBar::valueChanged, this, &Stickers::stopAnimation);
    populate();
    hide();
}
void Stickers::reloadFavorites()
{
    if (loading || !requestFavorites)
        return;
    cancelSelection();
    loading = true;
    problem.clear();
    rebuild();
    requestFavorites();
}

void Stickers::setFavorites(const QStringList &urls, const QString &error)
{
    loading = false;
    problem = error;
    if (error.isEmpty()) {
        loaded = true;
        cancelSelection();
        packs[2].items.clear();
        for (const auto &key : std::as_const(failed))
            thumbs.remove(key);
        failed.clear();
        QSet<QString> valid;
        for (const auto &url : urls) {
            if (!url.startsWith("https://p.qpic.cn/") || valid.contains(url))
                continue;
            valid.insert(url);
            packs[2].items.append({url, QString("收藏表情 %1").arg(valid.size())});
        }
        recent.removeIf(
            [&](const QString &key) { return !key.startsWith(":/") && !valid.contains(key); });
    }
    if (pack != 1 || !search->text().isEmpty())
        rebuild();
}

void Stickers::populate()
{
    packs = {{"最近使用", {}}, {"QQ 黄豆", {}}, {"我的收藏", {}}};
    for (auto file : QDir(stockRoot()).entryInfoList({"*.png"}, QDir::Files)) {
        bool ok = false;
        int id = file.baseName().toInt(&ok);
        if (ok)
            packs[1].items.append({facePath(id), faceName(id), id});
    }
    std::sort(packs[1].items.begin(), packs[1].items.end(),
              [](const auto &a, const auto &b) { return a.face < b.face; });
    for (int i = 0; i < packs.size(); ++i) {
        auto item = new QListWidgetItem(i == 0 ? "◷" : i == 2 ? "♡" : "☺");
        if (i == 1)
            item->setData(Path, facePath(14));
        item->setToolTip(packs[i].title);
        item->setData(Qt::AccessibleTextRole, packs[i].title);
        item->setSizeHint({40, 40});
        strip->addItem(item);
    }
    showPack(1);
}
void Stickers::showPack(int index)
{
    if (index < 0 || index >= packs.size())
        return;
    cancelSelection();
    pack = index;
    stickers->setChecked(true);
    emoji->setChecked(false);
    strip->setCurrentRow(index);
    search->clear();
    if (index == 2 && !loaded && !loading)
        reloadFavorites();
    else
        rebuild();
}
void Stickers::rebuild()
{
    if (packs.empty())
        return;
    stopAnimation();
    grid->clear();
    const bool unicode = emoji->isChecked();
    refresh->setVisible(!unicode && pack == 2);
    refresh->setEnabled(!loading);
    strip->setVisible(!unicode);
    const auto q = search->text().trimmed();
    const int side = unicode ? 38 : pack == 1 && q.isEmpty() ? 42 : 64;
    grid->setGridSize({side, side});
    auto add = [&](const Item &v) {
        auto item = new QListWidgetItem(v.path.isEmpty() ? v.title : QString{});
        item->setSizeHint({side, side});
        item->setData(Path, v.path);
        item->setData(Face, v.face);
        item->setData(Name, v.title);
        item->setToolTip(v.title.toHtmlEscaped());
        item->setData(Qt::AccessibleTextRole, v.title);
        grid->addItem(item);
    };
    if (unicode) {
        for (auto e : emojiList)
            if (e.contains(q))
                add({{}, e});
    } else if (!q.isEmpty()) {
        for (int i = 1; i < packs.size(); ++i)
            for (auto &v : packs[i].items)
                if (v.title.contains(q, Qt::CaseInsensitive) ||
                    packs[i].title.contains(q, Qt::CaseInsensitive) ||
                    (v.face >= 0 && QString::number(v.face).contains(q)))
                    add(v);
    } else if (pack == 0) {
        QHash<QString, Item> lookup;
        for (int i = 1; i < packs.size(); ++i)
            for (auto &v : packs[i].items)
                lookup[v.path] = v;
        for (const auto &path : recent)
            if (lookup.contains(path))
                add(lookup[path]);
    } else
        for (auto &v : packs[pack].items)
            add(v);
    const auto name =
        q.isEmpty() ? (unicode ? QString("Emoji") : packs[pack].title) : QString("搜索结果");
    heading->setText("  " + name.left(22) + "  ·  " + QString::number(grid->count()));
    if (!unicode && pack == 2 && q.isEmpty()) {
        if (loading)
            heading->setText("  正在同步我的收藏…");
        else if (!problem.isEmpty())
            heading->setText("  同步失败，点击刷新重试");
    }
    grid->setVisible(grid->count());
    empty->setVisible(!grid->count());
    empty->setText(!q.isEmpty()         ? "没有匹配的表情"
                   : pack == 0          ? "最近使用的表情会显示在这里"
                   : loading            ? "正在同步…"
                   : !problem.isEmpty() ? problem
                                        : "还没有收藏的表情");
    grid->scrollToTop();
}
void Stickers::remember(const QString &key)
{
    recent.removeAll(key);
    recent.prepend(key);
    recent = recent.mid(0, 32);
    if (pack == 0 && search->text().isEmpty())
        QTimer::singleShot(0, this, &Stickers::rebuild);
}

void Stickers::pick(QListWidgetItem *item)
{
    cancelSelection();
    const auto key = item->data(Path).toString();
    if (key.startsWith("https://p.qpic.cn/")) {
        if (!prepareFavorite)
            return;
        auto send = prepareFavorite();
        if (!send)
            return;
        if (auto bytes = originals.object(key)) {
            if (send(*bytes))
                remember(key);
        } else {
            selected = key;
            sendSelected = std::move(send);
            if (failed.remove(key))
                thumbs.remove(key);
            fetch(key);
            heading->setText("  正在加载所选表情…");
        }
        return;
    }
    if (choose && choose(key.isEmpty() ? item->text() : key, item->data(Face).toInt()) &&
        !key.isEmpty())
        remember(key);
}

void Stickers::fetch(const QString &key)
{
    if (!key.startsWith("https://p.qpic.cn/") || failed.contains(key) || pending.contains(key))
        return;
    if (pending.size() >= 4)
        return;
    pending.insert(key);
    QNetworkRequest request(QUrl::fromEncoded(key.toLatin1()));
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute,
                         QNetworkRequest::AlwaysNetwork);
    request.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setTransferTimeout(12000);
    auto reply = network.get(request);
    constexpr qint64 limit = 8 * 1024 * 1024;
    reply->setReadBufferSize(limit + 1);
    connect(reply, &QNetworkReply::readyRead, reply, [reply] {
        if (reply->bytesAvailable() > limit)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, key, reply] {
        const auto bytes =
            reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray{};
        reply->deleteLater();
        received(key, bytes);
    });
}

void Stickers::received(const QString &key, const QByteArray &bytes)
{
    pending.remove(key);
    if (!selected.isEmpty() && selected != key && !pending.contains(selected))
        fetch(selected);
    QBuffer device;
    device.setData(bytes);
    device.open(QIODevice::ReadOnly);
    QImageReader reader(&device);
    const auto size = reader.size();
    const auto format = reader.format();
    QImage image;
    if (!bytes.isEmpty() && bytes.size() <= 8 * 1024 * 1024 && size.isValid() &&
        qint64(size.width()) * size.height() <= 8000000 &&
        (format == "png" || format == "gif" || format == "jpeg" || format == "webp")) {
        reader.setScaledSize(size.scaled(112, 112, Qt::KeepAspectRatio));
        image = reader.read();
    }
    if (image.isNull()) {
        failed.insert(key);
        QPixmap retry(96, 96);
        retry.fill(QColor("#243748"));
        QPainter painter(&retry);
        painter.setPen(QColor("#b5d3e7"));
        painter.drawText(retry.rect(), Qt::AlignCenter, "重试");
        painter.end();
        thumbs.insert(key, new QPixmap(retry), 36);
    } else {
        originals.insert(key, new QByteArray(bytes), qMax(1, int(bytes.size() / 1024)));
        thumbs.insert(key, new QPixmap(QPixmap::fromImage(image)),
                      qMax(1, int(image.sizeInBytes() / 1024)));
        if (hover == key)
            animate(bytes);
    }
    if (selected == key) {
        auto send = std::move(sendSelected);
        cancelSelection();
        if (image.isNull())
            heading->setText("  加载失败，点击表情重试");
        else {
            heading->setText("  " + packs[pack].title);
            if (send && send(bytes))
                remember(key);
        }
    }
    grid->viewport()->update();
}

QPixmap Stickers::thumbnail(const QString &key)
{
    if (key == hover && animation && !animation->currentPixmap().isNull())
        return animation->currentPixmap();
    if (auto pix = thumbs.object(key))
        return *pix;
    if (key.startsWith(":/"))
        return QPixmap(key);
    if (isVisible() && !failed.contains(key))
        fetch(key);
    return {};
}
void Stickers::preview(QListWidgetItem *item)
{
    stopAnimation();
    hover = item->data(Path).toString();
    if (auto bytes = originals.object(hover))
        animate(*bytes);
}
void Stickers::animate(const QByteArray &data)
{
    delete animation;
    animation = makeMovie(data, this);
    if (!animation)
        return;
    if (auto image = thumbs.object(hover))
        animation->setScaledSize(image->size());
    connect(animation, &QMovie::frameChanged, this, [this] { grid->viewport()->update(); });
    animation->start();
}
void Stickers::stopAnimation()
{
    delete animation;
    animation = nullptr;
    hover.clear();
}
void Stickers::hideEvent(QHideEvent *event)
{
    stopAnimation();
    QFrame::hideEvent(event);
}
bool Stickers::eventFilter(QObject *object, QEvent *e)
{
    if (object == strip->viewport() && e->type() == QEvent::Wheel) {
        auto wheel = static_cast<QWheelEvent *>(e);
        auto bar = strip->horizontalScrollBar();
        bar->setValue(bar->value() - wheel->angleDelta().y() - wheel->angleDelta().x());
        return true;
    }
    if (object == grid->viewport() && e->type() == QEvent::Leave)
        stopAnimation();
    return QFrame::eventFilter(object, e);
}
