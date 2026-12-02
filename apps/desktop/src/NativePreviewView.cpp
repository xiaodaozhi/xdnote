#include "NativePreviewView.h"
#include <QApplication>
#include "NativePreviewPlaceholders.h"
#include "Appearance.h"
#include "InputModality.h"
#include "MarkdownBridge.h"
#include "SharedWidgets.h"
#include "UiFonts.h"
#include "Utf8Text.h"
#include "VisualTokens.h"
#ifdef Q_OS_MACOS
#include "MacPreviewLinkRotor.h"
#endif
#include <QAbstractTextDocumentLayout>
#include <QAccessibleWidget>
#include <QBuffer>
#include <QCache>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QFocusEvent>
#include <QShowEvent>
#include <QHideEvent>
#include <QFutureWatcher>
#include <QtConcurrentRun>
#include <atomic>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextBoundaryFinder>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextLayout>
#include <QTimer>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <stdexcept>

namespace xdnote {
namespace {
using Kind = NativePreviewModel::Kind;
using Content = NativePreviewContent;
constexpr int FragmentCharacters = 4096;
constexpr int CacheKiB = 8 * 1024, MaximumDocuments = 48;
constexpr qsizetype MaximumDecodedPerDocument = 16 * 1024 * 1024;
bool boundary(QStringView text, int at) {
    return at >= 0 && at <= text.size() && !(at > 0 && at < text.size() && text[at - 1].isHighSurrogate() && text[at].isLowSurrogate());
}
bool separator(QChar ch) { return ch == '\n' || ch == QChar(0x2028) || ch == QChar(0x2029); }
QImage transparentPixel() { QImage image(1, 1, QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent); return image; }
int codeHeaderHeight() { return visualTokens()["controls"].toObject()["height"].toInt(); }
QRectF codeCopyRect(qreal x, qreal y, qreal width) {
    const auto controls = visualTokens()["controls"].toObject();
    const int hit = controls["iconButtonHit"].toInt();
    const qreal iconPadding = (hit-controls["iconSize"].toInt())/2.0;
    const qreal inset = qMax(qreal(controls["borderWidth"].toInt()),controls["contentInset"].toDouble()-iconPadding);
    return {x+width-inset-hit,y+(codeHeaderHeight()-hit)/2.0,qreal(hit),qreal(hit)};
}
struct NativeDocument final : QTextDocument {
    QVector<int> positions;
    qsizetype decodedBytes = 0;
    std::function<QVariant(const QUrl &, NativeDocument *)> loader;
    std::function<void(qsizetype)> released;
    ~NativeDocument() override { if (released) released(decodedBytes); }
    int global(int local) const { return positions[qBound(0, local, int(positions.size()) - 1)]; }
    int local(int global, bool ceil = false) const {
        auto it = std::lower_bound(positions.cbegin(), positions.cend(), global);
        if (it == positions.cend()) return int(positions.size()) - 1;
        const int index = int(it - positions.cbegin());
        return !ceil && *it > global ? qMax(0, index - 1) : index;
    }
    static qreal lineLeading(const QTextBlock &block, const QTextLine &line) {
        const qreal natural = qCeil(line.ascent() + line.descent() + line.leading());
        return qMax(0.0, block.blockFormat().lineHeight(natural) - line.height());
    }
    static qreal lineSlotTop(const QTextBlock &block, const QTextLine &line) {
        return line.y() - lineLeading(block, line) / 2;
    }
    void balanceLineLeading() {
        // Qt's MinimumHeight puts all extra leading above each natural line.
        // Keep the line advance, but share that leading above and below. Move
        // the actual layout line so painting, selection and hit testing agree.
        for (auto block = begin(); block.isValid(); block = block.next()) {
            auto *layout = block.layout();
            for (int i = 0; i < layout->lineCount(); ++i) {
                auto line = layout->lineAt(i);
                line.setPosition(line.position() - QPointF(0, lineLeading(block,line) / 2));
            }
        }
    }
protected:
    QVariant loadResource(int type, const QUrl &url) override {
        if (type != ImageResource || !loader) return {};
        const auto resource = loader(url, this);
        // QTextDocument does not cache an override's return value itself.
        // Repainting must reuse the same decoded pixels and budget charge.
        if (resource.isValid()) addResource(type, url, resource);
        return resource;
    }
};
struct Chunk {
    int flow = 0, start = 0, end = 0, probeEnd = 0;
    qreal y = 0, height = 0;
};
struct Geometry { qreal y = 0, height = 0; int first = 0, count = 0; };
struct GroupGeometry {
    qreal y = 0, height = 0, width = 0;
    int firstFlow = -1;
    QVector<qreal> columns;
};
struct ImageInfo {
    QSize pixels; int start = 0, length = 0;
    bool operator==(const ImageInfo &other) const { return pixels == other.pixels && start == other.start && length == other.length; }
};
struct LayoutPlan {
    QVector<Geometry> geometry; QVector<GroupGeometry> groups; QVector<Chunk> chunks;
    qreal totalHeight = 0; int layouts = 0; QString error;
};
struct Measurement { QString text; quint32 font = 0; qreal width = 0; };
}

struct NativePreviewView::State {
    NativePreviewView *q;
    Appearance *appearance;
    int padding;
    qreal zoom = 1, left = 24, width = 760, totalHeight = 0, dpr = 1;
    QHash<QByteArray, QColor> colors, accents;
    QJsonObject readerSettings, editorSettings;
    bool asynchronous = false, planning = false, pendingPlan = false, runningPlan = false;
    quint64 layoutGeneration = 0;
    int restoreOffset = -1; // Document top is distinct from the first text glyph.
    QFutureWatcher<std::shared_ptr<LayoutPlan>> *worker = nullptr;
    std::shared_ptr<std::atomic_bool> cancelled;
    struct PlanKey {
        std::weak_ptr<const Content> content;
        QHash<int, ImageInfo> images;
        QJsonObject reader, editor;
        qreal width, left, zoom, dpr;
        QFont applicationFont;
        bool matches(const PlanKey &other) const {
            return content.lock() == other.content.lock() && width == other.width && left == other.left &&
                zoom == other.zoom && dpr == other.dpr && images == other.images &&
                reader == other.reader && editor == other.editor && applicationFont == other.applicationFont;
        }
    };
    PlanKey plannedFor{}, reusableFor{};
    std::shared_ptr<LayoutPlan> reusablePlan;
    void plan(QSize viewportSize);
    void freeze() {
        dpr = q->devicePixelRatioF();
        readerSettings = appearance->preferences()->section("reader"); editorSettings = appearance->preferences()->section("editor"); editorSettings.remove("autoSave");
        for (const auto *name : {"text", "textSecondary", "syntaxHeading", "syntaxCode", "border", "background", "codeSurface", "link", "quoteSurface", "tableStripe"}) colors.insert(name, appearance->color(name));
        for (const auto *name : {"solid", "foreground"}) accents.insert(name, appearance->accentColor(name));
    }
    NativePreviewStamp expected, shown;
    std::shared_ptr<const Content> content;
    QHash<int, QByteArray> png;
    QHash<int, ImageInfo> imageInfo;
    QVector<Geometry> geometry;
    QVector<GroupGeometry> groups;
    QVector<Chunk> chunks;
    QHash<int, qreal> horizontal;
    QHash<int, SharedButton *> buttons;
    QHash<int, QScrollBar *> scrollbars;
    QString error;
    int anchor = 0, cursor = 0, pressedAction = -1, focusedAction = -1;
#ifdef Q_OS_MACOS
    int accessibleReadingStart = 0;
#endif
    bool dragging = false, keyboardOutline = false;
    bool localDocumentsAdmitted = false;
    bool scrollMapped = false;
    std::function<bool(const NativePreviewStamp &)> actionValidator;
    mutable QHash<quint32, QFont> fonts;
    mutable QCache<quint64, Measurement> measurements{1024};
    Statistics stats;
    QCache<quint64, NativeDocument> cache{CacheKiB};
    std::unique_ptr<NativeDocument> transient;
    quint64 transientKey = 0;

    explicit State(NativePreviewView *view, Appearance *theme, int inset) : q(view), appearance(theme), padding(inset) {}
    bool current() const { return content && shown == expected && !planning && error.isEmpty(); }
    const Content::Flow &flow(int index) const { return content->flows[index]; }
    qreal indent(const Content::Flow &value) const {
        const auto metrics = visualTokens()["typography"].toObject()["reader"].toObject();
        const qreal list = value.indent ? metrics["listLeadingInset"].toInt() + (value.indent - 1) * metrics["listIndent"].toInt() : 0;
        return qMin(width * .65, (list + qreal(value.quote) * metrics["quoteIndent"].toInt()) * zoom);
    }
    qreal available(const Content::Flow &value) const { return qMax(48.0, width - indent(value)); }
    quint32 fontKey(const Content::Flow &value, quint32 style) const {
        return (style & 31) | (quint32(value.heading) << 8) | (quint32(value.header) << 16)
            | (quint32(value.kind == Content::FlowKind::CodeLine) << 17);
    }
    QFont font(const Content::Flow &value, quint32 style = 0) const {
        const quint32 key = fontKey(value, style);
        const auto found = fonts.constFind(key); if (found != fonts.cend()) return *found;
        const auto typography = visualTokens()["typography"].toObject();
        const bool code = value.kind == Content::FlowKind::CodeLine || (style & Content::Mono);
        const auto settings = code ? editorSettings : readerSettings;
        qreal size = settings["fontSize"].toDouble();
        if (value.heading) size *= typography["headings"].toObject()[value.heading == 1 ? "documentH1" : value.heading == 2 ? "documentH2" : value.heading == 3 ? "documentH3" : ""].toDouble(16) / typography["reader"].toObject()["size"].toDouble();
        auto result = code ? sourceFont(qMax(1, qRound(size * zoom))) : uiFont(qMax(1, qRound(size * zoom)));
        if (!settings["fontFamily"].toString().isEmpty()) result.setFamily(settings["fontFamily"].toString());
        result.setWeight(value.heading || value.header || (style & Content::Bold) ? QFont::DemiBold : QFont::Normal);
        result.setItalic(style & Content::Italic); result.setStrikeOut(style & Content::Strike);
        if (value.kind == Content::FlowKind::CodeLine) result.setKerning(false);
        fonts.insert(key, result);
        return result;
    }
    qreal lineHeight(const Content::Flow &value) const {
        const auto reader = visualTokens()["typography"].toObject()["reader"].toObject();
        const qreal factor = value.heading ? reader["headingLineHeight"].toDouble() : value.kind == Content::FlowKind::CodeLine ? reader["codeLineHeight"].toDouble() : readerSettings["lineHeight"].toDouble();
        return qMax(QFontMetricsF(font(value)).height(), font(value).pixelSize() * factor);
    }
    QSizeF imageDimensions(const Content::Image &image, const Content::Flow &flow, qreal room) const {
        room = qMax(1.0, room); const auto found = imageInfo.constFind(int(image.index));
        if (found == imageInfo.cend()) return previewPlaceholderSize(*content, image, flow, room, zoom);
        const auto size = found->pixels; const qreal factor = qMin(1.0, room / size.width());
        return QSizeF(size.width() * factor, size.height() * factor);
    }
    int safeEnd(int start, int limit, int end) const {
        int result = qMin(end, start + limit);
        if (result < end && !boundary(content->text, result)) --result;
        // Global immutable boundary bits retain RI parity and arbitrarily long
        // ZWJ/combining clusters without duplicate per-thread analysis buffers.
        const auto &bits = content->graphemeBoundaries;
        if (!bits.isEmpty() && !bits.testBit(result)) {
            int previous = result; while (previous > start && !bits.testBit(previous)) --previous;
            if (previous > start) result = previous;
            else { while (result < end && !bits.testBit(result)) ++result; }
        } else if (bits.isEmpty() && result > start && result < end && content->text[result - 1] == '\r' && content->text[result] == '\n') result = result - 1 > start ? result - 1 : result + 1;
        for (const auto &image : imageInfo) {
            if (image.start < result && image.start + image.length > result)
                result = image.start > start ? image.start : image.start + image.length;
        }
        auto image = std::upper_bound(content->images.cbegin(), content->images.cend(), result,
            [](int position, const Content::Image &entry) { return position < entry.start; });
        if (image != content->images.cbegin()) {
            --image;
            if (image->start < result && image->start + image->length > result)
                result = image->start > start ? image->start : image->start + image->length;
        }
        return qMax(start + 1, qMin(end, result));
    }
    qreal measure(const Content::Flow &value, int start, int length, bool images = true) const {
        const int relativeTab = int(QStringView(content->text).mid(start, length).indexOf('\t'));
        const int tab = relativeTab < 0 ? -1 : start + relativeTab;
        if (tab >= start && tab < start + length) {
            qreal advance = 0; int from = start;
            const qreal stop = QFontMetricsF(font(value)).horizontalAdvance(' ') * 8;
            while (from < start + length) {
                int next = content->text.indexOf('\t', from);
                if (next < 0 || next >= start + length) next = start + length;
                advance += measure(value, from, next - from, images);
                if (next < start + length) advance = (std::floor(advance / stop) + 1) * stop;
                from = next + 1;
            }
            return advance;
        }
        qreal result = 0;
        auto it = std::lower_bound(content->runs.cbegin(), content->runs.cend(), start,
            [](const Content::Run &run, int at) { return run.start + run.length <= at; });
        const int end = start + length;
        for (; it != content->runs.cend() && it->start < end; ++it) {
            int from = qMax(start, it->start), stop = qMin(end, it->start + it->length);
            const QFontMetricsF metrics(font(value, it->style));
            while (from < stop) {
                int to = qMin(stop, from + FragmentCharacters);
                if (!boundary(content->text, to)) --to;
                const auto text = QStringView(content->text).mid(from, to - from);
                const auto shape = fontKey(value, it->style); const quint64 key = qHash(text, shape);
                const auto found = measurements.object(key);
                if (found && found->font == shape && found->text == text) result += found->width;
                else {
                    const QString owned = text.toString(); const auto width = metrics.horizontalAdvance(owned);
                    result += width; measurements.insert(key, new Measurement{owned, shape, width}, qMax(1, int((128 + owned.size() * 2 + 1023) / 1024)));
                }
                from = to;
            }
        }
        if (images) {
            auto image = std::lower_bound(content->images.cbegin(), content->images.cend(), start,
                [](const Content::Image &entry, int position) { return entry.start < position; });
            for (; image != content->images.cend() && image->start < end; ++image) {
                if (image->start + image->length <= end)
                    result += imageDimensions(*image, value, available(value)).width()
                        - measure(value, image->start, image->length, false);
            }
        }
        return result;
    }
    std::unique_ptr<NativeDocument> document(int flowIndex, int start, int end, int activeEnd, qreal textWidth, bool probe, qreal minimumLineHeight = 0) {
        const auto &value = flow(flowIndex);
        auto doc = std::make_unique<NativeDocument>();
        doc->setLayoutEnabled(false);
        doc->setUndoRedoEnabled(false); doc->setDocumentMargin(0); doc->setDefaultFont(font(value));
        QString text;
        QVector<QPair<int, int>> objects;
        int at = start;
        auto image = std::lower_bound(content->images.cbegin(), content->images.cend(), start,
            [](const Content::Image &entry, int position) { return entry.start < position; });
        while (at < end) {
            if (image != content->images.cend() && image->start == at && image->start + image->length <= end
                ) {
                doc->positions.append(at); objects.append({int(text.size()), int(image->index)});
                text += QChar::ObjectReplacementCharacter; at += image->length; ++image;
            } else {
                doc->positions.append(at); text += content->text[at++];
                while (image != content->images.cend() && image->start < at) ++image;
            }
        }
        doc->positions.append(end);
        QTextOption option; option.setWrapMode(value.kind == Content::FlowKind::Text ? QTextOption::WrapAtWordBoundaryOrAnywhere : QTextOption::NoWrap);
        option.setTabStopDistance(text == QStringLiteral("\t") ? qMax(1.0, textWidth - 1) : QFontMetricsF(font(value)).horizontalAdvance(' ') * 8);
        doc->setDefaultTextOption(option); doc->setPlainText(text);
        QTextCursor cursor(doc.get()); cursor.select(QTextCursor::Document);
        QTextBlockFormat block; block.setTopMargin(0); block.setBottomMargin(0);
        block.setLineHeight(qMax(lineHeight(value), minimumLineHeight), QTextBlockFormat::MinimumHeight); cursor.setBlockFormat(block);
        if (value.markerLength) {
            const qreal marker = QFontMetricsF(font(value)).horizontalAdvance(content->text.mid(value.start, value.markerLength));
            for (auto part = doc->begin(); part.isValid(); part = part.next()) {
                QTextCursor item(part); auto hanging = part.blockFormat(); hanging.setLeftMargin(marker);
                hanging.setTextIndent(start == value.start && part.position() == 0 ? -marker : 0); item.setBlockFormat(hanging);
            }
        }
        QTextCharFormat base; base.setForeground(colors.value(value.quote ? "textSecondary" : "text")); cursor.setCharFormat(base);
        auto run = std::lower_bound(content->runs.cbegin(), content->runs.cend(), start,
            [](const Content::Run &entry, int position) { return entry.start + entry.length <= position; });
        for (; run != content->runs.cend() && run->start < end; ++run) {
            const int from = doc->local(qMax(start, run->start)), to = doc->local(qMin(end, run->start + run->length), true);
            cursor.setPosition(from); cursor.setPosition(to, QTextCursor::KeepAnchor);
            QTextCharFormat format; format.setFont(font(value, run->style));
            if (run->link != NativePreviewModel::NoParent) {
                format.setForeground(colors.value("link")); format.setFontUnderline(true);
            }
            if ((run->style & Content::Mono) && value.kind == Content::FlowKind::Text) {
                format.setBackground(colors.value("codeSurface")); format.setForeground(colors.value("syntaxCode"));
            }
            cursor.mergeCharFormat(format);
            if (run->style & Content::Task) {
                QImage icon(QSize(16, 16) * dpr, QImage::Format_ARGB32_Premultiplied);
                icon.setDevicePixelRatio(dpr); icon.fill(Qt::transparent);
                QPainter painter(&icon); const bool checked = content->text[run->start] == QChar(0x2611);
                painter.setRenderHint(QPainter::Antialiasing); painter.setPen(QPen(checked ? accents.value("solid") : colors.value("textSecondary"), 1.5));
                painter.setBrush(checked ? accents.value("solid") : Qt::transparent); painter.drawRoundedRect(QRectF(1, 1, 14, 14), 3, 3);
                if (checked) { painter.setPen(QPen(accents.value("foreground"), 2)); painter.drawLine(QPointF(4, 8), QPointF(7, 11)); painter.drawLine(QPointF(7, 11), QPointF(12, 5)); }
                painter.end(); const QUrl url(QStringLiteral("xdnote-native:task/%1").arg(run->start));
                doc->addResource(QTextDocument::ImageResource, url, icon);
                QTextImageFormat format; format.setName(url.toString()); format.setWidth(16 * zoom); format.setHeight(16 * zoom); format.setVerticalAlignment(QTextCharFormat::AlignMiddle);
                cursor.setPosition(from); cursor.setPosition(qMin(from + 1, to), QTextCursor::KeepAnchor); cursor.insertImage(format);
            }
        }
        auto token = std::lower_bound(content->highlights.cbegin(), content->highlights.cend(), start,
            [](const Content::Highlight &entry, int position) { return entry.start + entry.length <= position; });
        for (; token != content->highlights.cend() && token->start < end; ++token) {
            cursor.setPosition(doc->local(qMax(start, token->start)));
            cursor.setPosition(doc->local(qMin(end, token->start + token->length), true), QTextCursor::KeepAnchor);
            QTextCharFormat format;
            format.setForeground(colors.value(token->kind == Content::Syntax::Keyword ? "syntaxHeading" : token->kind == Content::Syntax::Comment ? "textSecondary" : "syntaxCode"));
            cursor.mergeCharFormat(format);
        }
        const qreal availableWidth = qMax(1.0, textWidth);
        for (const auto &object : objects) {
            const auto &image = content->images[object.second];
            const qreal room = qMin(availableWidth, value.kind == Content::FlowKind::TableRow ? available(value) - 24 * zoom : availableWidth);
            const auto size = imageDimensions(image, value, room);
            QTextImageFormat format; format.setName(QStringLiteral("xdnote-native:%1/%2").arg(imageInfo.contains(object.second) ? "image" : "placeholder").arg(object.second));
            format.setWidth(size.width()); format.setHeight(size.height());
            cursor.setPosition(object.first); cursor.setPosition(object.first + 1, QTextCursor::KeepAnchor); cursor.setCharFormat(format);
        }
        doc->loader = [this, probe, activeEnd, start, availableWidth, flowIndex](const QUrl &url, NativeDocument *owner) -> QVariant {
            const QString name = url.toString(); const QString placeholder = QStringLiteral("xdnote-native:placeholder/");
            if (name.startsWith(placeholder)) {
                bool valid = false; const int index = name.mid(placeholder.size()).toInt(&valid);
                if (!valid || name != placeholder + QString::number(index) || index < 0 || index >= content->images.size() || imageInfo.contains(index)) { ++stats.deniedResources; return {}; }
                const auto &image = content->images[index];
                if (probe || image.start < start || image.start >= activeEnd) return transparentPixel();
                auto bitmap = paintPreviewPlaceholder(*content, image, flow(flowIndex), availableWidth, zoom, dpr, colors.value("quoteSurface"), colors.value("border"), colors.value("textSecondary"));
                if (bitmap.sizeInBytes() > MaximumDecodedPerDocument - owner->decodedBytes) return {};
                owner->decodedBytes += bitmap.sizeInBytes(); stats.decodedImageBytes += bitmap.sizeInBytes();
                stats.peakDecodedImageBytes = qMax(stats.peakDecodedImageBytes, stats.decodedImageBytes);
                return bitmap;
            }
            const QString prefix = QStringLiteral("xdnote-native:image/");
            bool valid = false; const int index = name.startsWith(prefix) ? name.mid(prefix.size()).toInt(&valid) : -1;
            if (!valid || name != prefix + QString::number(index) || !imageInfo.contains(index) || !png.contains(index)) { ++stats.deniedResources; return {}; }
            if (probe) return transparentPixel();
            const auto &info = imageInfo[index]; const bool active = info.start >= start && info.start < activeEnd;
            if (!active) return transparentPixel();
            QBuffer input; input.setData(png.value(index)); input.open(QIODevice::ReadOnly);
            QImageReader reader(&input, "png"); const auto original = imageInfo.value(index).pixels;
            qreal scale = qMin(1.0, availableWidth * dpr / original.width());
            if (original.width() * qreal(original.height()) * scale * scale > 2'000'000)
                scale = std::sqrt(2'000'000.0 / (original.width() * qreal(original.height())));
            reader.setScaledSize(QSize(qMax(1, qFloor(original.width() * scale)), qMax(1, qFloor(original.height() * scale))));
            auto image = reader.read(); ++stats.resourceLoads;
            if (image.isNull() || image.sizeInBytes() > MaximumDecodedPerDocument - owner->decodedBytes) {
                ++stats.deniedResources; return {};
            }
            owner->decodedBytes += image.sizeInBytes(); stats.decodedImageBytes += image.sizeInBytes();
            stats.peakDecodedImageBytes = qMax(stats.peakDecodedImageBytes, stats.decodedImageBytes);
            return image;
        };
        doc->released = [this](qsizetype bytes) { stats.decodedImageBytes -= bytes; };
        doc->setTextWidth(value.kind == Content::FlowKind::Text ? availableWidth : -1);
        doc->setLayoutEnabled(true);
        doc->documentLayout()->documentSize(); ++stats.layouts;
        doc->balanceLineLeading();
        return doc;
    }
    NativeDocument *cachedDocument(int flowIndex, int start, int probeEnd, int end, qreal textWidth, qreal minimumLineHeight = 0) {
        const quint64 key = (quint64(quint32(start)) << 32) | quint32(probeEnd);
        if (auto *found = cache.object(key)) return found;
        if (transient && transientKey == key) return transient.get();
        auto doc = document(flowIndex, start, probeEnd, end, textWidth, false, minimumLineHeight);
        // Include generated placeholders before cache admission, so lazy paint
        // requests cannot grow a document beyond its recorded memory cost.
        auto image = std::lower_bound(content->images.cbegin(), content->images.cend(), start,
            [](const Content::Image &entry, int position) { return entry.start < position; });
        for (; image != content->images.cend() && image->start < end; ++image)
            doc->resource(QTextDocument::ImageResource, QUrl(QStringLiteral("xdnote-native:%1/%2")
                .arg(imageInfo.contains(int(image->index)) ? "image" : "placeholder").arg(image->index)));
        const auto cost = 4096 + doc->positions.capacity() * qsizetype(sizeof(int))
            + doc->positions.size() * 64 + doc->decodedBytes;
        if (cost > CacheKiB * 1024) { transientKey = key; transient = std::move(doc); return transient.get(); }
        while (cache.size() >= MaximumDocuments) cache.remove(cache.keys().first());
        auto *result = doc.release(); cache.insert(key, result, int((cost + 1023) / 1024));
        stats.cachedDocuments = int(cache.size()); stats.cachedEstimatedBytes = cache.totalCost() * 1024;
        stats.peakCachedDocuments = qMax(stats.peakCachedDocuments, stats.cachedDocuments);
        stats.peakCachedEstimatedBytes = qMax(stats.peakCachedEstimatedBytes, stats.cachedEstimatedBytes);
        return result;
    }
    void clearCache() { cache.clear(); transient.reset(); stats.cachedDocuments = 0; stats.cachedEstimatedBytes = 0; }
    int flowAt(int offset) const {
        auto it = std::upper_bound(content->flows.cbegin(), content->flows.cend(), offset,
            [](int position, const Content::Flow &entry) { return position < entry.start; });
        return qMax(0, int(it - content->flows.cbegin()) - 1);
    }
    int flowAtY(qreal y) const {
        auto it = std::upper_bound(geometry.cbegin(), geometry.cend(), y,
            [](qreal at, const Geometry &entry) { return at < entry.y; });
        return qMax(0, int(it - geometry.cbegin()) - 1);
    }
    quint32 sourceStart(int index) const { return content->model.node(flow(index).node).sourceStart; }
    qreal scrollY(int index) const {
        const auto source = sourceStart(index);
        const auto first = std::lower_bound(content->flows.cbegin(), content->flows.cend(), source,
            [this](const Content::Flow &entry, quint32 byte) { return content->model.node(entry.node).sourceStart < byte; });
        index = int(first - content->flows.cbegin());
        const auto &entry = flow(index);
        return entry.kind == Content::FlowKind::CodeLine && entry.owner >= 0 ? groups[entry.owner].y : geometry[index].y;
    }
    std::optional<ScrollSpan> scrollSpan(int right) const {
        ScrollSpan span;
        if (right > 0) { span.sourceStart = sourceStart(right - 1); span.top = scrollY(right - 1); }
        span.sourceEnd = right < content->flows.size() ? sourceStart(right) : content->model.sourceBytes();
        span.bottom = right < content->flows.size() ? scrollY(right) : totalHeight;
        if (span.sourceEnd <= span.sourceStart || span.bottom <= span.top) return {};
        return span;
    }
    qreal x(int flowIndex) const { return left + indent(flow(flowIndex)); }
    qreal offsetX(int owner) const { return horizontal.value(owner, 0); }
    quint32 quoteNode(int flowIndex) const {
        auto node = flow(flowIndex).node;
        while (node != NativePreviewModel::NoParent) {
            const auto record = content->model.node(node);
            if (record.kind == Kind::BlockQuote) return node;
            node = record.parent;
        }
        return NativePreviewModel::NoParent;
    }
    QRectF quoteRect(int index) const {
        const auto &value = flow(index); const auto &box = geometry[index];
        qreal top = box.y - 6*zoom, bottom = box.y + box.height + 6*zoom;
        if (value.owner >= 0) {
            const auto &group = groups[value.owner];
            if (group.firstFlow == index) top = qMin(top,group.y-6*zoom);
            if (index+1 == content->flows.size() || flow(index+1).owner != value.owner) bottom = qMax(bottom,group.y+group.height+6*zoom);
        }
        if (index+1 < content->flows.size() && flow(index+1).quote == value.quote && quoteNode(index+1) == quoteNode(index))
            bottom = qMax(bottom,geometry[index+1].y-6*zoom);
        return {x(index)-16*zoom,top,available(value)+16*zoom,bottom-top};
    }
    qreal cellX(int flowIndex, int column, qreal left) const {
        const auto &value = flow(flowIndex); const auto &cell = content->cells[value.firstCell + column];
        const auto alignments = content->model.text(content->model.node(content->owners[value.owner].node));
        const qreal width = groups[value.owner].columns[column], measured = measure(value, cell.start, cell.length);
        if (column < alignments.size() && alignments[column] == 'R') return left + width - measured - 12 * zoom;
        if (column < alignments.size() && alignments[column] == 'C') return left + (width - measured) / 2;
        return left + 12 * zoom;
    }
    qreal unwrappedLineHeight(int flowIndex, int start, int end) const {
        const auto &value = flow(flowIndex);
        const QFontMetricsF base(font(value));
        qreal ascent = base.ascent(), descent = base.descent(), leading = base.leading();
        auto run = std::lower_bound(content->runs.cbegin(), content->runs.cend(), start,
            [](const Content::Run &entry, int at) { return entry.start + entry.length <= at; });
        for (; run != content->runs.cend() && run->start < end; ++run) {
            const QFontMetricsF metrics(font(value,run->style));
            ascent = qMax(ascent,metrics.ascent()); descent = qMax(descent,metrics.descent()); leading = qMax(leading,metrics.leading());
        }
        auto image = std::lower_bound(content->images.cbegin(), content->images.cend(), start,
            [](const Content::Image &entry, int at) { return entry.start < at; });
        for (; image != content->images.cend() && image->start < end; ++image)
            ascent = qMax(ascent,imageDimensions(*image,value,qMax(1.0,available(value)-24*zoom)).height());
        return qMax(lineHeight(value),qreal(qCeil(ascent+descent+leading)));
    }
    qreal unwrappedHeight(int flowIndex, int start, int end) const {
        qreal height = 0;
        do {
            int lineEnd = start; while (lineEnd < end && !separator(content->text[lineEnd])) ++lineEnd;
            height += unwrappedLineHeight(flowIndex,start,lineEnd); start = lineEnd + 1;
        } while (start < end);
        return height;
    }
    void eachTile(int flowIndex, int start, int end, qreal baseX, qreal baseY,
                  const std::function<void(int, int, qreal, qreal, qreal, qreal)> &visit) const {
        qreal y = baseY, x = baseX;
        while (start < end) {
            int lineEnd = start;
            while (lineEnd < end && !separator(content->text[lineEnd])) ++lineEnd;
            const qreal height = unwrappedLineHeight(flowIndex,start,lineEnd);
            int from = start;
            while (from < lineEnd) {
                if (content->text[from] == '\t') {
                    const qreal stop = QFontMetricsF(font(flow(flowIndex))).horizontalAdvance(' ') * 8;
                    const qreal advance = (std::floor((x - baseX) / stop) + 1) * stop - (x - baseX);
                    visit(from, from + 1, x, y, advance, height); x += advance; ++from; continue;
                }
                int limit = content->text.indexOf('\t', from); if (limit < 0 || limit > lineEnd) limit = lineEnd;
                const int to = safeEnd(from, FragmentCharacters, limit);
                const qreal width = measure(flow(flowIndex), from, to - from);
                visit(from, to, x, y, width, height); x += width; from = to;
            }
            start = lineEnd + 1; x = baseX; y += height;
        }
    }
    QRectF positionRect(NativeDocument *doc, int offset, qreal x, qreal y) const {
        const int local = doc->local(offset); const auto block = doc->findBlock(local);
        if (!block.isValid()) return {};
        const auto layout = block.layout(); const auto line = layout->lineForTextPosition(local - block.position());
        if (!line.isValid()) return {};
        const qreal at = line.cursorToX(local - block.position());
        int next = qMin(local + 1, doc->characterCount() - 1);
        if (next < doc->positions.size() - 1 && !boundary(content->text, doc->global(next))) ++next;
        const qreal to = line.cursorToX(next - block.position());
        const auto rect = doc->documentLayout()->blockBoundingRect(block);
        return {x + qMin(at, to), y + rect.y() + line.y(), qMax(1.0, qAbs(to - at)), line.height()};
    }
};

class AccessiblePreviewChild : public QAccessibleInterface {
protected:
    QPointer<NativePreviewView> m_view;
    explicit AccessiblePreviewChild(NativePreviewView *view) : m_view(view) {}

public:
    bool isValid() const override { return m_view; }
    QObject *object() const override { return nullptr; }
    QWindow *window() const override { return m_view ? m_view->window()->windowHandle() : nullptr; }
    QAccessibleInterface *parent() const override { return m_view ? QAccessible::queryAccessibleInterface(m_view) : nullptr; }
    int childCount() const override { return 0; }
    QAccessibleInterface *child(int) const override { return nullptr; }
    int indexOfChild(const QAccessibleInterface *) const override { return -1; }
    QAccessibleInterface *childAt(int, int) const override { return nullptr; }
    void setText(QAccessible::Text, const QString &) override {}
};

// Retained action interfaces may only activate the document they were created for.
class AccessiblePreviewAction final : public AccessiblePreviewChild, public QAccessibleActionInterface {
    NativePreviewStamp m_stamp;
    int m_index;

public:
    AccessiblePreviewAction(NativePreviewView *view, int index)
        : AccessiblePreviewChild(view), m_stamp(view->displayedStamp()), m_index(index) {}
    bool isValid() const override { return m_view && m_view->content() && m_view->displayedStamp() == m_stamp && m_index < m_view->content()->actions.size(); }
    QString text(QAccessible::Text type) const override {
        if (!isValid()) return {};
        const auto &action = m_view->content()->actions[m_index];
        if (type == QAccessible::Name) return action.copyCode ? QStringLiteral("复制代码") : m_view->content()->text.mid(action.start, action.length);
#ifdef Q_OS_MACOS
        if (type == QAccessible::Identifier && !action.copyCode)
            return macPreviewLinkId(QAccessible::uniqueId(const_cast<AccessiblePreviewAction *>(this)));
#endif
        if (type == QAccessible::Description && !action.copyCode) {
#ifdef Q_OS_MACOS
            // Cocoa exposes Description as the label VoiceOver prefers for links.
            return text(QAccessible::Name);
#else
            return QString::fromUtf8(m_view->content()->model.text(m_view->content()->model.node(action.node)));
#endif
        }
        return {};
    }
    QRect rect() const override {
        if (!isValid()) return {};
        const auto &action = m_view->content()->actions[m_index];
        if (action.copyCode) {
            for (auto *button : m_view->findChildren<SharedButton *>("nativeCodeCopy"))
                if (button->isVisible() && button->property("previewNode").toUInt() == action.node) return QRect(button->mapToGlobal(QPoint()), button->size());
            return {};
        }
        const auto end = qMax(action.start, action.start + action.length - 1);
        return m_view->characterRect(action.start).united(m_view->characterRect(end)).intersected(m_view->linkClipRect(action.start));
    }
    QAccessible::Role role() const override { return isValid() && m_view->content()->actions[m_index].copyCode ? QAccessible::Button : QAccessible::Link; }
    QAccessible::State state() const override {
        QAccessible::State value;
        value.invalid = !isValid();
        value.focusable = true;
        value.focused = !value.invalid && m_view->hasFocus() && m_view->d->focusedAction == m_index;
        value.readOnly = true;
        value.offscreen = rect().isEmpty();
        return value;
    }
    void *interface_cast(QAccessible::InterfaceType type) override { return type == QAccessible::ActionInterface ? static_cast<QAccessibleActionInterface *>(this) : nullptr; }
    QStringList actionNames() const override { return {QAccessibleActionInterface::pressAction(), QAccessibleActionInterface::setFocusAction()}; }
    void doAction(const QString &name) override {
        if (!isValid()) return;
        if (name == QAccessibleActionInterface::pressAction()) { m_view->activateAction(m_index, true); return; }
        if (name == QAccessibleActionInterface::setFocusAction()) {
            const auto action = m_view->content()->actions[m_index];
            if (action.copyCode)
                m_view->scrollToText(action.start, true);
            else
                m_view->revealAccessibleLink(action.start, qMax(action.start, action.start + action.length - 1));
            if (m_view)
                m_view->setFocus(Qt::OtherFocusReason);
        }
    }
    QStringList keyBindingsForAction(const QString &) const override { return {}; }
};

class AccessiblePreviewText : public QAccessibleTextInterface {
protected:
    virtual NativePreviewView *view() const = 0;
    virtual int startOffset() const { return 0; }
    QStringView contents() const {
        return view() && view()->content() ? QStringView(view()->content()->text).sliced(startOffset()) : QStringView();
    }

public:
    int characterCount() const override { return int(contents().size()); }
    QString text(int start, int end) const override {
        const auto value = contents(); if (end == -1) end = int(value.size());
        return start <= end && boundary(value, start) && boundary(value, end) ? value.sliced(start, end - start).toString() : QString();
    }
    int selectionCount() const override {
        if (!view()) return 0;
        const auto value = view()->selection();
        return qMax(startOffset(), value.first) != qMax(startOffset(), value.second) ? 1 : 0;
    }
    void selection(int index, int *start, int *end) const override {
        *start = *end = -1; if (index != 0 || !view()) return;
        const auto value = view()->selection();
        *start = qMax(startOffset(), qMin(value.first, value.second)) - startOffset();
        *end = qMax(startOffset(), qMax(value.first, value.second)) - startOffset();
    }
    void addSelection(int start, int end) override { setSelection(0, start, end); }
    void setSelection(int index, int start, int end) override {
        if (index == 0 && view() && start >= 0 && end >= 0 && qMax(start, end) <= characterCount())
            view()->setSelection(startOffset() + start, startOffset() + end);
    }
    void removeSelection(int index) override { setSelection(index, cursorPosition(), cursorPosition()); }
    int cursorPosition() const override { return view() ? qMax(0, view()->selection().second - startOffset()) : -1; }
    void setCursorPosition(int position) override { setSelection(0, position, position); }
    QRect characterRect(int offset) const override {
        return view() && offset >= 0 && offset <= characterCount() ? view()->characterRect(startOffset() + offset) : QRect();
    }
    int offsetAtPoint(const QPoint &point) const override {
        if (!view() || !view()->viewport()->rect().contains(view()->viewport()->mapFromGlobal(point))) return -1;
        const int offset = view()->offsetAtPoint(view()->viewport()->mapFromGlobal(point));
        return offset < startOffset() ? -1 : offset - startOffset();
    }
    void scrollToSubstring(int start, int end) override {
        const auto value = contents(); if (view() && boundary(value, start) && boundary(value, end) && start <= end) view()->scrollToText(startOffset() + start, true);
    }
    QString attributes(int offset, int *start, int *end) const override {
        if (!boundary(contents(), offset)) { *start = *end = -1; return {}; }
        *start = 0; *end = characterCount(); return QStringLiteral("readonly:true;");
    }
};

#ifdef Q_OS_MACOS
// Cocoa treats static text as a leaf in VoiceOver navigation. Keep the
// navigable body and its focusable actions as siblings within the reader.
class AccessiblePreviewBody final : public AccessiblePreviewChild, public AccessiblePreviewText, public QAccessibleActionInterface {
    const int m_start;
    const NativePreviewStamp m_stamp;
    NativePreviewView *view() const override { return isValid() ? m_view.data() : nullptr; }
    int startOffset() const override { return m_start; }

public:
    explicit AccessiblePreviewBody(NativePreviewView *view, int start = 0)
        : AccessiblePreviewChild(view), m_start(start), m_stamp(view->displayedStamp()) {}
    bool isValid() const override {
        return m_view && (!m_start || (m_stamp == m_view->displayedStamp() && m_start == m_view->d->accessibleReadingStart));
    }
    QString text(QAccessible::Text type) const override {
        // Qt maps the Name of static text to AXValue.
        if (type == QAccessible::Name || type == QAccessible::Value)
            return contents().toString();
        if (type == QAccessible::Help)
            return QStringLiteral("只读正文。可逐行阅读或选择文本。");
        if (type == QAccessible::Description && view())
            return view()->error().isEmpty() ? (m_start ? QStringLiteral("从链接目标继续阅读") : view()->accessibleName()) : view()->error();
        return {};
    }
    QRect rect() const override {
        if (!view()) return {};
        const auto *viewport = view()->viewport();
        return QRect(viewport->mapToGlobal(QPoint()), viewport->size());
    }
    QAccessible::Role role() const override { return QAccessible::StaticText; }
    QAccessible::State state() const override {
        QAccessible::State value;
        value.invalid = !view();
        value.invisible = !view() || !view()->isVisible();
        value.focusable = true;
        value.focused = view() && view()->hasFocus() && parent()->focusChild() == this;
        value.multiLine = true;
        value.readOnly = true;
        value.selectableText = true;
        return value;
    }
    void *interface_cast(QAccessible::InterfaceType type) override {
        if (type == QAccessible::TextInterface) return static_cast<QAccessibleTextInterface *>(this);
        if (type == QAccessible::ActionInterface) return static_cast<QAccessibleActionInterface *>(this);
        return nullptr;
    }
    QStringList actionNames() const override { return {QAccessibleActionInterface::setFocusAction()}; }
    void doAction(const QString &name) override {
        if (view() && name == QAccessibleActionInterface::setFocusAction()) view()->setFocus(Qt::OtherFocusReason);
    }
    QStringList keyBindingsForAction(const QString &) const override { return {}; }
};
#endif

class AccessibleNativePreview final : public QAccessibleWidget
#ifndef Q_OS_MACOS
    , public AccessiblePreviewText
#endif
{
#ifdef Q_OS_MACOS
    static constexpr int actionOffset = 1;
    mutable QAccessible::Id bodyId = 0;
    mutable QAccessible::Id continuationId = 0;
    mutable int continuationStart = 0;
#else
    static constexpr int actionOffset = 0;
#endif
    mutable QHash<int, QAccessible::Id> actions;
    mutable NativePreviewStamp stamp;

    void synchronize() const {
#ifdef Q_OS_MACOS
        const int start = view() ? view()->d->accessibleReadingStart : 0;
        if (continuationId && (!view() || start != continuationStart || view()->displayedStamp() != stamp)) {
            QAccessible::deleteAccessibleInterface(continuationId);
            continuationId = 0;
        }
        continuationStart = start;
#endif
        if (view() && stamp == view()->displayedStamp()) return;
        for (auto id : actions) QAccessible::deleteAccessibleInterface(id);
        actions.clear(); stamp = view() ? view()->displayedStamp() : NativePreviewStamp{};
    }
    NativePreviewView *view() const
#ifndef Q_OS_MACOS
        override
#endif
    { return qobject_cast<NativePreviewView *>(object()); }

public:
    explicit AccessibleNativePreview(NativePreviewView *view)
#ifdef Q_OS_MACOS
        : QAccessibleWidget(view, QAccessible::Grouping) {}
#else
        : QAccessibleWidget(view, QAccessible::Document) {}
#endif
    ~AccessibleNativePreview() override {
#ifdef Q_OS_MACOS
        if (bodyId) QAccessible::deleteAccessibleInterface(bodyId);
        if (continuationId) QAccessible::deleteAccessibleInterface(continuationId);
#endif
        for (auto id : actions) QAccessible::deleteAccessibleInterface(id);
    }
    QAccessibleInterface *body() const {
#ifdef Q_OS_MACOS
        if (!bodyId && view())
            bodyId = QAccessible::registerAccessibleInterface(new AccessiblePreviewBody(view()));
        return QAccessible::accessibleInterface(bodyId);
#else
        return const_cast<AccessibleNativePreview *>(this);
#endif
    }
    int childCount() const override {
        synchronize();
        return view() ? firstActionIndex() + (view()->content() ? int(view()->content()->actions.size()) : 0) : 0;
    }
    int firstActionIndex() const {
#ifdef Q_OS_MACOS
        return actionOffset + (continuationStart > 0);
#else
        return actionOffset;
#endif
    }
    QAccessibleInterface *child(int index) const override {
        if (index < 0 || index >= childCount()) return nullptr;
        if (index < actionOffset) return body();
#ifdef Q_OS_MACOS
        if (index < firstActionIndex()) {
            if (!continuationId)
                continuationId = QAccessible::registerAccessibleInterface(new AccessiblePreviewBody(view(), continuationStart));
            return QAccessible::accessibleInterface(continuationId);
        }
#endif
        const int action = index - firstActionIndex();
        if (!actions.contains(action))
            actions.insert(action, QAccessible::registerAccessibleInterface(new AccessiblePreviewAction(view(), action)));
        return QAccessible::accessibleInterface(actions.value(action));
    }
    int indexOfChild(const QAccessibleInterface *value) const override {
        if (actionOffset && value && value == body()) return 0;
        synchronize();
#ifdef Q_OS_MACOS
        if (continuationId && QAccessible::accessibleInterface(continuationId) == value) return 1;
#endif
        for (auto it = actions.cbegin(); it != actions.cend(); ++it)
            if (QAccessible::accessibleInterface(it.value()) == value) return it.key() + firstActionIndex();
        return -1;
    }
    QAccessibleInterface *childAt(int x, int y) const override {
        if (!view()) return nullptr;
        synchronize();
        const int action = view()->actionAtPoint(view()->viewport()->mapFromGlobal(QPoint(x, y)));
        if (action >= 0) return child(action + firstActionIndex());
        if (actionOffset && body()->rect().contains(x, y)) return body();
        return nullptr;
    }
    QAccessibleInterface *focusChild() const override {
        if (!view() || !view()->hasFocus()) return nullptr;
        synchronize();
        const int action = view()->d->focusedAction;
        if (action >= 0) return child(action + firstActionIndex());
#ifdef Q_OS_MACOS
        if (continuationStart > 0) return child(actionOffset);
#endif
        return actionOffset ? body() : nullptr;
    }
#ifdef Q_OS_MACOS
    QString text(QAccessible::Text type) const override {
        if (type == QAccessible::Identifier) return QString::fromLatin1(MacPreviewAccessibleId);
        return QAccessibleWidget::text(type);
    }
#else
    void *interface_cast(QAccessible::InterfaceType type) override {
        if (type == QAccessible::TextInterface) return static_cast<QAccessibleTextInterface *>(this);
        return QAccessibleWidget::interface_cast(type);
    }
    QAccessible::State state() const override {
        auto value = QAccessibleWidget::state(); value.readOnly = true; value.editable = false;
        value.multiLine = true; value.selectableText = true; value.focusable = true; return value;
    }
    QString text(QAccessible::Text type) const override {
        if (type == QAccessible::Value) return view()->content() ? view()->content()->text : QString();
        if (type == QAccessible::Description && view()) return view()->error();
        return QAccessibleWidget::text(type);
    }
    void setText(QAccessible::Text type, const QString &value) override {
        if (type != QAccessible::Value) QAccessibleWidget::setText(type, value);
    }
#endif
};

static void installNativeAccessibility() {
    static const bool installed = [] {
        QAccessible::installFactory([](const QString &, QObject *object) -> QAccessibleInterface * {
            if (auto *view = qobject_cast<NativePreviewView *>(object)) return new AccessibleNativePreview(view);
            return nullptr;
        });
        return true;
    }();
    Q_UNUSED(installed);
}

NativePreviewView::NativePreviewView(Appearance *appearance, QWidget *parent, int padding)
    : QAbstractScrollArea(parent), d(std::make_unique<State>(this, appearance ? appearance : new Appearance(this), padding)) {
    // Setting the accessible name emits an event that resolves and caches the interface.
    installNativeAccessibility();
    setObjectName("nativeMarkdownPreview"); setAccessibleName(QStringLiteral("Markdown 阅读内容"));
    d->worker = new QFutureWatcher<std::shared_ptr<LayoutPlan>>(this);
    connect(d->worker, &QFutureWatcher<std::shared_ptr<LayoutPlan>>::finished, this, [this] {
        d->runningPlan = false;
        if (d->worker->property("generation").toULongLong() == d->layoutGeneration && d->content) {
            auto result = d->worker->result();
            if (result->error.isEmpty()) { d->reusablePlan = result; d->reusableFor = d->plannedFor; }
            d->geometry = result->geometry; d->groups = result->groups; d->chunks = result->chunks;
            d->totalHeight = result->totalHeight; d->error = result->error; d->stats.layouts += result->layouts;
            d->stats.flows = int(d->geometry.size()); d->stats.chunks = int(d->chunks.size()); d->planning = false;
            const QPointer<NativePreviewView> alive(this); finishLayout(d->restoreOffset, true); if (!alive) return;
        }
        scheduleLayout();
    });
    setFocusPolicy(Qt::StrongFocus); setFrameShape(QFrame::NoFrame); viewport()->setMouseTracking(true);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    connect(d->appearance, &Appearance::changed, this, [this] { rebuild(true); });
    connect(d->appearance->preferences(), &Preferences::changed, this, [this](const QString &section) {
        auto editor = d->appearance->preferences()->section("editor"); editor.remove("autoSave");
        if (section == "reader" || (section == "editor" && editor != d->editorSettings)) rebuild(true);
    });
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { updateControls(); viewport()->update(); });
}
NativePreviewView::~NativePreviewView() { if (d->cancelled) d->cancelled->store(true); }
void NativePreviewView::setActionValidator(std::function<bool(const NativePreviewStamp &)> validator) { d->actionValidator = std::move(validator); }
void NativePreviewView::expect(const NativePreviewStamp &stamp) {
    if (stamp.document.isNull() || stamp.document != d->expected.document || stamp.revision != d->expected.revision ||
        stamp.path != d->expected.path || stamp.resources != d->expected.resources) {
        d->reusablePlan.reset();
        d->reusableFor = {};
    }
    ++d->layoutGeneration; d->pendingPlan = d->planning = false; d->restoreOffset = -1;
    if (d->cancelled) d->cancelled->store(true);
    for (auto *button : d->buttons) { button->setEnabled(false); button->hide(); button->deleteLater(); }
    for (auto *bar : d->scrollbars) { bar->setEnabled(false); bar->hide(); bar->deleteLater(); }
    d->buttons.clear(); d->scrollbars.clear();
    viewport()->setToolTip({});
    d->expected = stamp; d->content.reset(); d->clearCache(); d->png.clear(); d->imageInfo.clear();
    d->geometry.clear(); d->chunks.clear(); d->groups.clear(); d->horizontal.clear(); d->error.clear(); d->totalHeight = 0;
    d->anchor = d->cursor = 0; d->focusedAction = -1; d->keyboardOutline = false;
#ifdef Q_OS_MACOS
    d->accessibleReadingStart = 0;
#endif
    d->dragging = false; d->pressedAction = -1;
    d->shown = {}; d->stats = {};
    d->localDocumentsAdmitted = false;
    // Keep the scroll gutter stable while reauthorizing the same revision.
    if (!d->reusablePlan) verticalScrollBar()->setRange(0, 0);
    updateControls(); viewport()->update();
}
bool NativePreviewView::present(NativePreviewStamp stamp, std::shared_ptr<const Content> content, QHash<int, QByteArray> png, bool localDocumentsAdmitted) {
    if (stamp != d->expected || stamp.document.isNull() || !content) return false;
    d->clearCache(); d->content = std::move(content); d->shown = stamp; d->png.clear(); d->imageInfo.clear();
    qsizetype encoded = 0; qint64 pixels = 0;
    for (auto it = png.cbegin(); it != png.cend(); ++it) {
        if (d->imageInfo.size() >= 32 || it.key() < 0 || it.value().size() > 32 * 1024 * 1024 - encoded) continue;
        if (it.key() >= d->content->images.size() || d->content->images[it.key()].index != quint32(it.key()) || d->content->images[it.key()].state != 1) continue;
        const auto &entry = d->content->images[it.key()];
        QBuffer input; input.setData(it.value()); input.open(QIODevice::ReadOnly);
        QImageReader reader(&input, "png"); const auto size = reader.size();
        const qint64 count = qint64(size.width()) * size.height();
        if (reader.format() != "png" || !size.isValid() || size.width() > 8192 || size.height() > 8192
            || count > 12'000'000 || count > 24'000'000 - pixels) continue;
        encoded += it.value().size(); pixels += count;
        d->png.insert(it.key(), it.value()); d->imageInfo.insert(it.key(), {size, entry.start, entry.length});
    }
    d->stats = {}; d->stats.retainedContentBytes = d->content->estimatedBytes();
    d->localDocumentsAdmitted = localDocumentsAdmitted;
    d->anchor = d->cursor = 0; d->focusedAction = -1; d->keyboardOutline = false; d->horizontal.clear();
#ifdef Q_OS_MACOS
    d->accessibleReadingStart = 0;
#endif
    d->dragging = false; d->pressedAction = -1;
    const QPointer<NativePreviewView> alive(this);
    rebuild(false); return alive && d->error.isEmpty();
}
bool NativePreviewView::presentAsync(NativePreviewStamp stamp, std::shared_ptr<const Content> content, QHash<int, QByteArray> png, bool localDocumentsAdmitted) {
    d->asynchronous = true;
    return present(stamp, std::move(content), std::move(png), localDocumentsAdmitted);
}
void NativePreviewView::showError(const NativePreviewStamp &stamp, const QString &message) {
    if (stamp != d->expected) return;
    d->reusablePlan.reset(); expect(stamp); d->error = message;
    viewport()->update(); emit layoutFailed(message);
}
bool NativePreviewView::ready() const { return d->current() && d->geometry.size() == d->content->flows.size(); }
QSizeF NativePreviewView::contentsSize() const { return {d->width, d->totalHeight}; }
int NativePreviewView::admittedImageCount() const { return int(d->imageInfo.size()); }
void NativePreviewView::setZoomFactor(qreal factor) { factor = qBound(.5, factor, 2.0); if (qFuzzyCompare(factor, d->zoom)) return; d->zoom = factor; rebuild(true); }
qreal NativePreviewView::zoomFactor() const { return d->zoom; }
const Content *NativePreviewView::content() const { return d->content.get(); }
NativePreviewStamp NativePreviewView::displayedStamp() const { return d->shown; }
NativePreviewView::Statistics NativePreviewView::statistics() const { auto value = d->stats; value.layoutPending = d->planning; value.layoutRunning = d->runningPlan; return value; }
QString NativePreviewView::error() const { return d->error; }
bool NativePreviewView::keyboardOutlineVisible() const {
    return d->keyboardOutline && hasFocus() && window()->isActiveWindow()
        && d->focusedAction >= 0 && InputModality::forApplication()->keyboardNavigation();
}

void NativePreviewView::State::plan(QSize viewportSize) {
    try {
        const auto &content = *this->content;
        this->geometry.reserve(content.flows.size());
        const qreal inset = this->padding * this->zoom;
        const int maximum = readerSettings["maxWidth"].toInt();
        this->width = qMax(48.0, qMin(viewportSize.width() - inset * 2, maximum * this->zoom));
        this->left = qMax(inset, (viewportSize.width() - this->width) / 2);
        this->groups.resize(content.owners.size());
        // Widths are measured in bounded text runs. Table rows need no retained
        // QTextDocument or per-cell layout object during this global pass.
        for (int index = 0; index < content.flows.size(); ++index) {
            if (cancelled && cancelled->load()) return;
            const auto &flow = content.flows[index];
            if (flow.kind != Content::FlowKind::TableRow) continue;
            auto &group = this->groups[flow.owner]; group.columns.resize(qMax(group.columns.size(), qsizetype(flow.cellCount)));
            if (group.firstFlow < 0) group.firstFlow = index;
            for (int column = 0; column < flow.cellCount; ++column) {
                const auto &cell = content.cells[flow.firstCell + column]; qreal maximum = 0;
                this->eachTile(index, cell.start, cell.start + cell.length, 0, 0,
                    [&](int, int, qreal x, qreal, qreal width, qreal) { maximum = qMax(maximum, x + width); });
                group.columns[column] = qMax(group.columns[column], maximum + 24 * this->zoom);
            }
        }
        for (auto &group : this->groups) {
            for (auto width : group.columns) group.width += width;
            if (!group.columns.isEmpty() && group.firstFlow >= 0 && group.width < this->available(this->flow(group.firstFlow))) {
                const qreal minimum = this->available(this->flow(group.firstFlow));
                const qreal extra = (minimum - group.width) / group.columns.size();
                for (auto &column : group.columns) column += extra;
                group.width = minimum;
            }
        }
        qreal y = inset; int priorOwner = -1;
        for (int index = 0; index < content.flows.size(); ++index) {
            if (cancelled && cancelled->load()) return;
            const auto &flow = content.flows[index];
            if (priorOwner >= 0 && priorOwner != flow.owner) {
                auto &prior = this->groups[priorOwner];
                y += content.owners[priorOwner].code ? 12 * this->zoom : 0;
                if (prior.width > this->available(this->flow(prior.firstFlow))) y += 12;
                prior.height = y - prior.y; y += 16 * this->zoom;
            }
            if (flow.owner >= 0 && priorOwner != flow.owner) {
                this->groups[flow.owner].y = y;
                this->groups[flow.owner].firstFlow = index;
                if (content.owners[flow.owner].code) y += codeHeaderHeight() + 12 * this->zoom;
            }
            priorOwner = flow.owner;
            const auto spacing = visualTokens()["typography"].toObject()["reader"].toObject();
            if (flow.heading && index > 0) y += qMax(0, spacing["headingTopGap"].toInt() - spacing["paragraphGap"].toInt()) * this->zoom;
            Geometry geometry; geometry.y = y; geometry.first = int(this->chunks.size());
            if (flow.kind == Content::FlowKind::Text) {
                const int end = flow.start + flow.length; int start = flow.start;
                bool shortLine = flow.length <= 128;
                if (shortLine) {
                    for (int at = start; at < end; ++at) if (separator(content.text[at])) { shortLine = false; break; }
                    const auto image = std::lower_bound(content.images.cbegin(), content.images.cend(), start,
                        [](const Content::Image &entry, int position) { return entry.start < position; });
                    if (image != content.images.cend() && image->start < end) shortLine = false;
                    shortLine = shortLine && this->unwrappedLineHeight(index,start,end) <= this->lineHeight(flow) && this->measure(flow, start, flow.length) + 2 * this->lineHeight(flow) < this->available(flow);
                }
                if (shortLine) {
                    // A short single line needs neither a probe document nor a
                    // retained per-flow chunk. Its real document is built only
                    // when painted, hit-tested or queried by accessibility.
                    geometry.count = -1; geometry.height = this->lineHeight(flow); y += geometry.height;
                } else {
                bool bidi = false;
                for (int at = start; at < end; ++at) {
                    const auto direction = content.text[at].direction();
                    if (direction == QChar::DirR || direction == QChar::DirAL || direction == QChar::DirLRE
                        || direction == QChar::DirRLE || direction == QChar::DirLRO || direction == QChar::DirRLO
                        || direction == QChar::DirPDF || direction == QChar::DirLRI || direction == QChar::DirRLI
                        || direction == QChar::DirFSI || direction == QChar::DirPDI) { bidi = true; break; }
                }
                while (start < end) {
                    if (cancelled && cancelled->load()) return;
                    const int probeEnd = bidi ? end : this->safeEnd(start, FragmentCharacters, end);
                    auto doc = this->document(index, start, probeEnd, start, this->available(flow), true);
                    int consume = probeEnd; qreal height = doc->size().height();
                    const qreal pageHeight = bidi ? std::numeric_limits<qreal>::max() : qMax(256, qMin(1024, viewportSize.height() * 2));
                    int lastStart = -1; qreal lastY = 0;
                    for (auto block = doc->begin(); block.isValid(); block = block.next()) {
                        const auto layout = block.layout(); const auto rect = doc->documentLayout()->blockBoundingRect(block);
                        for (int lineIndex = 0; lineIndex < layout->lineCount(); ++lineIndex) {
                            const auto line = layout->lineAt(lineIndex); const int position = block.position() + line.textStart();
                            const qreal lineY = rect.y() + NativeDocument::lineSlotTop(block,line);
                            if (position > 0 && lineY >= pageHeight) { consume = doc->global(position); height = lineY; break; }
                            lastStart = position; lastY = lineY;
                        }
                        if (consume != probeEnd) break;
                    }
                    if (consume == probeEnd && probeEnd < end && lastStart > 0) { consume = doc->global(lastStart); height = lastY; }
                    if (consume <= start) throw std::runtime_error("fragment-no-progress");
                    this->chunks.append({index, start, consume, probeEnd, y, height}); y += height; start = consume;
                }
                geometry.count = int(this->chunks.size()) - geometry.first; geometry.height = y - geometry.y;
                }
                y += spacing[flow.heading ? "headingBottomGap" : flow.indent ? "listItemGap" : "paragraphGap"].toInt() * this->zoom;
            } else if (flow.kind == Content::FlowKind::Rule) { geometry.height = 16 * this->zoom; y += geometry.height; }
            else if (flow.kind == Content::FlowKind::CodeLine) {
                geometry.height = this->unwrappedHeight(index,flow.start,flow.start+flow.length); y += geometry.height;
                qreal maximum = 0;
                this->eachTile(index, flow.start, flow.start + flow.length, 0, 0,
                    [&](int, int, qreal x, qreal, qreal width, qreal) { maximum = qMax(maximum, x + width); });
                this->groups[flow.owner].width = qMax(this->groups[flow.owner].width, maximum + 32 * this->zoom);
            } else {
                qreal height = this->lineHeight(flow);
                for (int column = 0; column < flow.cellCount; ++column) {
                    const auto &cell = content.cells[flow.firstCell + column];
                    height = qMax(height,this->unwrappedHeight(index,cell.start,cell.start+cell.length));
                }
                geometry.height = height + 12 * this->zoom; y += geometry.height;
            }
            this->geometry.append(geometry);
        }
        if (priorOwner >= 0) {
            y += content.owners[priorOwner].code ? 12 * this->zoom : 0;
            auto &last = this->groups[priorOwner];
            if (last.width > this->available(this->flow(last.firstFlow))) y += 12;
            last.height = y - last.y;
        }
        this->totalHeight = y + inset; this->stats.chunks = int(this->chunks.size()); this->stats.flows = int(content.flows.size());
    } catch (const std::exception &) {
        error = QStringLiteral("预览排版失败，原文保持不变，请重试或减小文档后重试。");
        clearCache(); geometry.clear(); chunks.clear(); groups.clear();
    }
}

void NativePreviewView::rebuild(bool keepPosition) {
    const int oldOffset = keepPosition && d->current() && !d->geometry.isEmpty()
        ? verticalScrollBar()->value()==0 ? -1 : offsetAtPoint(QPoint(qRound(d->left + 1), 1)) : d->restoreOffset;
    d->restoreOffset = oldOffset;
    d->clearCache(); d->geometry.clear(); d->chunks.clear(); d->groups.clear(); d->error.clear();
    d->fonts.clear(); d->measurements.clear(); d->freeze();
    setStyleSheet(themedScrollBars(d->appearance));
    if (!d->content) return;
    const qreal inset = d->padding * d->zoom;
    const int maximum = d->readerSettings["maxWidth"].toInt();
    d->width = qMax(48.0, qMin(viewport()->width() - inset * 2, maximum * d->zoom));
    d->left = qMax(inset, (viewport()->width() - d->width) / 2);
    if (d->asynchronous) {
        ++d->layoutGeneration; d->planning = true; d->pendingPlan = true;
        if (d->cancelled) d->cancelled->store(true);
        const QPointer<NativePreviewView> alive(this); emit layoutStarted(); if (!alive) return;
        scheduleLayout();
        if (!alive) return;
        // A child show event can precede visibility of its ancestors. Retry
        // after the hierarchy settles, with this widget as lifetime context.
        QTimer::singleShot(0, this, [this] { scheduleLayout(); });
        updateControls(); viewport()->update(); return;
    }
    d->plan(viewport()->size());
    finishLayout(oldOffset, keepPosition);
}
void NativePreviewView::finishLayout(int offset, bool restore) {
    d->scrollMapped = d->error.isEmpty() && d->geometry.size() == d->content->flows.size();
    quint32 previous = 0;
    for (int index = 0; d->scrollMapped && index < d->content->flows.size(); ++index) {
        const auto source = d->sourceStart(index);
        d->scrollMapped = source >= previous && source < d->content->model.sourceBytes(); previous = source;
    }
    verticalScrollBar()->setPageStep(viewport()->height()); verticalScrollBar()->setSingleStep(qMax(1, qRound(28.8 * d->zoom)));
    verticalScrollBar()->setRange(0, qMax(0, qCeil(d->totalHeight) - viewport()->height()));
    const QPointer<NativePreviewView> alive(this);
    if (!d->error.isEmpty()) { const auto message = d->error; emit layoutFailed(message); }
    else {
        if (restore) { if (offset<0) verticalScrollBar()->setValue(0); else scrollToText(offset); }
        updateControls(); viewport()->update();
        const auto stamp = d->shown; emit layoutReady(stamp);
    }
    if (!alive) return;
    updateControls(); viewport()->update();
}
void NativePreviewView::scheduleLayout() {
    if (d->runningPlan || !d->pendingPlan || !d->content || !isVisible()) return;
    d->pendingPlan = false;
    d->plannedFor = {d->content, d->imageInfo, d->readerSettings, d->editorSettings, d->width, d->left,
                     d->zoom, d->dpr, QApplication::font()};
    if (d->reusablePlan && d->reusableFor.matches(d->plannedFor)) {
        d->stats.layoutCacheHit = true;
        const auto &plan = *d->reusablePlan;
        d->geometry = plan.geometry; d->groups = plan.groups; d->chunks = plan.chunks;
        d->totalHeight = plan.totalHeight;
        d->stats.flows = int(d->geometry.size()); d->stats.chunks = int(d->chunks.size());
        d->planning = false;
        finishLayout(d->restoreOffset, true);
        return;
    }
    d->reusablePlan.reset();
    d->stats.layoutCacheHit = false;
    d->runningPlan = true; const auto generation = d->layoutGeneration;
    auto cancelled = std::make_shared<std::atomic_bool>(false); d->cancelled = cancelled;
    // Frozen value-only inputs. Every QTextDocument is created and destroyed
    // on this worker; no QWidget, session or Appearance QObject is accessed.
    const auto content = d->content; const auto info = d->imageInfo;
    const auto colors = d->colors, accents = d->accents;
    const auto readerSettings = d->readerSettings, editorSettings = d->editorSettings;
    const qreal zoom = d->zoom, width = d->width, left = d->left, dpr = d->dpr;
    const int padding = d->padding; const auto size = viewport()->size();
    d->worker->setProperty("generation", QVariant::fromValue(generation));
    d->worker->setFuture(QtConcurrent::run([content, info, colors, accents, readerSettings, editorSettings, zoom, width, left, dpr, padding, size, cancelled] {
        State worker(nullptr, nullptr, padding);
        worker.content = content; worker.imageInfo = info; worker.colors = colors; worker.accents = accents;
        worker.readerSettings = readerSettings; worker.editorSettings = editorSettings;
        worker.zoom = zoom; worker.width = width; worker.left = left; worker.dpr = dpr; worker.cancelled = cancelled;
        worker.plan(size);
        auto result = std::make_shared<LayoutPlan>();
        result->geometry = std::move(worker.geometry); result->groups = std::move(worker.groups); result->chunks = std::move(worker.chunks);
        result->totalHeight = worker.totalHeight; result->layouts = worker.stats.layouts; result->error = worker.error;
        return result;
    }));
}

void NativePreviewView::paintEvent(QPaintEvent *) {
    QPainter painter(viewport()); painter.fillRect(viewport()->rect(), d->appearance->color("background"));
    if (!d->error.isEmpty()) {
        painter.setFont(uiFont()); painter.setPen(d->appearance->color("textSecondary"));
        painter.drawText(viewport()->rect().adjusted(24, 24, -24, -24), Qt::TextWordWrap, d->error); return;
    }
    if (d->planning) { painter.setFont(uiFont()); painter.setPen(d->appearance->color("textSecondary")); painter.drawText(viewport()->rect().adjusted(24, 24, -24, -24), Qt::AlignLeft | Qt::AlignTop, QStringLiteral("正在排版…")); return; }
    if (!d->content || d->geometry.isEmpty()) return;
    const auto &content = *d->content; const qreal scroll = verticalScrollBar()->value();
    const auto selectionStart = qMin(d->anchor, d->cursor), selectionEnd = qMax(d->anchor, d->cursor);
    const auto draw = [&](int flowIndex, int start, int end, int probeEnd, qreal x, qreal y, qreal width, qreal height) {
        QRectF surface(x, y - scroll, width, height);
        if (!surface.intersects(viewport()->rect())) return;
        auto *doc = d->cachedDocument(flowIndex, start, probeEnd, end, width, content.flows[flowIndex].kind == Content::FlowKind::Text ? 0 : height);
        QAbstractTextDocumentLayout::PaintContext context;
        context.clip = QRectF(qMax(0.0, -x), qMax(0.0, scroll - y), viewport()->width(), qMin(height, viewport()->height() + scroll - y));
        context.palette = palette(); context.palette.setColor(QPalette::Text, d->appearance->color("text"));
        const int selectableStart = qMax(start, content.flows[flowIndex].start + int(content.flows[flowIndex].markerLength));
        if (selectionStart < end && selectionEnd > selectableStart) {
            QAbstractTextDocumentLayout::Selection selected;
            selected.cursor = QTextCursor(doc); selected.cursor.setPosition(doc->local(qMax(selectableStart, selectionStart)));
            selected.cursor.setPosition(doc->local(qMin(end, selectionEnd), true), QTextCursor::KeepAnchor);
            selected.format.setBackground(d->appearance->accentColor("soft")); selected.format.setForeground(d->appearance->accentColor("softForeground"));
            context.selections.append(selected);
        }
        painter.save(); painter.setClipRect(surface, Qt::IntersectClip); painter.translate(x, y - scroll); doc->documentLayout()->draw(&painter, context); painter.restore();
    };
    for (int i = d->flowAtY(scroll); i < content.flows.size() && d->geometry[i].y < scroll + viewport()->height(); ++i) {
        const auto &flow = content.flows[i]; const auto &geometry = d->geometry[i];
        if (!flow.quote) continue;
        painter.fillRect(d->quoteRect(i).translated(0,-scroll), d->appearance->color("quoteSurface"));
    }
    // Shared code surfaces and table borders are independent of cached text.
    for (int owner = 0; owner < d->groups.size(); ++owner) {
        const auto &group = d->groups[owner];
        if (group.firstFlow < 0 || group.y + group.height < scroll || group.y > scroll + viewport()->height()) continue;
        const auto &flow = d->flow(group.firstFlow); const qreal x = d->x(group.firstFlow), width = d->available(flow);
        if (content.owners[owner].code) {
            painter.setPen(QPen(d->appearance->color("border"), 1)); painter.setBrush(d->appearance->color("codeSurface"));
            painter.drawRoundedRect(QRectF(x, group.y - scroll, width, group.height), 8 * d->zoom, 8 * d->zoom);
            painter.drawLine(QPointF(x, group.y - scroll + codeHeaderHeight()), QPointF(x + width, group.y - scroll + codeHeaderHeight()));
            painter.setPen(d->appearance->color("textSecondary")); painter.setFont(uiFont(visualTokens()["typography"].toObject()["secondary"].toObject()["size"].toInt()));
            const auto node = content.model.node(content.owners[owner].node);
            const qreal inset = visualTokens()["controls"].toObject()["contentInset"].toDouble();
            const auto copy = codeCopyRect(x,group.y-scroll,width);
            const QRectF label(x+inset,group.y-scroll,qMax(0.0,copy.left()-inset-(x+inset)),codeHeaderHeight());
            if (label.width()>0) painter.drawText(label,Qt::AlignVCenter,painter.fontMetrics().elidedText(decodeUtf8Literal(content.model.text(node)),Qt::ElideRight,qFloor(label.width())));
        }
    }
    int index = d->flowAtY(scroll);
    for (; index < content.flows.size() && d->geometry[index].y <= scroll + viewport()->height(); ++index) {
        const auto &flow = content.flows[index]; const auto &geometry = d->geometry[index];
        const qreal x = d->x(index), width = d->available(flow);
        if (geometry.y + geometry.height < scroll) continue;
        if (flow.quote) {
            const auto quote = d->quoteRect(index).translated(0,-scroll);
            painter.setPen(QPen(d->appearance->color("textSecondary"), 3 * d->zoom));
            painter.drawLine(quote.topLeft(),quote.bottomLeft());
        }
        if (flow.kind == Content::FlowKind::Rule) {
            painter.setPen(QPen(d->appearance->color("border"), 1)); painter.drawLine(QPointF(x, geometry.y - scroll + 8 * d->zoom), QPointF(x + width, geometry.y - scroll + 8 * d->zoom));
        } else if (flow.kind == Content::FlowKind::Text) {
            if (geometry.count < 0) draw(index, flow.start, flow.start + flow.length, flow.start + flow.length, x, geometry.y, width, geometry.height);
            for (int part = 0; part < geometry.count; ++part) {
                const auto &chunk = d->chunks[geometry.first + part];
                draw(index, chunk.start, chunk.end, chunk.probeEnd, x, chunk.y, width, chunk.height);
            }
        } else {
            const qreal offset = d->offsetX(flow.owner);
            painter.save(); painter.setClipRect(QRectF(x, geometry.y - scroll, width, geometry.height));
            if (flow.kind == Content::FlowKind::CodeLine) {
                d->eachTile(index, flow.start, flow.start + flow.length, x + 16 * d->zoom - offset, geometry.y,
                    [&](int from, int to, qreal atX, qreal atY, qreal tileWidth, qreal height) { draw(index, from, to, to, atX, atY, qMax(1.0, tileWidth + 1), height); });
            } else {
                qreal atX = x - offset; const auto &columns = d->groups[flow.owner].columns;
                for (int column = 0; column < flow.cellCount; ++column) {
                    const qreal cellWidth = columns[column]; const auto &cell = content.cells[flow.firstCell + column];
                    if (atX + cellWidth >= x && atX <= x + width) {
                        painter.setPen(QPen(d->appearance->color("border"), 1));
                        painter.setBrush(flow.header ? d->appearance->color("quoteSurface") : (index - d->groups[flow.owner].firstFlow) % 2 == 0 ? d->appearance->color("tableStripe") : d->appearance->color("background"));
                        painter.fillRect(QRectF(atX, geometry.y - scroll, cellWidth, geometry.height), flow.header ? d->appearance->color("quoteSurface") : (index - d->groups[flow.owner].firstFlow) % 2 == 0 ? d->appearance->color("tableStripe") : d->appearance->color("background"));
                        painter.drawLine(QPointF(atX, geometry.y - scroll + .5), QPointF(atX + cellWidth, geometry.y - scroll + .5));
                        painter.drawLine(QPointF(atX + .5, geometry.y - scroll), QPointF(atX + .5, geometry.y + geometry.height - scroll));
                        if (column + 1 == flow.cellCount) painter.drawLine(QPointF(atX + cellWidth - .5, geometry.y - scroll), QPointF(atX + cellWidth - .5, geometry.y + geometry.height - scroll));
                        if (index + 1 == content.flows.size() || content.flows[index + 1].owner != flow.owner)
                            painter.drawLine(QPointF(atX, geometry.y + geometry.height - scroll - .5), QPointF(atX + cellWidth, geometry.y + geometry.height - scroll - .5));
                        const qreal contentX = d->cellX(index, column, atX);
                        painter.save(); painter.setClipRect(QRectF(atX + 1, geometry.y - scroll + 1, cellWidth - 2, geometry.height - 2), Qt::IntersectClip);
                        d->eachTile(index, cell.start, cell.start + cell.length, contentX, geometry.y + 6 * d->zoom,
                            [&](int from, int to, qreal partX, qreal partY, qreal tileWidth, qreal height) { draw(index, from, to, to, partX, partY, qMax(1.0, tileWidth + 1), height); });
                        painter.restore();
                    }
                    atX += cellWidth;
                }
            }
            painter.restore();
        }
    }
    if (keyboardOutlineVisible()
        && d->focusedAction >= 0 && d->focusedAction < content.actions.size()) {
        const auto &action = content.actions[d->focusedAction]; QRect rect;
        if (action.copyCode) {
            const auto button = d->buttons.value(int(action.node)); if (button) rect = button->geometry().adjusted(2, 2, -2, -2);
        } else {
            rect = characterRect(action.start).united(characterRect(qMax(action.start, action.start + action.length - 1)));
            rect.translate(-viewport()->mapToGlobal(QPoint())); rect.adjust(-2, -2, 2, 2);
        }
        if (rect.isValid()) { painter.setBrush(Qt::NoBrush); painter.setPen(QPen(d->appearance->accentColor(), 2)); painter.drawRoundedRect(rect, 3, 3); }
    }
}

void NativePreviewView::updateControls() {
    for (auto *button : d->buttons) button->hide();
    for (auto *bar : d->scrollbars) bar->hide();
    if (!d->current() || d->geometry.isEmpty()) return;
    const qreal scroll = verticalScrollBar()->value();
    for (int owner = 0; owner < d->groups.size(); ++owner) {
        const auto &group = d->groups[owner];
        if (group.firstFlow < 0 || group.y + group.height < scroll || group.y > scroll + viewport()->height()) continue;
        const qreal x = d->x(group.firstFlow), width = d->available(d->flow(group.firstFlow));
        const auto &record = d->content->owners[owner];
        if (record.code && group.y + codeHeaderHeight() > scroll && group.y < scroll + viewport()->height()) {
            auto *button = d->buttons.value(int(record.node));
            if (!button) {
                button = new SharedButton({}, QStringLiteral("nativeCodeCopy"), d->appearance, viewport());button->setSymbol("copy");
                button->setProperty("previewNode", record.node); button->setAccessibleName(QStringLiteral("复制代码")); button->setToolTip(QStringLiteral("复制代码"));
                button->setFocusPolicy(Qt::NoFocus); d->buttons.insert(int(record.node), button);
                connect(button, &QPushButton::clicked, this, [this, node = record.node, snapshot = d->shown] {
                    if (!d->current() || d->shown != snapshot) return;
                    for (int index = 0; index < d->content->actions.size(); ++index)
                        if (d->content->actions[index].node == node && d->content->actions[index].copyCode) { activateAction(index); break; }
                });
            }
            const auto hit = visualTokens()["controls"].toObject()["iconButtonHit"].toInt(); button->setFixedSize(hit,hit);
            const auto copy = codeCopyRect(x,group.y-scroll,width);
            button->setGeometry(qRound(copy.left()),qRound(copy.top()),hit,hit); button->show();
        }
        if (group.width > width && group.y + group.height - 12 >= scroll && group.y + group.height <= scroll + viewport()->height() + 12) {
            auto *bar = d->scrollbars.value(owner);
            if (!bar) {
                bar = new QScrollBar(Qt::Horizontal, viewport()); bar->setAccessibleName(record.code ? QStringLiteral("代码横向滚动") : QStringLiteral("表格横向滚动"));
                d->scrollbars.insert(owner, bar);
                connect(bar, &QScrollBar::valueChanged, this, [this, owner](int value) { d->horizontal[owner] = value; viewport()->update(); });
            }
            bar->setGeometry(qRound(x), qRound(group.y + group.height - scroll - 12), qRound(width), 12);
            bar->setRange(0, qMax(0, qCeil(group.width - width))); bar->setPageStep(qRound(width)); bar->setValue(qRound(d->horizontal.value(owner))); bar->show();
        }
    }
    // Only visible controls survive. These objects never accumulate while a
    // long document is toured; selection and logical actions live elsewhere.
    for (auto it = d->buttons.begin(); it != d->buttons.end();) {
        if (it.value()->isHidden()) { it.value()->setEnabled(false); it.value()->deleteLater(); it = d->buttons.erase(it); } else ++it;
    }
    for (auto it = d->scrollbars.begin(); it != d->scrollbars.end();) {
        if (it.value()->isHidden()) { it.value()->setEnabled(false); it.value()->deleteLater(); it = d->scrollbars.erase(it); } else ++it;
    }
}

QString NativePreviewView::selectedText() const {
    if (!d->content) return {};
    const int first=qMin(d->anchor,d->cursor),last=qMax(d->anchor,d->cursor);QString result;int at=first;
    for(const auto &flow:d->content->flows){if(flow.start>=last)break;if(!flow.markerLength||flow.start+flow.markerLength<=at)continue;const int markerEnd=qMin(last,flow.start+int(flow.markerLength));if(flow.start>at)result+=d->content->text.mid(at,flow.start-at);at=qMax(at,markerEnd);}
    if(at<last)result+=d->content->text.mid(at,last-at);return result;
}
void NativePreviewView::setSelection(int anchor, int cursor) {
    if (!d->content || !boundary(d->content->text, anchor) || !boundary(d->content->text, cursor)) return;
    const auto selectable=[&](int position){auto it=std::upper_bound(d->content->flows.cbegin(),d->content->flows.cend(),position,[](int p,const Content::Flow&f){return p<f.start;});if(it!=d->content->flows.cbegin()){--it;if(position<it->start+it->markerLength)position=it->start+it->markerLength;}return position;};anchor=selectable(anchor);cursor=selectable(cursor);
#ifdef Q_OS_MACOS
    if (cursor < d->accessibleReadingStart) d->accessibleReadingStart = 0;
#endif
    if (anchor == d->anchor && cursor == d->cursor) return;
    d->anchor = anchor; d->cursor = cursor;
    const QPointer<NativePreviewView> alive(this); const auto snapshot = d->shown;
    emit selectionChanged(); if (!alive || d->shown != snapshot) return;
    viewport()->update();
#ifdef Q_OS_MACOS
    auto *accessible = QAccessible::queryAccessibleInterface(this);
    if (!accessible || !accessible->child(0)) return;
    QAccessibleTextSelectionEvent event(accessible->child(0), qMin(anchor, cursor), qMax(anchor, cursor));
#else
    QAccessibleTextSelectionEvent event(this, qMin(anchor, cursor), qMax(anchor, cursor));
#endif
    QAccessible::updateAccessibility(&event);
#ifdef Q_OS_MACOS
    if (!alive || d->shown != snapshot || !d->accessibleReadingStart)
        return;
    if (auto *focused = accessible->focusChild(); focused && focused->textInterface()) {
        const int start = d->accessibleReadingStart;
        QAccessibleTextSelectionEvent selection(focused, qMax(0, qMin(anchor, cursor) - start),
                                                 qMax(anchor, cursor) - start);
        QAccessible::updateAccessibility(&selection);
    }
#endif
}
QPair<int, int> NativePreviewView::selection() const { return {d->anchor, d->cursor}; }
void NativePreviewView::copy() { if (d->current() && d->anchor != d->cursor) emit copyTextRequested(selectedText()); }
void NativePreviewView::selectAll() { if (d->content) setSelection(0, int(d->content->text.size())); }

bool NativePreviewView::activateAction(int index, bool followFocus) {
    if (d->actionValidator && !d->actionValidator(d->shown)) return false;
    d->keyboardOutline = false; InputModality::forApplication()->clear(); viewport()->update();
    if (!d->current() || index < 0 || index >= d->content->actions.size()) return false;
    const auto action = d->content->actions[index];
    if (action.copyCode) { emit copyTextRequested(d->content->text.mid(action.start, action.length)); return true; }
    if (!d->content->navigationAvailable || !d->content->model.referencesComplete()) { emit navigationMessage(QStringLiteral("引用分析不完整，暂不能打开链接。")); return false; }
    const auto node = d->content->model.node(action.node); const auto target = decodeUtf8Literal(d->content->model.text(node));
    if (target.startsWith('#')) {
        const auto bytes = target.toUtf8(); const QByteArray document("document.md");
        auto buffer = xdnote_workspace_resolve(reinterpret_cast<const unsigned char *>(document.constData()), std::size_t(document.size()), reinterpret_cast<const unsigned char *>(bytes.constData()), std::size_t(bytes.size()));
        const auto object = buffer.status == 0 ? QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char *>(buffer.data), qsizetype(buffer.length))).object() : QJsonObject();
        xdnote_markdown_free(&buffer);
        if (object.value("ok").toBool())
            return navigateToHeading(object.value("fragment").toString(), d->shown, followFocus);
        emit navigationMessage(QStringLiteral("链接中的标题标识无效。")); return false;
    } else if (d->localDocumentsAdmitted && !target.isEmpty() && !target.startsWith('/') && !target.contains(':') && !target.contains('\\')) {
        const auto snapshot = d->shown; emit documentLinkRequested(target, snapshot); return true;
    }
    emit navigationMessage(QStringLiteral("此链接不属于当前允许的本地文档导航。")); return false;
}
bool NativePreviewView::navigateToHeading(const QString &fragment, const NativePreviewStamp &stamp, bool followFocus) {
    if (!d->current() || stamp != d->shown) return false;
    const QString requested = fragment; const auto encoded = requested.toUtf8();
    for (const auto &heading : d->content->headings)
        if (d->content->model.text(d->content->model.node(heading.node)) == QByteArrayView(encoded)) {
            const int position = heading.position;
            const auto snapshot = d->shown;
            const QPointer<NativePreviewView> alive(this);
            scrollToText(position);
            if (!alive || d->shown != snapshot) return true;
            if (followFocus) {
                d->focusedAction = -1;
#ifdef Q_OS_MACOS
                d->accessibleReadingStart = position;
#endif
                setSelection(position, position);
                if (!alive || d->shown != snapshot) return true;
                setFocus(Qt::OtherFocusReason);
                if (!alive || d->shown != snapshot) return true;
                notifyAccessibleFocus();
#ifdef Q_OS_MACOS
                if (!alive || d->shown != snapshot) return true;
                QTimer::singleShot(0, this, [this, snapshot, position] {
                    if (d->shown == snapshot && d->cursor == position && d->focusedAction < 0
                        && isVisible() && hasFocus())
                        notifyMacPreviewNavigation(this);
                });
#endif
            }
            if (alive && d->shown == snapshot) emit fragmentNavigated(requested);
            return true;
        }
    emit navigationMessage(QStringLiteral("未找到标题：%1").arg(fragment.left(120))); return false;
}

QRect NativePreviewView::characterRect(int offset) {
    if (!d->content || d->geometry.isEmpty() || !boundary(d->content->text, offset)) return {};
    const int index = d->flowAt(offset); const auto &flow = d->flow(index); const auto &geometry = d->geometry[index];
    QRectF result; const qreal x = d->x(index), scroll = verticalScrollBar()->value();
    if (flow.kind == Content::FlowKind::Text) {
        if (geometry.count < 0) {
            auto *doc = d->cachedDocument(index, flow.start, flow.start + flow.length, flow.start + flow.length, d->available(flow));
            result = d->positionRect(doc, qMin(offset, flow.start + flow.length), x, geometry.y - scroll);
        }
        const Chunk *found = nullptr;
        for (int part = 0; part < geometry.count; ++part) {
            const auto &chunk = d->chunks[geometry.first + part];
            if (offset >= chunk.start && offset <= chunk.end) { found = &chunk; if (offset < chunk.end) break; }
        }
        if (found) {
            auto *doc = d->cachedDocument(index, found->start, found->probeEnd, found->end, d->available(flow));
            result = d->positionRect(doc, qMin(offset, found->end), x, found->y - scroll);
        }
    } else if (flow.kind == Content::FlowKind::CodeLine || flow.kind == Content::FlowKind::TableRow) {
        int start = flow.start, end = flow.start + flow.length;
        qreal atX = x + 16 * d->zoom - d->offsetX(flow.owner), atY = geometry.y;
        if (flow.kind == Content::FlowKind::TableRow) {
            atX = x - d->offsetX(flow.owner); atY += 6 * d->zoom;
            for (int column = 0; column < flow.cellCount; ++column) {
                const auto &cell = d->content->cells[flow.firstCell + column];
                if (offset >= cell.start && offset <= cell.start + cell.length) { start = cell.start; end = cell.start + cell.length; atX = d->cellX(index, column, atX); break; }
                atX += d->groups[flow.owner].columns[column];
            }
        }
        d->eachTile(index, start, end, atX, atY, [&](int from, int to, qreal tileX, qreal tileY, qreal width, qreal height) {
            if (offset >= from && offset <= to && result.isEmpty()) {
                auto *doc = d->cachedDocument(index, from, to, to, qMax(1.0, width + 1), height);
                result = d->positionRect(doc, offset, tileX, tileY - scroll);
            }
        });
    }
    if (!result.isValid()) result = QRectF(x, geometry.y - scroll, 1, d->lineHeight(flow));
    auto rect = result.toAlignedRect(); rect.translate(viewport()->mapToGlobal(QPoint())); return rect;
}

int NativePreviewView::offsetAtPoint(const QPoint &point) {
    if (!d->content || d->geometry.isEmpty()) return 0;
    const qreal y = point.y() + verticalScrollBar()->value(); const int index = d->flowAtY(y);
    const auto &flow = d->flow(index); const auto &geometry = d->geometry[index]; const qreal x = d->x(index);
    if (flow.kind == Content::FlowKind::Text) {
        if (geometry.count < 0) {
            auto *doc = d->cachedDocument(index, flow.start, flow.start + flow.length, flow.start + flow.length, d->available(flow));
            const int local = doc->documentLayout()->hitTest(QPointF(point.x() - x, y - geometry.y), Qt::FuzzyHit);
            return qBound(flow.start, doc->global(qMax(0, local)), flow.start + flow.length);
        }
        for (int part = 0; part < geometry.count; ++part) {
            const auto &chunk = d->chunks[geometry.first + part];
            if (y <= chunk.y + chunk.height || part + 1 == geometry.count) {
                auto *doc = d->cachedDocument(index, chunk.start, chunk.probeEnd, chunk.end, d->available(flow));
                const int local = doc->documentLayout()->hitTest(QPointF(point.x() - x, y - chunk.y), Qt::FuzzyHit);
                return qBound(chunk.start, doc->global(qMax(0, local)), chunk.end);
            }
        }
    } else {
        int start = flow.start, end = flow.start + flow.length;
        qreal atX = x + 16 * d->zoom - d->offsetX(flow.owner), atY = geometry.y;
        if (flow.kind == Content::FlowKind::TableRow) {
            atX = x - d->offsetX(flow.owner); atY += 6 * d->zoom;
            for (int column = 0; column < flow.cellCount; ++column) {
                const auto &cell = d->content->cells[flow.firstCell + column]; const auto width = d->groups[flow.owner].columns[column];
                if (point.x() <= atX + width || column + 1 == flow.cellCount) { start = cell.start; end = cell.start + cell.length; atX = d->cellX(index, column, atX); break; }
                atX += width;
            }
        }
        int result = end; bool found = false;
        d->eachTile(index, start, end, atX, atY, [&](int from, int to, qreal tileX, qreal tileY, qreal width, qreal height) {
            if (!found && point.x() <= tileX + width && y >= tileY && y <= tileY + height) {
                auto *doc = d->cachedDocument(index, from, to, to, qMax(1.0, width + 1), height);
                result = doc->global(qMax(0, doc->documentLayout()->hitTest(QPointF(point.x() - tileX, y - tileY), Qt::FuzzyHit))); found = true;
            }
        });
        return result;
    }
    return flow.start;
}
QRect NativePreviewView::linkClipRect(int offset) const
{
    const QPoint origin = viewport()->mapToGlobal(QPoint());
    const QRect visible(origin, viewport()->size());
    if (!d->content || d->geometry.isEmpty())
        return visible;
    const int index = d->flowAt(offset);
    const auto &flow = d->flow(index);
    if (flow.kind != Content::FlowKind::TableRow)
        return visible;
    const QRect table(origin.x() + qRound(d->x(index)), origin.y(), qRound(d->available(flow)), visible.height());
    return visible.intersected(table);
}

void NativePreviewView::revealAccessibleLink(int start, int end, bool navigation)
{
    if (!d->content || d->geometry.isEmpty())
        return;
    const auto &flow = d->flow(d->flowAt(start));
    if (flow.kind == Content::FlowKind::TableRow) {
        const QRect clip = linkClipRect(start);
        const QRect bounds = characterRect(start).united(characterRect(end));
        const int delta = bounds.width() > clip.width() || bounds.left() < clip.left()
            ? bounds.left() - clip.left() : qMax(0, bounds.right() - clip.right());
        if (delta) {
            const qreal maximum = qMax(0.0, d->groups[flow.owner].width - d->available(flow));
            d->horizontal[flow.owner] = qBound(0.0, d->offsetX(flow.owner) + delta, maximum);
            updateControls();
            viewport()->update();
        }
    }
    scrollToText(start, navigation);
}

void NativePreviewView::scrollToText(int offset, bool navigation) {
    if (!d->content || d->geometry.isEmpty() || !boundary(d->content->text, offset)) return;
    const auto rectangle = characterRect(offset); const int relative = rectangle.y() - viewport()->mapToGlobal(QPoint()).y();
    const QPointer<NativePreviewView> alive(this);
    verticalScrollBar()->setValue(verticalScrollBar()->value() + relative);
    if (alive && navigation && ready()) emit verticalNavigationRequested();
}
QPointF NativePreviewView::readingPosition() const { return {0, qreal(verticalScrollBar()->value())}; }
void NativePreviewView::restoreReadingPosition(const QPointF &position) { verticalScrollBar()->setValue(qRound(position.y())); }
std::optional<NativePreviewView::ScrollSpan> NativePreviewView::scrollSpanForSource(quint32 byte, const NativePreviewStamp &stamp) const {
    if (!ready() || !d->scrollMapped || stamp != d->shown || byte > d->content->model.sourceBytes()) return {};
    const auto &flows = d->content->flows;
    const auto right = std::upper_bound(flows.cbegin(), flows.cend(), byte,
        [this](quint32 source, const Content::Flow &entry) { return source < d->content->model.node(entry.node).sourceStart; });
    return d->scrollSpan(int(right - flows.cbegin()));
}
std::optional<NativePreviewView::ScrollSpan> NativePreviewView::scrollSpanAtY(qreal y, const NativePreviewStamp &stamp) const {
    if (!ready() || !d->scrollMapped || stamp != d->shown || !std::isfinite(y) || y < 0 || y > d->totalHeight) return {};
    const auto &flows = d->content->flows;
    auto right = std::upper_bound(flows.cbegin(), flows.cend(), y,
        [this, &flows](qreal at, const Content::Flow &entry) { return at < d->scrollY(int(&entry - flows.constData())); });
    if (right == flows.cbegin() && !flows.isEmpty() && d->sourceStart(0) == 0)
        right = std::upper_bound(flows.cbegin(), flows.cend(), quint32(0),
            [this](quint32 source, const Content::Flow &entry) { return source < d->content->model.node(entry.node).sourceStart; });
    return d->scrollSpan(int(right - flows.cbegin()));
}
void NativePreviewView::resizeEvent(QResizeEvent *event) { QAbstractScrollArea::resizeEvent(event); rebuild(true); }
void NativePreviewView::showEvent(QShowEvent *event) {
    QAbstractScrollArea::showEvent(event);
#ifdef Q_OS_MACOS
    QTimer::singleShot(0, this, [this] { if (isVisible()) setMacPreviewLinkRotor(this, true); });
#endif
    if (d->asynchronous) rebuild(true);
}
void NativePreviewView::hideEvent(QHideEvent *event) {
    QAbstractScrollArea::hideEvent(event);
#ifdef Q_OS_MACOS
    d->accessibleReadingStart = 0;
    setMacPreviewLinkRotor(this, false);
#endif
    if (d->asynchronous) rebuild(true);
}
void NativePreviewView::scrollContentsBy(int, int) { updateControls(); viewport()->update(); }

void NativePreviewView::mousePressEvent(QMouseEvent *event) {
    d->keyboardOutline = false; InputModality::forApplication()->clear();
    if (event->button() != Qt::LeftButton || !d->current()) { QAbstractScrollArea::mousePressEvent(event); return; }
#ifdef Q_OS_MACOS
    d->accessibleReadingStart = 0;
#endif
    setFocus(Qt::MouseFocusReason); const int offset = offsetAtPoint(event->position().toPoint());
    d->pressedAction = actionAtPoint(event->position().toPoint());
    d->dragging = true;
    setSelection(event->modifiers() & Qt::ShiftModifier ? d->anchor : offset, offset); event->accept();
}
void NativePreviewView::mouseMoveEvent(QMouseEvent *event) {
    if (!d->current()) return;
    if (d->dragging && (event->buttons() & Qt::LeftButton)) {
        const QPointer<NativePreviewView> alive(this); const auto before = verticalScrollBar()->value();
        if (event->position().y() < 0) verticalScrollBar()->setValue(verticalScrollBar()->value() - verticalScrollBar()->singleStep());
        else if (event->position().y() > viewport()->height()) verticalScrollBar()->setValue(verticalScrollBar()->value() + verticalScrollBar()->singleStep());
        if (!alive) return;
        setSelection(d->anchor, offsetAtPoint(event->position().toPoint()));
        if (alive && verticalScrollBar()->value() != before) emit verticalNavigationRequested();
    } else {
        viewport()->setCursor(actionAtPoint(event->position().toPoint()) >= 0 ? Qt::PointingHandCursor : Qt::IBeamCursor);
        const int offset = offsetAtPoint(event->position().toPoint());
        auto image = std::upper_bound(d->content->images.cbegin(), d->content->images.cend(), offset,
            [](int position, const Content::Image &entry) { return position < entry.start; });
        QString tooltip;
        if (image != d->content->images.cbegin()) { --image; if (offset < image->start + image->length && !d->imageInfo.contains(int(image->index))) tooltip = previewImageReason(*image) + QStringLiteral("：") + previewImageLabel(*d->content, *image); }
        viewport()->setToolTip(tooltip);
    }
}
void NativePreviewView::mouseReleaseEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton) {
        const int action = d->pressedAction; d->dragging = false; d->pressedAction = -1;
        if (action >= 0 && d->anchor == d->cursor && d->current()) activateAction(action);
    }
    event->accept();
}
void NativePreviewView::mouseDoubleClickEvent(QMouseEvent *event) {
    if (!d->current()) return;
    const int offset = offsetAtPoint(event->position().toPoint());
    QTextBoundaryFinder finder(QTextBoundaryFinder::Word, d->content->text); finder.setPosition(offset);
    const int start = finder.toPreviousBoundary(); finder.setPosition(offset); const int end = finder.toNextBoundary();
    d->pressedAction = -1; setSelection(qMax(0, start), end < 0 ? int(d->content->text.size()) : end);
}
int NativePreviewView::actionAtPoint(const QPoint &point) {
    if (!d->current()) return -1;
    const int offset = offsetAtPoint(point);
    auto it = std::upper_bound(d->content->actions.cbegin(), d->content->actions.cend(), offset,
        [](int at, const Content::Action &action) { return at < action.start; });
    const auto global = viewport()->mapToGlobal(point);
    while (it != d->content->actions.cbegin()) {
        --it;
        if (it->start + it->length < offset) break;
        if (it->copyCode || it->length == 0) continue;
        const int at = qBound(it->start, offset, it->start + it->length - 1);
        if (boundary(d->content->text, at) && characterRect(at).contains(global)) return int(it - d->content->actions.cbegin());
        int previous = qMin(offset - 1, it->start + it->length - 1);
        if (previous > it->start && !boundary(d->content->text, previous)) --previous;
        if (previous >= it->start && characterRect(previous).contains(global)) return int(it - d->content->actions.cbegin());
    }
    return -1;
}
void NativePreviewView::notifyAccessibleFocus()
{
    if (auto *reader = QAccessible::queryAccessibleInterface(this)) {
        auto *focused = reader->focusChild();
        QAccessibleEvent event(focused ? focused : reader, QAccessible::Focus);
        QAccessible::updateAccessibility(&event);
    }
}

bool NativePreviewView::focusNextPrevChild(bool next) {
    if (!d->current() || d->content->actions.isEmpty()) return QAbstractScrollArea::focusNextPrevChild(next);
    const int target = d->focusedAction < 0 ? (next ? 0 : int(d->content->actions.size()) - 1) : d->focusedAction + (next ? 1 : -1);
    if (target < 0 || target >= d->content->actions.size()) { d->focusedAction = -1; d->keyboardOutline = false; return QAbstractScrollArea::focusNextPrevChild(next); }
    d->focusedAction = target; d->keyboardOutline = InputModality::forApplication()->keyboardNavigation();
    const auto action = d->content->actions[target];
    const auto snapshot = d->shown;
    const QPointer<NativePreviewView> alive(this);
    if (action.copyCode) {
        for (int owner = 0; owner < d->content->owners.size(); ++owner) if (d->content->owners[owner].node == action.node) {
            verticalScrollBar()->setValue(qRound(d->groups[owner].y)); break;
        }
    } else revealAccessibleLink(action.start, qMax(action.start, action.start + action.length - 1), false);
    if (!alive || d->shown != snapshot) return true;
    setFocus(next ? Qt::TabFocusReason : Qt::BacktabFocusReason);
    if (!alive || d->shown != snapshot) return true;
    // The QWidget may already own focus while Tab moves between virtual links.
    notifyAccessibleFocus();
    if (!alive || d->shown != snapshot) return true;
    viewport()->update(); emit verticalNavigationRequested(); return true;
}
void NativePreviewView::keyPressEvent(QKeyEvent *event) {
    if (!d->current()) { QAbstractScrollArea::keyPressEvent(event); return; }
    if (event->matches(QKeySequence::Copy)) { copy(); event->accept(); return; }
    if (event->matches(QKeySequence::SelectAll)) { selectAll(); event->accept(); return; }
    if (event->key() == Qt::Key_Escape) { d->keyboardOutline = false; d->dragging = false; d->pressedAction = -1; InputModality::forApplication()->clear(); viewport()->update(); event->accept(); return; }
    if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter || event->key() == Qt::Key_Space) && d->focusedAction >= 0) {
        activateAction(d->focusedAction, true); event->accept(); return;
    }
    const bool shift = event->modifiers() & Qt::ShiftModifier, control = event->modifiers() & Qt::ControlModifier;
    int position = d->cursor;
    if (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right) {
        QTextBoundaryFinder finder(control ? QTextBoundaryFinder::Word : QTextBoundaryFinder::Grapheme, d->content->text); finder.setPosition(position);
        position = event->key() == Qt::Key_Left ? finder.toPreviousBoundary() : finder.toNextBoundary();
        position = qBound(0, position < 0 && event->key() == Qt::Key_Right ? int(d->content->text.size()) : position, int(d->content->text.size()));
    } else if (event->key() == Qt::Key_Home) position = control ? 0 : d->flow(d->flowAt(position)).start;
    else if (event->key() == Qt::Key_End) { const auto &flow = d->flow(d->flowAt(position)); position = control ? int(d->content->text.size()) : flow.start + flow.length; }
    else { QAbstractScrollArea::keyPressEvent(event); return; }
    const QPointer<NativePreviewView> alive(this);
    setSelection(shift ? d->anchor : position, position); if (alive) scrollToText(position, true); event->accept();
}
void NativePreviewView::focusOutEvent(QFocusEvent *event) {
    d->keyboardOutline = false; d->dragging = false; d->pressedAction = -1;
#ifdef Q_OS_MACOS
    d->accessibleReadingStart = 0;
#endif
    viewport()->update();
    QAbstractScrollArea::focusOutEvent(event);
}
void NativePreviewView::wheelEvent(QWheelEvent *event) {
    d->keyboardOutline = false; InputModality::forApplication()->clear();
    if (d->current() && !d->geometry.isEmpty() && ((event->modifiers() & Qt::ShiftModifier) || event->angleDelta().x() != 0 || event->pixelDelta().x() != 0)) {
        const int index = d->flowAtY(event->position().y() + verticalScrollBar()->value()); const auto &flow = d->flow(index);
        if (flow.owner >= 0) {
            const qreal maximum = qMax(0.0, d->groups[flow.owner].width - d->available(flow));
            const qreal delta = !event->pixelDelta().isNull() ? event->pixelDelta().x() : event->angleDelta().x() != 0 ? event->angleDelta().x() / 2.0 : event->angleDelta().y() / 2.0;
            d->horizontal[flow.owner] = qBound(0.0, d->offsetX(flow.owner) - delta, maximum);
            updateControls(); viewport()->update(); event->accept(); return;
        }
    }
    QAbstractScrollArea::wheelEvent(event);
    if (ready()) emit verticalNavigationRequested();
}
void NativePreviewView::contextMenuEvent(QContextMenuEvent *event) {
    const QPointer<NativePreviewView> alive(this);
    QPointer<SharedMenu> menu = new SharedMenu(d->appearance, this); menu->setObjectName("readingContextMenu");
    auto *copy = menu->addAction(themedIcon("copy", d->appearance->color("text")), QStringLiteral("复制")); copy->setEnabled(d->anchor != d->cursor);
    connect(copy, &QAction::triggered, this, &NativePreviewView::copy);
    auto *all = menu->addAction(themedIcon("select-all", d->appearance->color("text")), QStringLiteral("全选"));
    connect(all, &QAction::triggered, this, &NativePreviewView::selectAll); menu->exec(event->globalPos());
    if (menu) menu->deleteLater();
    if (!alive) return;
    d->keyboardOutline = false; InputModality::forApplication()->clear(); viewport()->update();
}
}
