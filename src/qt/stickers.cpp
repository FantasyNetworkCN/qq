#include "stickers.h"
#include "controls.h"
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
QString emojiRoot(QString path)
{
    if (QDir(path + "/nt_data/Emoji").exists())
        path += "/nt_data/Emoji";
    if (!QDir(path + "/personal_emoji/Ori").exists() && !QDir(path + "/marketface").exists())
        return {};
    return QFileInfo(path).canonicalFilePath();
}
QString stockRoot()
{
    return QCoreApplication::applicationDirPath() + "/resources/qq-faces";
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
    pool.setMaxThreadCount(2);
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
    link = new QPushButton("＋");
    link->setFixedWidth(36);
    link->setToolTip("关联本机 QQ 表情目录");
    link->setAccessibleName(link->toolTip());
    footer->addWidget(link);
    footer->addWidget(strip, 1);
    connect(link, &QPushButton::clicked, this, &Stickers::associate);
    connect(emoji, &QPushButton::clicked, this, [this] {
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
    hide();
}
Stickers::~Stickers()
{
    pool.clear();
    pool.waitForDone();
}
void Stickers::setAccount(quint64 id, const QString &uid)
{
    const auto config =
        QDir::homePath() + "/.cache/qq-login-api/stickers-" + QString::number(id) + ".ini";
    settings = std::make_unique<QSettings>(config, QSettings::IniFormat);
    recent = settings->value("recent").toStringList().mid(0, 32);
    auto dir = settings->value("source").toString();
    if (dir.isEmpty() && uid.startsWith("u_")) {
        const auto hash = QCryptographicHash::hash(uid.toUtf8(), QCryptographicHash::Md5).toHex();
        dir = QDir::homePath() + "/.config/QQ/nt_qq_" + QString::fromLatin1(hash);
    }
    populate(dir.isEmpty() ? QString{} : emojiRoot(dir));
}
void Stickers::associate()
{
    if (!settings)
        return;
    auto root = QDir::homePath() + "/.config/QQ";
    auto dirs = QDir(root).entryList({"nt_qq_*"}, QDir::Dirs | QDir::NoSymLinks);
    QString path;
    if (dirs.size() == 1 && !emojiRoot(root + "/" + dirs.first()).isEmpty()) {
        if (QMessageBox::question(
                this, "关联本机 QQ 表情",
                "检测到一个 QQ 资料目录。确认它属于当前账号并只读加载收藏和表情包？",
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;
        path = root + "/" + dirs.first();
    } else
        path = QFileDialog::getExistingDirectory(this, "选择当前账号的 nt_data/Emoji 目录", root,
                                                 QFileDialog::ShowDirsOnly |
                                                     QFileDialog::DontUseNativeDialog);
    if (path.isEmpty())
        return;
    auto dir = emojiRoot(path);
    if (dir.isEmpty()) {
        QMessageBox::information(this, "表情", "没有找到 QQ 收藏或表情包，请检查目录。");
        return;
    }
    settings->setValue("source", dir);
    populate(dir);
    showPack(2);
}
void Stickers::populate(const QString &path)
{
    packs = {{"最近使用", {}}, {"QQ 黄豆", {}}, {"我的收藏 · 本机", {}}};
    for (auto file : QDir(stockRoot()).entryInfoList({"*.png"}, QDir::Files)) {
        bool ok = false;
        int id = file.baseName().toInt(&ok);
        if (ok)
            packs[1].items.append({file.filePath(), faceName(id), id});
    }
    std::sort(packs[1].items.begin(), packs[1].items.end(),
              [](const auto &a, const auto &b) { return a.face < b.face; });
    if (!path.isEmpty()) {
        for (auto f : QDir(path + "/personal_emoji/Ori")
                          .entryInfoList({"*.gif", "*.jpg", "*.jpeg", "*.png", "*.webp"},
                                         QDir::Files | QDir::NoSymLinks, QDir::Time))
            if (f.size() > 0 && f.size() <= 8 * 1024 * 1024)
                packs[2].items.append({f.filePath(), f.baseName()});
        QDir market(path + "/marketface");
        for (auto dir : market.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks,
                                             QDir::Time)) {
            bool ok = false;
            dir.fileName().toUInt(&ok);
            if (!ok)
                continue;
            Pack group{"本机表情包 " + dir.fileName(), {}};
            QDir folder(dir.filePath());
            const auto meta = folder.entryList({"*.jtmp"}, QDir::Files | QDir::NoSymLinks);
            if (!meta.empty()) {
                QFile file(folder.filePath(meta.first()));
                if (file.open(QIODevice::ReadOnly))
                    group.title = QJsonDocument::fromJson(file.read(1024 * 1024))
                                      .object()
                                      .value("name")
                                      .toString(group.title);
            }
            QSet<QString> seen;
            for (auto f : folder.entryInfoList({"*_aio.png", "*_thu.png", "*.gif", "*.webp"},
                                               QDir::Files | QDir::NoSymLinks)) {
                auto key = f.baseName().section('_', 0, 0);
                if (seen.contains(key) || f.size() == 0 || f.size() > 8 * 1024 * 1024)
                    continue;
                group.items.append({f.filePath(), group.title});
                seen.insert(key);
            }
            if (!group.items.empty())
                packs.append(group);
        }
    }
    strip->clear();
    for (int i = 0; i < packs.size(); ++i) {
        auto item = new QListWidgetItem(i == 0 ? "◷" : i == 2 ? "♡" : "☺");
        if (i == 1)
            item->setData(Path, facePath(14));
        if (i >= 3)
            item->setData(Path, packs[i].items.first().path);
        item->setToolTip(packs[i].title.toHtmlEscaped());
        item->setSizeHint({40, 40});
        strip->addItem(item);
    }
    QSet<QString> available;
    for (const auto &group : std::as_const(packs))
        for (const auto &item : group.items)
            available.insert(item.path);
    recent.removeIf([&](const auto &key) { return !available.contains(key); });
    showPack(recent.empty() ? 1 : 0);
}
void Stickers::showPack(int index)
{
    if (index < 0 || index >= packs.size())
        return;
    pack = index;
    stickers->setChecked(true);
    emoji->setChecked(false);
    strip->setCurrentRow(index);
    search->clear();
    rebuild();
}
void Stickers::rebuild()
{
    if (packs.empty())
        return;
    stopAnimation();
    grid->clear();
    const bool unicode = emoji->isChecked();
    link->setVisible(!unicode);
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
    grid->setVisible(grid->count());
    empty->setVisible(!grid->count());
    empty->setText(!q.isEmpty() ? "没有匹配的表情"
                   : pack == 0  ? "最近使用的表情会显示在这里"
                                : "点击左下角 ＋ 关联本机 QQ 表情");
    grid->scrollToTop();
}
void Stickers::pick(QListWidgetItem *item)
{
    const auto path = item->data(Path).toString();
    if (!choose || !choose(path.isEmpty() ? item->text() : path, item->data(Face).toInt()))
        return;
    if (!path.isEmpty()) {
        recent.removeAll(path);
        recent.prepend(path);
        recent = recent.mid(0, 32);
        if (settings)
            settings->setValue("recent", recent);
        if (pack == 0 && search->text().isEmpty())
            QTimer::singleShot(0, this, &Stickers::rebuild);
    }
}
QPixmap Stickers::thumbnail(const QString &path)
{
    if (path == hover && animation && !animation->currentPixmap().isNull())
        return animation->currentPixmap();
    if (auto pix = thumbs.object(path))
        return *pix;
    if (!pending.contains(path) && pending.size() < 48) {
        pending.insert(path);
        pool.start([this, path] {
            QImageReader reader(path);
            reader.setDecideFormatFromContent(true);
            auto size = reader.size();
            QImage result;
            if (size.isValid() && qint64(size.width()) * size.height() <= 8000000) {
                reader.setScaledSize(size.scaled(112, 112, Qt::KeepAspectRatio));
                result = reader.read();
            }
            QMetaObject::invokeMethod(
                this,
                [this, path, result] {
                    pending.remove(path);
                    thumbs.insert(path, new QPixmap(QPixmap::fromImage(result)),
                                  qMax(1, int(result.sizeInBytes() / 1024)));
                    grid->viewport()->update();
                    strip->viewport()->update();
                },
                Qt::QueuedConnection);
        });
    }
    return {};
}
void Stickers::preview(QListWidgetItem *item)
{
    stopAnimation();
    hover = item->data(Path).toString();
    if (hover.isEmpty() || item->data(Face).toInt() >= 0)
        return;
    QFile f(hover);
    if (!f.open(QIODevice::ReadOnly) || f.size() > 8 * 1024 * 1024)
        return;
    QImageReader reader(&f);
    reader.setDecideFormatFromContent(true);
    const auto size = reader.size();
    if (!size.isValid() || qint64(size.width()) * size.height() > 8000000 || !f.seek(0))
        return;
    animation = makeMovie(f.readAll(), this);
    if (!animation)
        return;
    animation->setScaledSize(size.scaled(112, 112, Qt::KeepAspectRatio));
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
