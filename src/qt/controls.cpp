#include "controls.h"
#include "stickers.h"
#include "transfers.h"
#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QKeyEvent>
#include <QMimeData>
#include <QPainterPath>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextLayout>
#include <QTimer>

namespace
{
const QColor ink("#f2f6fa"), muted("#99afc3"), blue("#62bcff");
QFont fontAt(int px, bool bold = false)
{
    QFont f;
    f.setPixelSize(px);
    f.setBold(bold);
    return f;
}
} // namespace

bool copyPicture(const QImage &image, const QByteArray &encoded)
{
    if (image.isNull())
        return false;
    auto data = new QMimeData;
    if (encoded.startsWith("GIF8"))
        data->setData("image/gif", encoded);
    if (encoded.startsWith("RIFF") && encoded.mid(8, 4) == "WEBP")
        data->setData("image/webp", encoded);
    data->setImageData(image);
    QApplication::clipboard()->setMimeData(data);
    return true;
}

QMovie *makeMovie(const QByteArray &data, QObject *parent)
{
    if (!data.startsWith("GIF8") && !(data.startsWith("RIFF") && data.mid(8, 4) == "WEBP"))
        return nullptr;
    auto buffer = new QBuffer;
    // The loader releases its raw storage when this event finishes.
    buffer->setData(QByteArray(data.constData(), data.size()));
    buffer->open(QIODevice::ReadOnly);
    auto movie = new QMovie(buffer, {}, parent);
    buffer->setParent(movie);
    movie->setCacheMode(QMovie::CacheNone);
    if (!movie->isValid() || movie->frameCount() == 1) {
        delete movie;
        return nullptr;
    }
    return movie;
}

Action::Action(Symbol icon, const QString &name) : symbol(icon)
{
    setAccessibleName(name);
    setToolTip(name);
    setCursor(Qt::PointingHandCursor);
    setFixedSize(44, 44);
    hover.setDuration(145);
    hover.setStartValue(0.0);
    hover.setEndValue(1.0);
    hover.setEasingCurve(QEasingCurve::OutCubic);
    connect(&hover, &QVariantAnimation::valueChanged, this, [this] { update(); });
}
void Action::enterEvent(QEnterEvent *e)
{
    QPushButton::enterEvent(e);
    hover.setDirection(QAbstractAnimation::Forward);
    hover.start();
}
void Action::leaveEvent(QEvent *e)
{
    QPushButton::leaveEvent(e);
    hover.setDirection(QAbstractAnimation::Backward);
    hover.start();
}
void Action::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.translate(width() / 2, height() / 2);
    const auto t = hover.currentValue().toDouble();
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(136, 190, 232, isDown() ? 64 : hasFocus() ? 44 : int(30 * t)));
    p.drawEllipse(QPoint(0, 0), 19, 19);
    const auto color = !isEnabled() ? QColor("#52687c")
                       : symbol == Send || property("transferring").toBool() || t > .45 ? blue
                                                                                        : muted;
    p.setPen(QPen(color, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    const auto scale = isDown() ? .87 : 1.0 + .09 * t;
    p.scale(scale, scale);
    switch (symbol) {
    case Menu:
        for (int y : {-6, 0, 6})
            p.drawLine(-9, y, 9, y);
        break;
    case Search:
        p.drawEllipse(QPoint(-2, -2), 7, 7);
        p.drawLine(3, 3, 9, 9);
        break;
    case Send: {
        p.translate(t, -t);
        p.setBrush(color);
        p.setPen(Qt::NoPen);
        p.drawPolygon(QPolygonF{{-10, -10}, {12, 0}, {-10, 10}, {-8, 2}, {4, 0}, {-8, -2}});
        break;
    }
    case Attach: {
        p.rotate(42 + 10 * t);
        QPainterPath path;
        path.moveTo(-7, -5);
        path.lineTo(-7, 5);
        path.cubicTo(-7, 14, 7, 14, 7, 5);
        path.lineTo(7, -7);
        path.cubicTo(7, -13, -2, -13, -2, -7);
        path.lineTo(-2, 5);
        path.cubicTo(-2, 8, 3, 8, 3, 5);
        path.lineTo(3, -5);
        p.drawPath(path);
        break;
    }
    case Down:
    case Back:
    case Next:
        if (symbol != Down)
            p.rotate(symbol == Back ? 90 : -90);
        p.drawLine(-7, -3, 0, 4);
        p.drawLine(0, 4, 7, -3);
        break;
    case Close:
        p.rotate(12 * t);
        p.drawLine(-6, -6, 6, 6);
        p.drawLine(-6, 6, 6, -6);
        break;
    case Refresh:
        p.rotate(75 * t);
        p.drawArc(-8, -8, 16, 16, 0, 290 * 16);
        p.drawLine(8, 0, 8, -6);
        p.drawLine(8, 0, 2, 0);
        break;
    case Download:
        p.translate(0, 2 * t);
        p.drawLine(0, -10, 0, 4);
        p.drawPolyline(QPolygon{{-6, -2}, {0, 4}, {6, -2}});
        p.drawPolyline(QPolygon{{-9, 5}, {-9, 9}, {9, 9}, {9, 5}});
        break;
    case Gallery:
        p.drawRoundedRect(-9, -8, 18, 16, 3, 3);
        p.drawEllipse(QPoint(4, -3), 1, 1);
        p.drawPolyline(QPolygon{{-8, 5}, {-3, -1}, {2, 4}, {5, 1}, {9, 5}});
        break;
    case More:
        p.setBrush(color);
        p.setPen(Qt::NoPen);
        for (int y : {-6, 0, 6})
            p.drawEllipse(QPoint(0, y), 2, 2);
        break;
    case Smile:
        p.drawEllipse(QPoint(), 10, 10);
        p.drawPoint(-3, -3);
        p.drawPoint(3, -3);
        p.drawArc(-5, -5, 10, 10, 210 * 16, 120 * 16);
        break;
    }
}

int ReplyPreview::preferredWidth() const
{
    const auto authorWidth = QFontMetrics(fontAt(13, true)).horizontalAdvance(author);
    const auto textWidth = QFontMetrics(fontAt(13)).horizontalAdvance(summary);
    return qMax(76, qMax(authorWidth, textWidth) + 18 + (thumbnail.isEmpty() ? 0 : 39));
}

void ReplyPreview::paint(QPainter &p, QRect area, const QPixmap &pix) const
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    QPainterPath clip;
    clip.addRoundedRect(area, 5, 5);
    p.setClipPath(clip, Qt::IntersectClip);
    p.fillRect(area, QColor(107, 185, 245, 34));
    p.fillRect(area.x(), area.y(), 3, area.height(), blue);
    int left = area.x() + 10;
    if (!thumbnail.isEmpty()) {
        QRect target(left, area.center().y() - 15, 32, 32);
        p.save();
        QPainterPath frame;
        frame.addRoundedRect(target, 4, 4);
        p.setClipPath(frame, Qt::IntersectClip);
        if (pix.isNull())
            p.fillRect(target, QColor("#406282"));
        else {
            const int side = qMin(pix.width(), pix.height());
            p.drawPixmap(target, pix,
                         QRect((pix.width() - side) / 2, (pix.height() - side) / 2, side, side));
        }
        p.restore();
        left += 39;
    }
    const int width = qMax(0, area.right() - left - 6);
    p.setPen(QColor("#8cd2ff"));
    p.setFont(fontAt(13, true));
    p.drawText(left, area.y() + 16, p.fontMetrics().elidedText(author, Qt::ElideRight, width));
    p.setFont(fontAt(13));
    p.setPen(media ? blue : ink);
    p.drawText(left, area.y() + 34, p.fontMetrics().elidedText(summary, Qt::ElideRight, width));
    p.restore();
}

void ReplyButton::display(ReplyPreview value, QPixmap picture)
{
    preview = std::move(value);
    pix = std::move(picture);
    setAccessibleName("回复 " + preview.author + "：" + preview.summary);
    update();
}
void ReplyButton::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(blue, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPolyline(QPolygon{{23, 13}, {16, 20}, {23, 27}});
    QPainterPath arrow;
    arrow.moveTo(16, 20);
    arrow.cubicTo(29, 20, 34, 21, 34, 32);
    p.drawPath(arrow);
    preview.paint(p, QRect(46, 5, width() - 48, 42), pix);
}

void Rows::highlight(quint64 id)
{
    pulse.stop();
    highlighted = id;
    if (id)
        pulse.start();
    view->viewport()->update();
}

void Transcript::alignBottom()
{
    const int available = contentsRect().height();
    int used = 0;
    for (int n = 0; n < count() && used < available; ++n)
        used += sizeHintForRow(n);
    const int top = qMax(0, available - used - 10);
    if (viewportMargins().top() != top || viewportMargins().bottom() != 10)
        setViewportMargins(0, top, 0, 10);
}
void Transcript::resizeEvent(QResizeEvent *event)
{
    QListWidget::resizeEvent(event);
    QTimer::singleShot(0, this, &Transcript::alignBottom);
}

Editor::Editor()
{
    setPlaceholderText("输入消息…");
    setTabChangesFocus(true);
    setFixedHeight(44);
    setObjectName("editor");
    setAcceptDrops(true);
    connect(document()->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged, this,
            [this](QSizeF) {
                int lines = 0;
                for (auto block = document()->begin(); block.isValid() && lines < 7;
                     block = block.next())
                    lines += qMax(1, block.lineCount());
                setFixedHeight(qBound(44, lines * fontMetrics().lineSpacing() + 22, 142));
            });
}
void Editor::keyPressEvent(QKeyEvent *e)
{
    if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && !e->modifiers()) {
        if (submit)
            submit();
        return;
    }
    QPlainTextEdit::keyPressEvent(e);
}
bool Editor::canInsertFromMimeData(const QMimeData *data) const
{
    return data->hasImage() || data->hasUrls() || QPlainTextEdit::canInsertFromMimeData(data);
}
void Editor::insertFromMimeData(const QMimeData *data)
{
    if (attach && (data->hasImage() || (data->hasUrls() && !data->urls().empty() &&
                                        data->urls().first().isLocalFile())))
        attach(data);
    else
        QPlainTextEdit::insertFromMimeData(data);
}

Rows::Rows(QListWidget *v, bool history, Picture fetch)
    : QStyledItemDelegate(v), view(v), messages(history), picture(std::move(fetch))
{
    pulse.setDuration(1350);
    pulse.setStartValue(0.0);
    pulse.setKeyValueAt(.10, 1.0);
    pulse.setKeyValueAt(.40, 1.0);
    pulse.setEndValue(0.0);
    connect(&pulse, &QVariantAnimation::valueChanged, this, [this] { view->viewport()->update(); });
    v->setItemDelegate(this);
    v->setMouseTracking(true);
    v->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    v->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    v->verticalScrollBar()->setSingleStep(38);
    v->setResizeMode(QListView::Adjust);
}
void Rows::avatar(QPainter &p, QRect box, const QModelIndex &i) const
{
    auto pix = picture(i.data(Avatar).toString());
    const auto name = i.data(Name).toString();
    p.save();
    QPainterPath clip;
    clip.addEllipse(box);
    p.setClipPath(clip, Qt::IntersectClip);
    if (!pix.isNull())
        p.drawPixmap(box, pix);
    else {
        const QColor colors[] = {0x407caf, 0x4a8879, 0x8a64ac, 0xb05673, 0x566caf, 0x9e7247};
        p.fillRect(box, colors[qHash(name) % 6]);
        p.setFont(fontAt(17, true));
        p.setPen(ink);
        p.drawText(box, Qt::AlignCenter, name.left(1).toUpper());
    }
    p.restore();
}
QSize Rows::sizeHint(const QStyleOptionViewItem &, const QModelIndex &i) const
{
    const int w = view->viewport()->width();
    return {w, messages ? bubble(nullptr, {0, 0, w, 0}, i) : 62};
}
void Rows::paint(QPainter *p, const QStyleOptionViewItem &opt, const QModelIndex &i) const
{
    p->save();
    p->setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    p->setClipRect(opt.rect);
    p->translate(opt.rect.topLeft());
    const int w = opt.rect.width();
    if (messages) {
        bubble(p, {0, 0, w, 0}, i);
        p->restore();
        return;
    }
    const bool active = opt.state & QStyle::State_Selected;
    if (active || (opt.state & QStyle::State_MouseOver))
        p->fillRect(0, 0, w, 62, active ? QColor("#2b5278") : QColor("#202e3c"));
    avatar(*p, {10, 8, 46, 46}, i);
    auto line = [&](QString text, int y, int right, QFont f, QColor color, int left = 67) {
        p->setFont(f);
        p->setPen(color);
        p->drawText(
            left, y,
            p->fontMetrics().elidedText(text.simplified(), Qt::ElideRight, qMax(0, right - left)));
    };
    auto date = i.data(Time).toString();
    const QColor secondary = active ? QColor("#dfedff") : muted;
    p->setFont(fontAt(12));
    p->setPen(secondary);
    int right = w - 12 - p->fontMetrics().horizontalAdvance(date);
    p->drawText(right, 23, date);
    const bool group = i.data(Group).toBool();
    if (group) {
        p->save();
        p->setPen(Qt::NoPen);
        p->setBrush(ink);
        p->drawEllipse(QPointF(73, 15), 2.6, 2.6);
        p->drawEllipse(QPointF(79, 16), 2.1, 2.1);
        p->drawRoundedRect(68, 19, 10, 5, 2, 2);
        p->drawRoundedRect(79, 20, 4, 4, 1, 1);
        p->restore();
    }
    line(i.data(Name).toString(), 24, right - 7, fontAt(14, true), ink, group ? 88 : 67);
    right = w - 12;
    if (int n = i.data(Badge).toInt()) {
        const auto text = n > 999 ? QString("999+") : QString::number(n);
        const int bw = qMax(20, p->fontMetrics().horizontalAdvance(text) + 11);
        p->setPen(Qt::NoPen);
        p->setBrush(i.data(Muted).toBool() ? QColor("#54697b") : QColor("#338fcb"));
        p->drawRoundedRect(right - bw, 33, bw, 20, 10, 10);
        p->setPen(Qt::white);
        p->drawText(QRect{right - bw, 33, bw, 20}, Qt::AlignCenter, text);
        right -= bw + 6;
    } else if (i.data(Pin).toBool()) {
        p->save();
        p->translate(right - 7, 43);
        p->rotate(35);
        p->setPen(QPen(secondary, 1.6));
        p->drawLine(0, 1, 0, 7);
        p->setBrush(secondary);
        p->drawPolygon(QPolygon{{-3, -6}, {3, -6}, {2, -1}, {5, 1}, {-5, 1}, {-2, -1}});
        p->restore();
        right -= 20;
    }
    line(i.data(Preview).toString(), 48, right, fontAt(14),
         i.data(Draft).toBool() ? QColor("#ffa292") : secondary);
    p->restore();
}

void Rows::setPlayback(quint64 id, bool loading, bool playing, qint64 position, qint64 duration)
{
    playback = {id, loading, playing, position, duration};
    view->viewport()->update();
}

static QString clockText(qint64 seconds)
{
    return QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

void Rows::drawVoice(QPainter &p, QRect rect, const QModelIndex &i) const
{
    const bool active = playback.id && playback.id == i.data(Id).toULongLong();
    const auto ms =
        active && playback.duration > 0 ? playback.duration : i.data(Voice).toLongLong() * 1000;
    const auto elapsed = active ? playback.position : 0;
    const auto center = rect.topLeft() + QPoint(19, 20);
    p.save();
    p.setPen(Qt::NoPen);
    p.setBrush(blue);
    p.drawEllipse(center, 18, 18);
    p.setBrush(QColor("#16324b"));
    if (active && playback.loading) {
        for (int x : {-6, 0, 6})
            p.drawEllipse(center + QPoint(x, 0), 2, 2);
    } else if (active && playback.playing) {
        for (int x : {-5, 2})
            p.drawRoundedRect(center.x() + x, center.y() - 7, 4, 14, 1, 1);
    } else {
        p.drawPolygon(
            QPolygon{center + QPoint(-4, -7), center + QPoint(7, 0), center + QPoint(-4, 7)});
    }
    const int left = rect.left() + 48, span = rect.width() - 52;
    const qreal done = ms > 0 ? qBound(0., double(elapsed) / ms, 1.) : 0.;
    p.setBrush(QColor("#688ca9"));
    p.drawRoundedRect(left, rect.top() + 9, span, 4, 2, 2);
    p.setBrush(blue);
    if (done > 0)
        p.drawRoundedRect(left, rect.top() + 9, qRound(done * span), 4, 2, 2);
    p.drawEllipse(QPoint(left + qRound(done * span), rect.top() + 11), 4, 4);
    p.setFont(fontAt(12));
    p.setPen(ink);
    QString label = ms ? clockText((ms + 999) / 1000) : QStringLiteral("语音");
    if (active && playback.loading)
        label = QStringLiteral("加载中…");
    else if (active && elapsed)
        label.prepend(clockText(elapsed / 1000) + " / ");
    p.drawText(left, rect.top() + 34, label);
    p.restore();
}

int Rows::bubble(QPainter *p, const QRect &r, const QModelIndex &i, QRect *hit,
                 QRect *quoteHit) const
{
    const bool out = i.data(Out).toBool(), joined = i.data(Joined).toBool();
    const auto text = i.data(Preview).toString(), day = i.data(Day).toString();
    const auto name = i.data(Sender).toString();
    const auto role = i.data(RoleBadge).toString();
    const auto title = i.data(SpecialTitle).toString();
    const auto tagFont = fontAt(12, true);
    const QFontMetrics tagMetrics(tagFont);
    const int roleWidth = role.isEmpty() ? 0 : tagMetrics.horizontalAdvance(role) + 12;
    const int titleWidth = title.isEmpty() ? 0 : qMin(116, tagMetrics.horizontalAdvance(title) + 12);
    const int tagsWidth = (roleWidth ? roleWidth + 6 : 0) + (titleWidth ? titleWidth + 6 : 0);
    const auto quote = i.data(Quote).value<ReplyPreview>();
    const bool quoted = i.data(Quote).isValid();
    const auto media = i.data(Media).toString(), stamp = i.data(Time).toString();
    const bool voice = i.data(Voice).isValid();
    const bool video = i.data(Video).toBool();
    const bool file = i.data(File).isValid();
    const bool photo = !media.isEmpty() && text.isEmpty() && name.isEmpty() && !quoted;
    const int limit = qBound(128, r.width() - 112, 430);
    const QFont normal = fontAt(15), small = fontAt(12), bold = fontAt(14, true);
    const bool sent = i.data(Sent).toBool();
    const int tw = QFontMetrics(small).horizontalAdvance(stamp) + 10 + (sent ? 16 : 0);
    // Use the same shaped lines for both the delegate's size hint and paint.
    QString body = text;
    body.replace("\r\n", "\n").replace('\n', QChar::LineSeparator);
    QTextLayout layout(body, normal, view->viewport());
    QTextOption option;
    option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    layout.setTextOption(option);
    qreal textHeight = 0, widest = 0, last = 0;
    if (!text.isEmpty()) {
        layout.beginLayout();
        for (;;) {
            auto line = layout.createLine();
            if (!line.isValid())
                break;
            line.setLineWidth(limit - 24);
            line.setPosition({0, textHeight});
            textHeight += line.height();
            last = line.naturalTextWidth();
            widest = qMax(widest, last);
        }
        layout.endLayout();
    }
    QSize imageSize;
    if (!media.isEmpty()) {
        const auto src = i.data(ImageSize).toSize();
        const int maxSide = video ? 390 : i.data(Animated).toBool() ? 240 : 360;
        const auto maxSize = QSize(qMin(limit - (photo ? 0 : 16), maxSide), maxSide);
        imageSize = src.isEmpty() ? (video ? QSize(320, 180).scaled(qMin(320, maxSize.width()), 180,
                                                                    Qt::KeepAspectRatio)
                                           : QSize(qMin(208, maxSize.width()), 156))
                                  : src.scaled(maxSize, Qt::KeepAspectRatio);
        imageSize.setWidth(qMax(1, imageSize.width()));
        imageSize.setHeight(qMax(1, imageSize.height()));
    }
    const bool wrapTime = !file && !voice && !photo && (body.isEmpty() || last + tw + 24 > limit);
    const int textW = qCeil(qMax(widest, wrapTime ? 0. : last + tw)) + 24;
    const int w =
        photo ? imageSize.width()
              : qMin(limit, std::max({78, textW, QFontMetrics(bold).horizontalAdvance(name) + 26 + tagsWidth,
                                      quoted ? quote.preferredWidth() + 20 : 0,
                                      imageSize.width() + 16, voice ? 246 : 0, file ? 344 : 0}));
    const int y = (joined ? 2 : 8) + (day.isEmpty() ? 0 : 36);
    const int x = out ? r.width() - w - 16 : (!i.data(Avatar).toString().isEmpty() ? 58 : 16);
    int top = y + (photo ? 0 : 8);
    const int nameY = top;
    if (!name.isEmpty())
        top += tagsWidth ? 24 : 21;
    const QRect quoteArea = quoted ? QRect(x + 10, top, w - 20, 42) : QRect{};
    if (quoteHit)
        *quoteHit = quoteArea;
    if (quoted)
        top += quoteArea.height() + 5;
    const QRect image(x + (w - imageSize.width()) / 2, top, imageSize.width(), imageSize.height());
    if (!media.isEmpty())
        top += image.height() + (photo ? 0 : 5);
    const QRect fileRect(x + 11, top, w - 22, 44);
    if (file)
        top += 61;
    const QRect voiceRect(x + 9, top, w - 18, 40);
    if (voice)
        top += voiceRect.height();
    const int h = top - y + qCeil(textHeight) + (photo ? 0 : 8) + (wrapTime ? 17 : 0);
    const QRect box(x, y, w, h);
    if (hit)
        *hit = box;
    if (!p)
        return y + h;
    if (!day.isEmpty()) {
        p->setFont(small);
        const int dw = p->fontMetrics().horizontalAdvance(day) + 26;
        QRect pill((r.width() - dw) / 2, 9, dw, 24);
        p->setPen(Qt::NoPen);
        p->setBrush(QColor("#263a4e"));
        p->drawRoundedRect(pill, 12, 12);
        p->setPen(ink);
        p->drawText(pill, Qt::AlignCenter, day);
    }
    if (highlighted && i.data(Id).toULongLong() == highlighted &&
        pulse.state() == QAbstractAnimation::Running)
        p->fillRect(0, y - 1, r.width(), h + 2,
                    QColor(65, 146, 212, qRound(85 * pulse.currentValue().toReal())));
    if (!out && i.data(Last).toBool() && x == 58)
        avatar(*p, {10, y + h - 36, 36, 36}, i);
    p->setPen(Qt::NoPen);
    p->setBrush(QColor(i.data(Hit).toBool() ? "#4c718e" : out ? "#2b5278" : "#1b2938"));
    if (!photo)
        p->drawRoundedRect(box, 11, 11);
    if (!photo && i.data(Last).toBool()) {
        const int edge = out ? x + w : x;
        p->drawPolygon(QPolygon{{edge + (out ? -12 : 12), y + h},
                                {edge + (out ? 5 : -5), y + h},
                                {edge + (out ? -1 : 1), y + h - 13}});
    }
    if (!name.isEmpty()) {
        // Keep role labels intact; elide long titles and names independently.
        const int reservedName = qMin(48, QFontMetrics(bold).horizontalAdvance(name));
        const int titleSpace = qMin(titleWidth, qMax(0, w - 24 - (roleWidth ? roleWidth + 6 : 0)
                                                    - reservedName - 6));
        const int nameSpace = w - 24 - (roleWidth ? roleWidth + 6 : 0)
            - (titleSpace ? titleSpace + 6 : 0);
        p->setFont(bold);
        p->setPen(blue);
        const auto shown = p->fontMetrics().elidedText(name, Qt::ElideRight, nameSpace);
        p->drawText(x + 12, nameY + 15, shown);
        int left = x + 12 + p->fontMetrics().horizontalAdvance(shown) + 6;
        const auto tag = [&](const QString &text, int width, QColor bg, QColor fg) {
            if (!width) return;
            const QRect rect(left, nameY, width, 19);
            p->setPen(Qt::NoPen);
            p->setBrush(bg);
            p->drawRoundedRect(rect, 5, 5);
            p->setPen(fg);
            p->setFont(tagFont);
            p->drawText(rect, Qt::AlignCenter,
                        tagMetrics.elidedText(text, Qt::ElideRight, width - 10));
            left += width + 6;
        };
        if (role == "群主") tag(role, roleWidth, QColor("#63491d"), QColor("#ffda87"));
        else tag(role, roleWidth, QColor("#18504b"), QColor("#91efda"));
        tag(title, titleSpace, QColor("#493b68"), QColor("#e0ccff"));
    }
    if (quoted)
        quote.paint(*p, quoteArea,
                    quote.thumbnail.isEmpty() ? QPixmap{} : picture(quote.thumbnail));
    if (!media.isEmpty()) {
        const auto pix = picture(media);
        p->save();
        QPainterPath clip;
        clip.addRoundedRect(image, 12, 12);
        p->setClipPath(clip, Qt::IntersectClip);
        if (pix.isNull()) {
            p->fillRect(image, QColor("#233649"));
            p->setPen(muted);
            if (video) {
                p->setFont(small);
                p->drawText(image.adjusted(0, 68, 0, 0), Qt::AlignCenter,
                            i.data(ImageSize).isValid() ? "点击播放" : "正在加载封面…");
            } else {
                p->drawText(image, Qt::AlignCenter,
                            i.data(ImageSize).isValid() ? "图片不可用" : "图片加载中…");
            }
        } else {
            QRect fitted({}, pix.size().scaled(image.size(), Qt::KeepAspectRatio));
            fitted.moveCenter(image.center());
            p->drawPixmap(fitted, pix);
        }
        if (video) {
            const auto center = image.center();
            p->setPen(Qt::NoPen);
            p->setBrush(QColor(0, 0, 0, 145));
            p->drawEllipse(center, 22, 22);
            p->setBrush(Qt::white);
            p->drawPolygon(
                QPolygon{center + QPoint(-5, -9), center + QPoint(10, 0), center + QPoint(-5, 9)});
        }
        p->restore();
    }
    if (file)
        i.data(File).value<Transfer>().paint(*p, fileRect);
    if (voice)
        drawVoice(*p, voiceRect, i);
    p->setPen(ink);
    if (!body.isEmpty()) {
        layout.draw(p, QPointF(x + 12, top));
        const auto faces = i.data(Faces).toMap();
        for (auto it = faces.begin(); it != faces.end(); ++it) {
            const auto pos = it.key().toInt();
            auto line = layout.lineForTextPosition(pos);
            if (!line.isValid())
                continue;
            const auto icon = QPixmap(Stickers::facePath(it.value().toInt()));
            p->drawPixmap(QRect(x + 12 + qRound(line.cursorToX(pos)),
                                top + qRound(line.y() + (line.height() - 17) / 2), 17, 17),
                          icon);
        }
    }
    p->setFont(small);
    if (photo) {
        const int right = qMax(x + w - 5, tw + 6);
        const QRect pill(right - tw, y + h - 25, tw, 20);
        p->setPen(Qt::NoPen);
        p->setBrush(QColor(0, 0, 0, 135));
        p->drawRoundedRect(pill, 10, 10);
        p->setPen(i.data(Failed).toBool() ? QColor("#ffb4ab") : Qt::white);
        p->drawText(pill.adjusted(0, 0, sent ? -16 : 0, 0), Qt::AlignCenter, stamp);
    } else {
        p->setPen(i.data(Failed).toBool() ? QColor("#ffb4ab") : out ? QColor("#b1d7fb") : muted);
        p->drawText(x + w - tw, y + h - 8, stamp);
    }
    if (sent) {
        const auto right = x + w - (photo ? 11 : 9), baseline = y + h - (photo ? 11 : 9);
        p->setPen(QPen(photo ? QColor(Qt::white) : blue, 1.6, Qt::SolidLine, Qt::RoundCap,
                       Qt::RoundJoin));
        p->drawPolyline(
            QPolygon{{right - 10, baseline - 3}, {right - 7, baseline}, {right, baseline - 7}});
    }
    return y + h;
}

QRect Rows::hitBox(const QModelIndex &i) const
{
    QRect box;
    bubble(nullptr, view->viewport()->rect(), i, &box);
    return box.translated(view->visualRect(i).topLeft());
}

QRect Rows::quoteBox(const QModelIndex &i) const
{
    if (!i.data(Quote).isValid())
        return {};
    QRect box;
    bubble(nullptr, view->viewport()->rect(), i, nullptr, &box);
    return box.translated(view->visualRect(i).topLeft());
}
