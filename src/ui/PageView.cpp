#include "PageView.h"
#include "AnnotationFonts.h"
#include "Geometry.h"
#include "MuPdfRenderCache.h"
#include "SearchResultModel.h"
#include "ReconstructionOverlay.h"

#include "reconstruction/ListFormat.h"
#include "reconstruction/RichText.h"
#include "ListTextEdit.h"

#include <QAbstractItemModel>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QFontMetricsF>
#include <QListWidget>
#include <QContextMenuEvent>
#include <QCursor>
#include <QDebug>
#include <QFocusEvent>
#include <QFont>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLineEdit>
#include <QLineF>
#include <QLoggingCategory>
#include <QMenu>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPainterPathStroker>
#include <QPlainTextEdit>
#include <QPolygonF>
#include <QPushButton>
#include <QScrollBar>
#include <QThreadPool>
#include <QStringList>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextFragment>
#include <QTextOption>
#include <QTimer>
#include <QWheelEvent>
#include <QtMath>
#include <memory>

#include <algorithm>
#include <limits>
#include <utility>

namespace {
Q_LOGGING_CATEGORY(lcPageRasterCache, "pdfapp.cache.pages")

constexpr int kMargin = 12;
constexpr int kSpacing = 12;
constexpr int kZoomUpdateIntervalMs = 75;
constexpr int kZoomSettleIntervalMs = 250;
constexpr double kMinZoom = 0.1;
constexpr double kMaxZoom = 4.0;
constexpr int kMaxPendingPageRenders = 4;
constexpr int kPageImageCacheKilobytes = 64 * 1024;
constexpr int kBasePageImageCacheKilobytes = 32 * 1024;
constexpr int kPageTileCacheKilobytes = 24 * 1024;
constexpr int kSharedPageRasterCacheKilobytes = 64 * 1024;
constexpr int kPageTileSize = 1024;
constexpr int kPageTileThreshold = 4096;
constexpr qint64 kPageTileAreaThreshold = 8 * 1000 * 1000;
constexpr int kPageCachePrefetchRadius = 2;

// Line pitch of an added text box, as a multiple of the font size. The same value
// is written into the PDF (see PdfEditor::richTextFor), so the editor, the preview
// and the page render space their lines the same way.
constexpr double kTextBoxLineHeight = 1.2;
// Width of the frame drawn around the text editor. The editor widget is made this
// much bigger than the box, so the text area is exactly the box that is committed.
constexpr int kEditorBorder = 2;

constexpr int kLoadingFrameSize = 64;
constexpr int kLoadingDisplaySize = 256;
constexpr int kLoadingFrameIntervalMs = 80;
constexpr int kLoadingCardPadding = 12;
constexpr int kLoadingTopMargin = 16;

using Geometry::pointSegmentDistanceSquared;
using Geometry::segmentDistanceSquared;

bool selectableFormField(const PageView::FormField &field)
{
    using Type = PageView::FormField::Type;
    return field.type == Type::Text || field.type == Type::CheckBox
        || field.type == Type::ComboBox
        || (field.type == Type::Signature && field.editableSignature)
        || (field.type == Type::ListBox && field.editableListBox)
        || (field.type == Type::RadioButton && field.editableRadioGroup);
}

void drawSelectionFrame(QPainter &painter, const QRectF &bounds, const QBrush &fill)
{
    painter.save();
    painter.setPen(QPen(QColor(0, 102, 204), 2, Qt::DashLine));
    painter.setBrush(fill);
    painter.drawRect(bounds);
    painter.setPen(QPen(QColor(0, 102, 204), 1));
    painter.setBrush(Qt::white);
    const QPointF corners[] = {
        bounds.topLeft(), bounds.topRight(),
        bounds.bottomLeft(), bounds.bottomRight()
    };
    for (const QPointF &corner : corners)
        painter.drawRect(QRectF(corner.x() - 4, corner.y() - 4, 8, 8));
    painter.restore();
}

void drawDashedRegion(QPainter &painter, const QRectF &bounds, const QColor &line,
                      const QColor &fill)
{
    painter.save();
    painter.setPen(QPen(line, 2, Qt::DashLine));
    painter.setBrush(fill);
    painter.drawRect(bounds);
    painter.restore();
}

QFont formTextFont(QFont font, qreal size, qreal scale, const QSizeF &bounds,
                   const QString &text)
{
    if (size > 0) {
        font.setPixelSize(qMax(1, qRound(size * scale)));
        return font;
    }

    int low = 1;
    int high = qMax(1, qFloor(bounds.height()));
    while (low < high) {
        const int candidate = (low + high + 1) / 2;
        font.setPixelSize(candidate);
        const QFontMetricsF metrics(font);
        if (metrics.height() <= qMax(1.0, bounds.height() - 6)
            && metrics.horizontalAdvance(text) <= qMax(1.0, bounds.width() - 6))
            low = candidate;
        else
            high = candidate - 1;
    }
    font.setPixelSize(low);
    return font;
}

const int kRunFamilyProperty = QTextFormat::UserProperty + 1;
const int kRunSizeProperty = QTextFormat::UserProperty + 2;

QFont familyFont(const QString &family)
{
    QFont font;
    font.setFamily(family);
    if (family == QLatin1String("Times"))
        font.setStyleHint(QFont::Serif);
    else if (family == QLatin1String("Courier"))
        font.setStyleHint(QFont::TypeWriter);
    else
        font.setStyleHint(QFont::SansSerif);
    return font;
}

QTextCharFormat runFormat(const PdfEditor::TextBoxRun &run, double scale)
{
    QFont font = familyFont(run.family);
    Reconstruction::setExactPixelSize(font, run.sizePoints * scale, 1);
    font.setBold(run.bold);
    font.setItalic(run.italic);
    font.setUnderline(run.underline);

    QTextCharFormat format;
    format.setFont(font);
    format.setFontUnderline(run.underline);
    format.setForeground(run.color);
    format.setProperty(kRunFamilyProperty, run.family);
    format.setProperty(kRunSizeProperty, run.sizePoints);
    return format;
}

PdfEditor::TextBoxRun runFromFormat(const QTextCharFormat &format, double scale,
                                    const PdfEditor::TextBoxRun &fallback)
{
    PdfEditor::TextBoxRun run = fallback;
    run.text.clear();

    const QString family = format.property(kRunFamilyProperty).toString();
    if (!family.isEmpty())
        run.family = family;

    double size = format.property(kRunSizeProperty).toDouble();
    if (size <= 0.0 && scale > 0.0 && format.font().pixelSize() > 0)
        size = format.font().pixelSize() / scale;
    if (size > 0.0)
        run.sizePoints = size;

    const QFont font = format.font();
    run.bold = font.bold();
    run.italic = font.italic();
    run.underline = format.fontUnderline();
    if (format.foreground().style() != Qt::NoBrush)
        run.color = format.foreground().color();
    return run;
}

PdfEditor::TextBoxRun runForStyle(const PageView::TextStyle &style)
{
    PdfEditor::TextBoxRun run;
    run.family = style.family;
    run.sizePoints = style.sizePoints;
    run.color = style.color;
    run.bold = style.bold;
    run.italic = style.italic;
    run.underline = style.underline;
    return run;
}

PageView::TextStyle styleForRun(const PdfEditor::TextBoxRun &run)
{
    PageView::TextStyle style;
    style.family = run.family;
    style.sizePoints = run.sizePoints;
    style.color = run.color;
    style.bold = run.bold;
    style.italic = run.italic;
    style.underline = run.underline;
    return style;
}

PageView::TextStyle displayStyle(const PdfEditor::TextBoxContent &content)
{
    PageView::TextStyle style = styleForRun(content.leadingRun());
    style.alignment = AnnotationFonts::alignmentFromCode(content.alignment);
    return style;
}

void applyPropertyToRun(PdfEditor::TextBoxRun &run, const PageView::TextStyle &style,
                        PageView::TextProperty property)
{
    switch (property) {
    case PageView::TextProperty::Family:    run.family = style.family; break;
    case PageView::TextProperty::Size:      run.sizePoints = style.sizePoints; break;
    case PageView::TextProperty::Color:     run.color = style.color; break;
    case PageView::TextProperty::Bold:      run.bold = style.bold; break;
    case PageView::TextProperty::Italic:    run.italic = style.italic; break;
    case PageView::TextProperty::Underline: run.underline = style.underline; break;
    case PageView::TextProperty::Alignment: break;
    }
}

// Size in points of a run, from the property the editor stores on every run.
double formatSizePoints(const QTextCharFormat &format, double scale)
{
    double size = format.property(kRunSizeProperty).toDouble();
    if (size <= 0.0 && scale > 0.0 && format.font().pixelSize() > 0)
        size = format.font().pixelSize() / scale;
    return size;
}

// The biggest run in a paragraph decides how tall its lines are.
double tallestRunPoints(const QTextBlock &block, double scale, double fallback)
{
    double biggest = 0.0;
    for (QTextBlock::iterator it = block.begin(); !it.atEnd(); ++it) {
        const QTextFragment fragment = it.fragment();
        if (fragment.isValid())
            biggest = qMax(biggest, formatSizePoints(fragment.charFormat(), scale));
    }
    if (biggest <= 0.0)
        biggest = formatSizePoints(block.charFormat(), scale);
    return biggest > 0.0 ? biggest : fallback;
}

void applyTextBoxLineHeights(QTextDocument *document, double scale, double fallbackPoints)
{
    QTextCursor cursor(document);
    for (QTextBlock block = document->begin(); block.isValid(); block = block.next()) {
        QTextBlockFormat format = block.blockFormat();
        format.setLineHeight(
            tallestRunPoints(block, scale, fallbackPoints) * kTextBoxLineHeight * scale,
            QTextBlockFormat::FixedHeight);
        cursor.setPosition(block.position());
        cursor.setBlockFormat(format);
    }
}

std::unique_ptr<QTextDocument> makeTextBoxDocument(const PdfEditor::TextBoxContent &content,
                                                   double scale, double widthPx,
                                                   const PdfEditor::TextBoxRun &emptyStyle)
{
    auto document = std::make_unique<QTextDocument>();
    document->setDocumentMargin(0);

    const Qt::AlignmentFlag alignment = AnnotationFonts::alignmentFromCode(content.alignment);
    QTextOption option;
    option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    option.setAlignment(alignment);
    document->setDefaultTextOption(option);
    if (widthPx > 0.0)
        document->setTextWidth(widthPx);

    QTextBlockFormat blockFormat;
    blockFormat.setAlignment(alignment);

    QTextCursor cursor(document.get());
    cursor.setBlockFormat(blockFormat);
    cursor.setBlockCharFormat(
        runFormat(content.runs.isEmpty() ? emptyStyle : content.runs.first(), scale));

    for (const PdfEditor::TextBoxRun &run : content.runs) {
        const QStringList parts = run.text.split(QLatin1Char('\n'));
        for (int i = 0; i < int(parts.size()); ++i) {
            if (i > 0)
                cursor.insertBlock(blockFormat, runFormat(run, scale));
            if (!parts.at(i).isEmpty())
                cursor.insertText(parts.at(i), runFormat(run, scale));
        }
    }

    applyTextBoxLineHeights(document.get(), scale, emptyStyle.sizePoints);
    ListFormat::applyLists(document.get(), content.lists, scale, emptyStyle.sizePoints);
    document->setModified(false);
    return document;
}

class EditorMoveHandle : public QWidget
{
public:
    explicit EditorMoveHandle(QWidget *parent)
        : QWidget(parent)
    {
        setFixedSize(34, 14);
        setCursor(Qt::SizeAllCursor);
        setToolTip(QStringLiteral("Drag to move this text box"));
        setProperty("textEditorStyleControl", true);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.fillRect(rect(), QColor(0, 102, 204));
        painter.setPen(Qt::NoPen);
        painter.setBrush(Qt::white);
        for (int column = 0; column < 3; ++column) {
            for (int row = 0; row < 2; ++row)
                painter.drawEllipse(QPointF(9.0 + column * 8.0, 4.5 + row * 5.0), 1.5, 1.5);
        }
    }
};

class EditorResizeHandle : public QWidget
{
public:
    EditorResizeHandle(QWidget *parent, int corner)
        : QWidget(parent)
    {
        setFixedSize(10, 10);
        setCursor((corner == 0 || corner == 3) ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
        setToolTip(QStringLiteral("Drag to resize this text box"));
        setProperty("textEditorStyleControl", true);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.fillRect(rect(), Qt::white);
        painter.setPen(QPen(QColor(0, 102, 204), 1));
        painter.drawRect(rect().adjusted(0, 0, -1, -1));
    }
};
}

PageView::PageView(QWidget *parent)
    : QAbstractScrollArea(parent)
    , m_pageStore(kPageImageCacheKilobytes)
    , m_baseStore(kBasePageImageCacheKilobytes)
    , m_tileStore(kPageTileCacheKilobytes)
    , m_sharedRasterBudgetKilobytes(kSharedPageRasterCacheKilobytes)
{
    m_renderPool.setMaxThreadCount(1);
    m_renderPool.setExpiryTimeout(10 * 60 * 1000);
    m_reconstruction = new ReconstructionOverlay(this);
    setFocusPolicy(Qt::StrongFocus);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    horizontalScrollBar()->setSingleStep(30);
    verticalScrollBar()->setSingleStep(40);
    viewport()->setMouseTracking(true);
    viewport()->installEventFilter(this);
    m_emptyStateOpenButton = new QPushButton("Open a PDF...", viewport());
    m_emptyStateOpenButton->setObjectName(QStringLiteral("emptyStateOpenButton"));
    m_emptyStateOpenButton->setCursor(Qt::PointingHandCursor);
    m_emptyStateOpenButton->setStyleSheet(
        QStringLiteral("QPushButton {"
                       " color: #344050; background: #e9edf2;"
                       " border: 1px solid #d4dae2; border-radius: 5px;"
                       " padding: 9px 22px; font-weight: 600;"
                       " } QPushButton:hover { background: #e1e6ec; }"
                       " QPushButton:pressed { background: #d8dee6; }"));
    connect(m_emptyStateOpenButton, &QPushButton::clicked,
            this, &PageView::openRequested);

    m_zoomTimer = new QTimer(this);
    m_zoomTimer->setSingleShot(true);
    m_zoomTimer->setInterval(kZoomUpdateIntervalMs);
    connect(m_zoomTimer, &QTimer::timeout, this, [this]() {
        setZoomFactor(m_pendingZoomFactor);
        emit zoomInteraction();
    });

    m_zoomSettleTimer = new QTimer(this);
    m_zoomSettleTimer->setSingleShot(true);
    m_zoomSettleTimer->setInterval(kZoomSettleIntervalMs);
    connect(m_zoomSettleTimer, &QTimer::timeout, this, [this]() {
        discardQueuedPageRenders();
        for (RasterStore *store : rasterStores())
            store->failed.clear();
        viewport()->update();
    });

    m_loadingSprite.load(QStringLiteral(":/icons/loading64.png"));
    if (m_loadingSprite.isNull()
        || m_loadingSprite.height() != kLoadingFrameSize
        || m_loadingSprite.width() % kLoadingFrameSize != 0) {
        qWarning() << "Loading sprite must be a horizontal strip of 64x64 frames";
        m_loadingSprite = QPixmap();
    }

    m_loadingTimer = new QTimer(this);
    m_loadingTimer->setInterval(kLoadingFrameIntervalMs);
    connect(m_loadingTimer, &QTimer::timeout, this, [this]() {
        const int frames = qMax(1, m_loadingSprite.width() / kLoadingFrameSize);
        m_loadingFrame = (m_loadingFrame + 1) % frames;
        viewport()->update(loadingIndicatorRect());
    });

    m_autoScroll = new QTimer(this);
    m_autoScroll->setInterval(30);
    connect(m_autoScroll, &QTimer::timeout, this, [this]() {
        if (!m_selecting) {
            m_autoScroll->stop();
            return;
        }
        int dy = 0;
        if (m_lastMouse.y() < 0)
            dy = m_lastMouse.y() / 2 - 2;
        else if (m_lastMouse.y() > viewport()->height())
            dy = (m_lastMouse.y() - viewport()->height()) / 2 + 2;
        if (dy != 0) {
            verticalScrollBar()->setValue(verticalScrollBar()->value() + qBound(-40, dy, 40));
            extendSelection(m_lastMouse);
        }
    });
}

PageView::~PageView()
{
    invalidatePendingPageRenders();
    m_renderPool.waitForDone();
}

// document and zoom

void PageView::setDocument(PdfEditor *document, bool preserveRasterPreviews,
                           const QVector<QSizeF> &pageSizes)
{
    m_document = document;
    onDocumentChanged(preserveRasterPreviews, pageSizes);
}

void PageView::setLoading(bool loading)
{
    if (m_loading == loading)
        return;

    m_loading = loading;
    if (loading) {
        finishEditor(false);
        finishFormEditor(false);
        m_reconstruction->cancelEdit();
        m_autoScroll->stop();
        m_selecting = false;
        m_redactionDrawing = false;
        m_redactionPage = -1;
        m_redactionPreview = QRectF();
        m_signatureDrawing = false;
        m_signaturePage = -1;
        m_signaturePreview = QRectF();
        m_drawing = false;
        m_activeStroke = Stroke();
        m_erasing = false;
        m_erasePoints.clear();
        m_erasePreviewStrokes.clear();
        m_pendingCommittedStrokes.clear();
        m_pendingErasedPage = -1;
        m_pendingErasedStrokes.clear();
        m_pendingTextAnnotationPreview = TextAnnotationPreview();
        m_pendingImageStampPreview = ImageStampPreview();
        m_imageDrag = ImageDrag::None;
        m_imageCropDragging = false;
        m_movingTextAnnotation = false;
        m_resizingTextAnnotation = false;
        m_textAnnotationResizeCorner = -1;
        finishImage(false);
    }
    m_loadingFrame = 0;
    if (loading && !m_loadingSprite.isNull())
        m_loadingTimer->start();
    else
        m_loadingTimer->stop();

    positionEmptyStateButton();
    viewport()->update();
}

void PageView::setInteractionBlocked(bool blocked)
{
    m_interactionBlocked = blocked;
}

void PageView::stepLoading()
{
    if (!m_loading || m_loadingSprite.isNull())
        return;

    const int frames = qMax(1, m_loadingSprite.width() / kLoadingFrameSize);
    m_loadingFrame = (m_loadingFrame + 1) % frames;
    viewport()->repaint(loadingIndicatorRect());
}

QRect PageView::loadingIndicatorRect() const
{
    const int side = kLoadingDisplaySize + 2 * kLoadingCardPadding;
    return QRect((viewport()->width() - side) / 2, kLoadingTopMargin, side, side);
}

void PageView::drawLoadingIndicator(QPainter &painter)
{
    if (!m_loading || m_loadingSprite.isNull())
        return;

    const QRect card = loadingIndicatorRect();
    const QRect target(card.x() + kLoadingCardPadding, card.y() + kLoadingCardPadding,
                       kLoadingDisplaySize, kLoadingDisplaySize);
    const QRect source(m_loadingFrame * kLoadingFrameSize, 0,
                       kLoadingFrameSize, kLoadingFrameSize);

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, kLoadingDisplaySize < kLoadingFrameSize);
    painter.drawPixmap(target, m_loadingSprite, source);
    painter.restore();
}

void PageView::setRenderSource(const DocumentSource &source)
{
    m_renderSource = source;
    invalidatePendingPageRenders();
    for (RasterStore *store : rasterStores())
        store->failed.clear();
    viewport()->update();
}

void PageView::invalidatePageRenders(const QList<int> &changedPages)
{
    if (changedPages.isEmpty()) {
        for (RasterStore *store : rasterStores())
            store->clear();
        invalidatePendingPageRenders();
        viewport()->update();
        return;
    }

    invalidatePendingPageRenders();
    for (RasterStore *store : rasterStores())
        store->markPagesStale(changedPages);

    viewport()->update();
    const QPoint offset(horizontalScrollBar()->value(), verticalScrollBar()->value());
    for (int page : changedPages) {
        if (page >= 0 && page < m_pageRects.size())
            viewport()->update(m_pageRects.at(page).translated(-offset));
    }
}

void PageView::markCachedRastersStale()
{
    for (RasterStore *store : rasterStores())
        store->markAllStale();
}

void PageView::onDocumentChanged(bool preserveRasterPreviews, const QVector<QSizeF> &pageSizes)
{
    invalidatePendingPageRenders();
    m_zoomTimer->stop();
    m_pendingZoomFactor = zoomFactor();
    m_reconstruction->reset();
    finishEditor(false);
    finishFormEditor(false);
    finishImage(false);
    m_resizingTextAnnotation = false;
    m_movingTextAnnotation = false;
    m_textAnnotationResizeCorner = -1;

    clearSelectedTextAnnotation();
    clearSelectedImageStamp();
    m_selecting = false;
    m_pressedLinkPage = -1;
    m_pressedLinkUrl = QUrl();
    m_pressedLinkDestinationPage = -1;
    m_pressedLinkLocation = QPointF();
    setHoveredLink(QUrl());
    m_selection.clear();
    m_selStartPage = -1;
    m_selEndPage = -1;
    m_erasing = false;
    m_erasePage = -1;
    m_erasePoints.clear();
    m_erasePreviewStrokes.clear();
    m_pendingCommittedStrokes.clear();
    m_pendingErasedPage = -1;
    m_pendingErasedStrokes.clear();
    m_pendingTextAnnotationPreview = TextAnnotationPreview();
    m_pendingImageStampPreview = ImageStampPreview();
    setRedactionToolActive(false);
    setSignatureToolActive(false);
    setFormFieldToolActive(false);
    clearRedactionAreas();

    const bool hadStrokes = !m_strokes.isEmpty();
    m_strokes.clear();
    m_drawing = false;
    m_activeStroke = Stroke();
    if (hadStrokes)
        emit pendingStrokesChanged();

    if (preserveRasterPreviews) {
        markCachedRastersStale();
    } else {
        for (RasterStore *store : rasterStores())
            store->clear();
    }
    for (RasterStore *store : rasterStores())
        store->failed.clear();
    m_pageSizes.clear();
    m_pageLinkCaches.clear();
    m_searchIndex = -1;
    m_visibleFirstPage = -1;
    m_visibleLastPage = -1;

    if (m_document) {
        const int count = m_document->pageCount();
        if (count > 0) {
            m_pageLinkCaches.resize(count);
            if (pageSizes.size() == count) {
                m_pageSizes = pageSizes;
            } else {
                m_pageSizes = m_document->pageSizes();
            }
        }
    }
    m_maxPageWidth = 1.0;
    m_maxPageHeight = 1.0;
    for (const QSizeF &size : std::as_const(m_pageSizes)) {
        m_maxPageWidth = qMax(m_maxPageWidth, size.width());
        m_maxPageHeight = qMax(m_maxPageHeight, size.height());
    }
    recalculateLayout(false);
}

void PageView::finishPendingRasterPreview(int page, const QSize &tilePageSize)
{
    if (!tilePageSize.isEmpty()) {
        if (page < 0 || page >= m_pageRects.size())
            return;
        const QPoint offset(horizontalScrollBar()->value(), verticalScrollBar()->value());
        const QRect target = m_pageRects.at(page).translated(-offset);
        const QRect visible = target.intersected(viewport()->rect());
        if (visible.isEmpty())
            return;
        const qreal dpr = devicePixelRatioF();
        const int firstTileX = qMax(
            0, int(qFloor((visible.left() - target.left()) * dpr / kPageTileSize)));
        const int lastTileX = qMin(
            (tilePageSize.width() - 1) / kPageTileSize,
            int(qFloor((visible.right() - target.left()) * dpr / kPageTileSize)));
        const int firstTileY = qMax(
            0, int(qFloor((visible.top() - target.top()) * dpr / kPageTileSize)));
        const int lastTileY = qMin(
            (tilePageSize.height() - 1) / kPageTileSize,
            int(qFloor((visible.bottom() - target.top()) * dpr / kPageTileSize)));
        for (int tileY = firstTileY; tileY <= lastTileY; ++tileY) {
            for (int tileX = firstTileX; tileX <= lastTileX; ++tileX) {
                const RasterKey key{ page, tilePageSize.width(), tilePageSize.height(),
                                     tileX, tileY, true };
                if (!m_tileStore.cache.contains(key) || m_tileStore.stale.contains(key))
                    return;
            }
        }
    }

    m_pendingCommittedStrokes.erase(
        std::remove_if(m_pendingCommittedStrokes.begin(), m_pendingCommittedStrokes.end(),
                       [page](const Stroke &stroke) { return stroke.page == page; }),
        m_pendingCommittedStrokes.end());
    if (m_pendingErasedPage == page) {
        m_pendingErasedPage = -1;
        m_pendingErasedStrokes.clear();
    }
    if (m_pendingTextAnnotationPreview.page == page)
        m_pendingTextAnnotationPreview = TextAnnotationPreview();
    if (m_pendingImageStampPreview.page == page)
        m_pendingImageStampPreview = ImageStampPreview();
    m_reconstruction->clearApplied(page);
    if (page >= 0 && page < m_pageRects.size()) {
        const QPoint offset(horizontalScrollBar()->value(), verticalScrollBar()->value());
        viewport()->update(m_pageRects.at(page).translated(-offset));
    }
}

void PageView::invalidatePendingPageRenders()
{
    discardQueuedPageRenders();
}

void PageView::positionEmptyStateButton()
{
    if (!m_emptyStateOpenButton)
        return;
    const QSize buttonSize = m_emptyStateOpenButton->sizeHint();
    m_emptyStateOpenButton->setGeometry(
        (viewport()->width() - buttonSize.width()) / 2,
        viewport()->height() / 2 + 48,
        buttonSize.width(), buttonSize.height());
    const bool loading = m_loading;
    m_emptyStateOpenButton->setVisible(m_pageRects.isEmpty() && !loading);
}

void PageView::setZoomMode(ZoomMode mode)
{
    invalidatePendingPageRenders();
    m_zoomMode = mode;
    recalculateLayout(true);
}

void PageView::setZoomFactor(double factor)
{
    invalidatePendingPageRenders();
    m_zoomTimer->stop();
    m_customZoom = qBound(fitPageZoomFactor(), factor, kMaxZoom);
    m_zoomMode = ZoomMode::Custom;
    recalculateLayout(true);
    m_zoomSettleTimer->start();
}

double PageView::zoomFactor() const
{
    return m_scale / (logicalDpiX() / 72.0);
}

double PageView::minimumZoomFactor() const
{
    return fitPageZoomFactor();
}

double PageView::maximumZoomFactor() const
{
    return kMaxZoom;
}

double PageView::fitPageZoomFactor() const
{
    if (m_pageSizes.isEmpty())
        return kMinZoom;

    const double maxWidth = m_maxPageWidth;
    const double maxHeight = m_maxPageHeight;

    const double fitScale = qMax(
        0.01, qMin((viewport()->width() - 2.0 * kMargin) / maxWidth,
                   (viewport()->height() - 2.0 * kMargin) / maxHeight));
    return qBound(kMinZoom,
                  fitScale / (logicalDpiX() / 72.0), kMaxZoom);
}

void PageView::recalculateLayout(bool keepPosition)
{
    if (m_zoomMode == ZoomMode::Custom)
        m_customZoom = qBound(fitPageZoomFactor(), m_customZoom, kMaxZoom);

    int anchorPage = -1;
    double anchorFraction = 0.0;
    if (keepPosition && !m_pageRects.isEmpty()) {
        anchorPage = qBound(0, m_currentPage, int(m_pageRects.size()) - 1);
        const QRect &r = m_pageRects.at(anchorPage);
        anchorFraction = double(verticalScrollBar()->value() - r.top()) / qMax(1, r.height());
    }

    m_pageRects.clear();
    m_documentSize = QSize();

    if (!m_pageSizes.isEmpty()) {
        const double maxWidth = m_maxPageWidth;
        const double maxHeight = m_maxPageHeight;

        const int viewWidth = viewport()->width();
        const int viewHeight = viewport()->height();
        switch (m_zoomMode) {
        case ZoomMode::Custom:
            m_scale = m_customZoom * logicalDpiX() / 72.0;
            break;
        case ZoomMode::FitToWidth:
            m_scale = (viewWidth - 2.0 * kMargin) / maxWidth;
            break;
        case ZoomMode::FitInView:
            m_scale = qMin((viewWidth - 2.0 * kMargin) / maxWidth,
                           (viewHeight - 2.0 * kMargin) / maxHeight);
            break;
        }
        m_scale = qBound(0.01, m_scale,
                         kMaxZoom * logicalDpiX() / 72.0);

        QVector<QSize> pixelSizes;
        pixelSizes.reserve(m_pageSizes.size());
        int widest = 0;
        for (const QSizeF &size : std::as_const(m_pageSizes)) {
            const QSize px(qMax(1, qRound(size.width() * m_scale)),
                           qMax(1, qRound(size.height() * m_scale)));
            pixelSizes.append(px);
            widest = qMax(widest, px.width());
        }

        const int contentWidth = qMax(widest + 2 * kMargin, viewWidth);
        int y = kMargin;
        for (const QSize &px : std::as_const(pixelSizes)) {
            m_pageRects.append(QRect((contentWidth - px.width()) / 2, y,
                                     px.width(), px.height()));
            y += px.height() + kSpacing;
        }
        m_documentSize = QSize(contentWidth, y - kSpacing + kMargin);
    }

    horizontalScrollBar()->setRange(0, qMax(0, m_documentSize.width() - viewport()->width()));
    horizontalScrollBar()->setPageStep(viewport()->width());
    verticalScrollBar()->setRange(0, qMax(0, m_documentSize.height() - viewport()->height()));
    verticalScrollBar()->setPageStep(viewport()->height());

    if (anchorPage >= 0 && anchorPage < m_pageRects.size()) {
        const QRect &r = m_pageRects.at(anchorPage);
        verticalScrollBar()->setValue(r.top() + int(anchorFraction * r.height()));
    } else if (!keepPosition) {
        verticalScrollBar()->setValue(0);
        horizontalScrollBar()->setValue(0);
    }

    applyEditorStyle();
    positionEditor();
    positionFormEditor();
    m_reconstruction->reposition();
    positionEmptyStateButton();
    viewport()->update();
    updateCurrentPage();
    trimPageImageCaches();
    emit zoomChanged(m_pageSizes.isEmpty() ? 0.0 : zoomFactor());
}

// navigation

void PageView::updateCurrentPage()
{
    updateVisiblePageRange();
    if (m_pageRects.isEmpty())
        return;

    const int middle = verticalScrollBar()->value() + viewport()->height() / 2;
    const auto nextPage = std::upper_bound(
        m_pageRects.cbegin(), m_pageRects.cend(), middle,
        [](int y, const QRect &rect) { return y < rect.top(); });
    const int page = qMax(0, int(nextPage - m_pageRects.cbegin()) - 1);
    if (page != m_currentPage) {
        m_currentPage = page;
        trimPageImageCaches();
        emit currentPageChanged(page);
    }
}

QPair<int, int> PageView::visiblePageRange() const
{
    if (m_pageRects.isEmpty())
        return qMakePair(-1, -1);

    const int top = verticalScrollBar()->value();
    const int bottom = top + viewport()->height();
    auto first = std::lower_bound(
        m_pageRects.cbegin(), m_pageRects.cend(), top,
        [](const QRect &rect, int y) { return rect.bottom() < y; });
    if (first == m_pageRects.cend() || first->top() > bottom)
        return qMakePair(-1, -1);

    int lastPage = int(first - m_pageRects.cbegin());
    for (auto page = first; page != m_pageRects.cend() && page->top() <= bottom; ++page)
        lastPage = int(page - m_pageRects.cbegin());
    return qMakePair(int(first - m_pageRects.cbegin()), lastPage);
}

void PageView::updateVisiblePageRange()
{
    const QPair<int, int> range = visiblePageRange();
    if (range.first == m_visibleFirstPage && range.second == m_visibleLastPage)
        return;

    m_visibleFirstPage = range.first;
    m_visibleLastPage = range.second;
    emit visiblePageRangeChanged(range.first, range.second);
}

void PageView::jumpToPage(int page, const QPointF &location)
{
    if (page < 0 || page >= m_pageRects.size())
        return;
    const QRect &r = m_pageRects.at(page);

    m_jumping = true;
    if (location.isNull()) {
        verticalScrollBar()->setValue(r.top() - kMargin);
    } else {
        verticalScrollBar()->setValue(
            r.top() + int(location.y() * m_scale) - viewport()->height() / 3);
        horizontalScrollBar()->setValue(
            r.left() + int(location.x() * m_scale) - viewport()->width() / 2);
    }
    m_jumping = false;

    if (page != m_currentPage) {
        m_currentPage = page;
        trimPageImageCaches();
        emit currentPageChanged(page);
    }
    viewport()->update();
    updateVisiblePageRange();
}

void PageView::trimPageImageCaches()
{
    if (m_pageRects.isEmpty() || viewport()->size().isEmpty())
        return;

    const QPoint offset(horizontalScrollBar()->value(), verticalScrollBar()->value());
    const int visibleTop = offset.y();
    const int visibleBottom = visibleTop + viewport()->height();
    const auto firstVisible = std::lower_bound(
        m_pageRects.cbegin(), m_pageRects.cend(), visibleTop,
        [](const QRect &rect, int y) { return rect.bottom() < y; });
    if (firstVisible == m_pageRects.cend())
        return;

    const int first = int(firstVisible - m_pageRects.cbegin());
    int last = first;
    while (last + 1 < m_pageRects.size()
           && m_pageRects.at(last + 1).top() <= visibleBottom) {
        ++last;
    }

    const int keepFirst = qMax(0, first - kPageCachePrefetchRadius);
    const int keepLast = qMin(m_pageRects.size() - 1, last + kPageCachePrefetchRadius);
    int evicted = 0;
    int evictedLinkPages = 0;
    for (int page = 0; page < m_pageLinkCaches.size(); ++page) {
        if ((page < keepFirst || page > keepLast)
            && m_pageLinkCaches.at(page).loaded) {
            m_pageLinkCaches[page] = PageLinkCache();
            ++evictedLinkPages;
        }
    }

    const auto outsideRetainedRange = [keepFirst, keepLast](const RasterKey &key) {
        return key.page < keepFirst || key.page > keepLast;
    };
    for (RasterStore *store : rasterStores())
        evicted += store->removeIf(outsideRetainedRange);

    if (evicted > 0) {
        qCDebug(lcPageRasterCache)
            << "Evicted distant page rasters:" << evicted
            << "visible pages:" << first + 1 << "-" << last + 1
            << "retained range:" << keepFirst + 1 << "-" << keepLast + 1
            << "cache bytes:" << qint64(rasterCostKilobytes()) * 1024;
    }
    if (evictedLinkPages > 0)
        qCDebug(lcPageRasterCache) << "Evicted link data for distant pages:"
                                   << evictedLinkPages;
}

void PageView::discardQueuedPageRenders()
{
    ++m_renderGeneration;
    m_renderPool.clear();
    for (RasterStore *store : rasterStores())
        store->pending.clear();
    m_renderRequestsSaturated = false;
}

std::array<RasterStore *, 3> PageView::rasterStores()
{
    return { &m_baseStore, &m_pageStore, &m_tileStore };
}

int PageView::rasterCostKilobytes() const
{
    return m_baseStore.cache.totalCost() + m_pageStore.cache.totalCost()
           + m_tileStore.cache.totalCost();
}

void PageView::enforcePageRasterBudget()
{
    const auto visibleRange = [this]() {
        QPair<int, int> range(m_currentPage, m_currentPage);
        if (m_pageRects.isEmpty() || viewport()->height() <= 0)
            return range;
        const int top = verticalScrollBar()->value();
        const int bottom = top + viewport()->height();
        const auto first = std::lower_bound(
            m_pageRects.cbegin(), m_pageRects.cend(), top,
            [](const QRect &rect, int y) { return rect.bottom() < y; });
        if (first == m_pageRects.cend())
            return range;
        range.first = int(first - m_pageRects.cbegin());
        range.second = range.first;
        while (range.second + 1 < m_pageRects.size()
               && m_pageRects.at(range.second + 1).top() <= bottom) {
            ++range.second;
        }
        return range;
    }();
    const auto distanceFromVisible = [&visibleRange](int page) {
        if (page < visibleRange.first)
            return visibleRange.first - page;
        if (page > visibleRange.second)
            return page - visibleRange.second;
        return 0;
    };

    int evicted = 0;
    if (rasterCostKilobytes() > m_sharedRasterBudgetKilobytes) {
        struct Entry {
            int page;
            int distance;
            int store;
            bool current;
            RasterKey key;
        };
        const qreal dpr = devicePixelRatioF();
        const auto isCurrentSize = [this, dpr](const RasterKey &key) {
            if (key.page < 0 || key.page >= m_pageRects.size())
                return false;
            const QSize size = m_pageRects.at(key.page).size();
            return (key.width == size.width() && key.height == size.height())
                   || (key.width == qMax(1, qRound(size.width() * dpr))
                       && key.height == qMax(1, qRound(size.height() * dpr)));
        };
        const std::array<RasterStore *, 3> stores = rasterStores();
        QVector<Entry> entries;
        for (int store = 0; store < int(stores.size()); ++store) {
            for (const RasterKey &key : stores[store]->cache.keys())
                entries.append({ key.page, distanceFromVisible(key.page), store,
                                 isCurrentSize(key), key });
        }
        std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
            if (a.current != b.current)
                return !a.current;
            if (a.distance != b.distance)
                return a.distance > b.distance;
            if (a.page != b.page)
                return a.page < b.page;
            return a.store < b.store;
        });

        for (const Entry &entry : std::as_const(entries)) {
            if (rasterCostKilobytes() <= m_sharedRasterBudgetKilobytes)
                break;
            stores[entry.store]->cache.remove(entry.key);
            stores[entry.store]->stale.remove(entry.key);
            ++evicted;
        }
    }

    if (evicted > 0) {
        qCDebug(lcPageRasterCache)
            << "Shared raster budget evicted:" << evicted
            << "cache bytes:" << qint64(rasterCostKilobytes()) * 1024
            << "budget bytes:" << qint64(m_sharedRasterBudgetKilobytes) * 1024;
    }
}

void PageView::reserveTileCache(int visibleTiles)
{
    constexpr int tileKilobytes = kPageTileSize * kPageTileSize * 4 / 1024;
    const int needed = visibleTiles * tileKilobytes * 3 / 2;
    if (needed <= m_tileStore.cache.maxCost())
        return;
    m_tileStore.cache.setMaxCost(needed);
    m_sharedRasterBudgetKilobytes = qMax(m_sharedRasterBudgetKilobytes,
                                         needed + kBasePageImageCacheKilobytes);
}

int PageView::pageAtViewportPoint(const QPoint &point) const
{
    const QPoint doc = point + QPoint(horizontalScrollBar()->value(),
                                      verticalScrollBar()->value());
    const auto page = std::lower_bound(
        m_pageRects.cbegin(), m_pageRects.cend(), doc.y(),
        [](const QRect &rect, int y) { return rect.bottom() < y; });
    if (page == m_pageRects.cend() || !page->contains(doc))
        return -1;
    return int(page - m_pageRects.cbegin());
}

const QVector<PdfEditor::Link> &PageView::linksOnPage(int page)
{
    static const QVector<PdfEditor::Link> emptyLinks;
    if (!m_document || page < 0 || page >= m_pageLinkCaches.size())
        return emptyLinks;
    if (!m_pageLinkCaches.at(page).loaded)
        loadPageLinks(page);
    return m_pageLinkCaches.at(page).links;
}

void PageView::loadPageLinks(int page)
{
    PageLinkCache &cache = m_pageLinkCaches[page];
    cache.links = m_document->linksOnPage(page);
    if (!m_document->lastError().isEmpty()) {
        qWarning().noquote() << "Could not load links for page" << page + 1
                             << ":" << m_document->lastError();
    }
    cache.loaded = true;
}

PdfEditor::Link PageView::linkAtViewportPoint(const QPoint &point)
{
    const int page = pageAtViewportPoint(point);
    if (page < 0)
        return {};

    const QPointF pagePoint = pagePointFor(page, point);
    for (const PdfEditor::Link &link : linksOnPage(page)) {
        if (link.bounds.contains(pagePoint))
            return link;
    }
    return {};
}

void PageView::setHoveredLink(const QUrl &url)
{
    const QString scheme = url.scheme().toLower();
    const QUrl websiteUrl = scheme == QLatin1String("http")
                                || scheme == QLatin1String("https")
        ? url : QUrl();
    if (websiteUrl == m_hoveredLinkUrl)
        return;

    m_hoveredLinkUrl = websiteUrl;
    emit linkHovered(websiteUrl);
}

int PageView::nearestPage(const QPoint &viewportPos) const
{
    const int y = viewportPos.y() + verticalScrollBar()->value();
    const auto page = std::lower_bound(
        m_pageRects.cbegin(), m_pageRects.cend(), y,
        [](const QRect &rect, int position) { return rect.bottom() < position; });
    if (page == m_pageRects.cend())
        return qMax(0, int(m_pageRects.size()) - 1);
    return int(page - m_pageRects.cbegin());
}

QRect PageView::pageRectInViewport(int page) const
{
    return m_pageRects.at(page).translated(-horizontalScrollBar()->value(),
                                           -verticalScrollBar()->value());
}

QPointF PageView::pagePointFor(int page, const QPoint &viewportPos) const
{
    const QRect r = pageRectInViewport(page);
    const QSizeF size = m_pageSizes.at(page);
    return QPointF(qBound(0.0, (viewportPos.x() - r.x()) / m_scale, size.width()),
                   qBound(0.0, (viewportPos.y() - r.y()) / m_scale, size.height()));
}

// search results

void PageView::setSearchModel(SearchResultModel *model)
{
    m_search = model;
    if (!m_search)
        return;
    auto repaint = [this]() { viewport()->update(); };
    connect(m_search, &QAbstractItemModel::modelReset, this, [this, repaint]() {
        m_searchIndex = -1;
        repaint();
    });
    connect(m_search, &QAbstractItemModel::rowsInserted, this, repaint);
}

void PageView::setCurrentSearchResultIndex(int index)
{
    m_searchIndex = index;
    viewport()->update();
}

void PageView::drawSearchResults(QPainter &painter, int page, const QRect &pageRect,
                                 const PdfEditor::SearchResult &current)
{
    if (!m_search)
        return;
    const QVector<PdfEditor::SearchResult> &results = m_search->resultsOnPage(page);
    for (const PdfEditor::SearchResult &result : results) {
        const bool isCurrent = current.page == page && current.location == result.location;
        for (const QRectF &r : result.rectangles) {
            const QRectF px(pageRect.x() + r.x() * m_scale, pageRect.y() + r.y() * m_scale,
                            r.width() * m_scale, r.height() * m_scale);
            painter.fillRect(px, isCurrent ? QColor(255, 140, 0, 110) : QColor(255, 235, 0, 100));
            if (isCurrent) {
                painter.setPen(QPen(QColor(255, 100, 0), 2));
                painter.drawRect(px);
            }
        }
    }
}

void PageView::drawFormFieldOverlays(QPainter &painter, int page, const QRect &pageRect)
{
    for (const FormFieldOverlay &overlay : std::as_const(m_formFieldOverlays)) {
        if (overlay.page != page)
            continue;

        const QRectF bounds(
            pageRect.x() + overlay.field.bounds.x() * m_scale,
            pageRect.y() + overlay.field.bounds.y() * m_scale,
            overlay.field.bounds.width() * m_scale,
            overlay.field.bounds.height() * m_scale);
        painter.save();
        painter.setClipRect(pageRect, Qt::IntersectClip);
        if (overlay.field.type == FormField::Type::Signature
            && (overlay.field.visualSignature || !overlay.field.editableSignature)) {
            painter.restore();
            continue;
        }
        painter.fillRect(bounds, Qt::white);
        painter.setPen(QPen(QColor(130, 130, 130), 1));

        QString text = overlay.field.type == FormField::Type::Signature
                           ? QStringLiteral("Sign here") : overlay.field.value;
        if (overlay.field.password)
            text = QString(text.size(), QLatin1Char('*'));
        if (overlay.field.type == FormField::Type::ComboBox
            || overlay.field.type == FormField::Type::ListBox) {
            const int valueIndex = overlay.field.optionValues.indexOf(text);
            if (valueIndex >= 0 && valueIndex < overlay.field.options.size())
                text = overlay.field.options.at(valueIndex);
        }

        if (overlay.field.type == FormField::Type::CheckBox) {
            painter.setBrush(Qt::NoBrush);
            painter.drawRect(bounds.adjusted(0.5, 0.5, -0.5, -0.5));
            if (overlay.field.checked) {
                painter.setPen(QPen(overlay.field.color, qMax(1.0, bounds.width() * 0.09),
                                    Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                if (overlay.field.checkMark == PdfEditor::CheckMark::Shade) {
                    painter.fillRect(bounds.adjusted(bounds.width() * .2, bounds.height() * .2,
                                                     -bounds.width() * .2, -bounds.height() * .2),
                                     overlay.field.color);
                } else if (overlay.field.checkMark == PdfEditor::CheckMark::Cross) {
                    painter.drawLine(bounds.topLeft() + QPointF(bounds.width() * .23, bounds.height() * .23),
                                     bounds.bottomRight() - QPointF(bounds.width() * .23, bounds.height() * .23));
                    painter.drawLine(QPointF(bounds.left() + bounds.width() * .23, bounds.bottom() - bounds.height() * .23),
                                     QPointF(bounds.right() - bounds.width() * .23, bounds.top() + bounds.height() * .23));
                } else {
                    painter.drawLine(QPointF(bounds.left() + bounds.width() * 0.22,
                                             bounds.center().y()),
                                     QPointF(bounds.left() + bounds.width() * 0.43,
                                             bounds.bottom() - bounds.height() * 0.24));
                    painter.drawLine(QPointF(bounds.left() + bounds.width() * 0.43,
                                             bounds.bottom() - bounds.height() * 0.24),
                                     QPointF(bounds.right() - bounds.width() * 0.16,
                                             bounds.top() + bounds.height() * 0.2));
                }
            }
            painter.restore();
            continue;
        }
        if (overlay.field.type == FormField::Type::RadioButton) {
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(bounds.adjusted(0.5, 0.5, -0.5, -0.5));
            if (overlay.field.checked) {
                painter.setPen(Qt::NoPen);
                painter.setBrush(Qt::black);
                painter.drawEllipse(bounds.adjusted(bounds.width() * 0.27,
                                                    bounds.height() * 0.27,
                                                    -bounds.width() * 0.27,
                                                    -bounds.height() * 0.27));
            }
            painter.restore();
            continue;
        }
        if (overlay.field.type == FormField::Type::ListBox && overlay.field.editableListBox) {
            painter.setBrush(Qt::NoBrush);
            painter.drawRect(bounds.adjusted(0.5, 0.5, -0.5, -0.5));
            painter.setClipRect(bounds.adjusted(1, 1, -1, -1), Qt::IntersectClip);
            QFont font(QStringLiteral("Helvetica"));
            font.setPixelSize(qMax(1, qRound(12 * m_scale)));
            painter.setFont(font);
            const QFontMetricsF metrics(font);
            const qreal rowHeight = 12.0 * 1.116 * m_scale;
            for (int i = overlay.field.listTopIndex; i < overlay.field.options.size(); ++i) {
                const QRectF row(bounds.left() + m_scale, bounds.top() + 2 * m_scale
                                 + (i - overlay.field.listTopIndex) * rowHeight,
                                 bounds.width() - 2 * m_scale, rowHeight);
                if (row.top() >= bounds.bottom())
                    break;
                if (overlay.field.selectedValues.contains(overlay.field.optionValues.value(i)))
                    painter.fillRect(row, QColor(166, 204, 255));
                painter.setPen(Qt::black);
                painter.drawText(row.adjusted(2 * m_scale, 0, -2 * m_scale, 0),
                                 Qt::AlignLeft | Qt::AlignVCenter,
                                 metrics.elidedText(overlay.field.options[i], Qt::ElideRight,
                                                    qMax(0, int(row.width() - 4 * m_scale))));
            }
            painter.restore();
            continue;
        }

        painter.setBrush(Qt::NoBrush);
        painter.drawRect(bounds.adjusted(0.5, 0.5, -0.5, -0.5));
        QFont font = painter.font();
        if (overlay.field.type == FormField::Type::Text)
            font.setFamily(overlay.field.fontFamily);
        if (overlay.field.type == FormField::Type::Text && !overlay.field.multiline) {
            font = formTextFont(font, overlay.field.fontSize, m_scale, bounds.size(), text);
        } else {
            const qreal fontSize = qBound(6.0, bounds.height() * 0.58, 18.0);
            font.setPixelSize(qMax(1, qRound(fontSize)));
        }
        painter.setFont(font);
        painter.setPen(overlay.field.type == FormField::Type::Text ? overlay.field.color : QColor(Qt::black));
        const qreal arrowWidth = qMin(18.0, qMax(12.0, bounds.height() * 0.9));
        const qreal rightPadding = overlay.field.type == FormField::Type::ComboBox
                                       ? arrowWidth + 3 : 3;
        const QRectF textBounds = bounds.adjusted(3, 1, -rightPadding, -1);
        if (overlay.field.multiline) {
            painter.drawText(textBounds, Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, text);
        } else {
            painter.drawText(textBounds, Qt::AlignLeft | Qt::AlignVCenter, text);
        }
        if (overlay.field.type == FormField::Type::ComboBox) {
            const QRectF buttonBounds(bounds.right() - arrowWidth, bounds.top() + 1,
                                      arrowWidth - 1, qMax(0.0, bounds.height() - 2));
            painter.fillRect(buttonBounds, QColor(240, 240, 240));
            painter.setPen(QColor(150, 150, 150));
            painter.drawLine(QPointF(buttonBounds.left(), bounds.top() + 1),
                             QPointF(buttonBounds.left(), bounds.bottom() - 1));

            const QPointF center = buttonBounds.center();
            const qreal halfArrowWidth = qMin(4.0, buttonBounds.width() * 0.28);
            const qreal halfArrowHeight = qMin(2.5, buttonBounds.height() * 0.16);
            QPolygonF arrow;
            arrow << QPointF(center.x() - halfArrowWidth, center.y() - halfArrowHeight)
                  << QPointF(center.x() + halfArrowWidth, center.y() - halfArrowHeight)
                  << QPointF(center.x(), center.y() + halfArrowHeight);
            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor(55, 55, 55));
            painter.drawPolygon(arrow);
        }
        painter.restore();
    }
    if (m_signatureFieldTargetPage == page) {
        for (const FormFieldOverlay &overlay : std::as_const(m_formFieldOverlays)) {
            if (overlay.page == page && overlay.field.widgetIndex == m_signatureFieldTargetIndex
                && overlay.field.type == FormField::Type::Signature) {
                painter.save();
                painter.setClipRect(pageRect, Qt::IntersectClip);
                painter.setPen(QPen(QColor(0, 76, 153), 2));
                painter.setBrush(Qt::NoBrush);
                painter.drawRect(pageToViewport(pageRect, overlay.field.editBounds));
                painter.restore();
                break;
            }
        }
    }
    if (!m_formFieldTool)
        return;

    painter.save();
    painter.setClipRect(pageRect, Qt::IntersectClip);
    for (const FormFieldSelection &selection : selectedFormFields()) {
        if (selection.page != page)
            continue;
        const QRectF bounds = pageToViewport(pageRect, selection.field.editBounds);
        painter.setPen(QPen(QColor(0, 76, 153), 2));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(bounds);
        if (m_additionalFormSelections.isEmpty()) {
            painter.setBrush(Qt::white);
            const QPointF corners[] = {
                bounds.topLeft(), bounds.topRight(), bounds.bottomLeft(), bounds.bottomRight()
            };
            for (const QPointF &corner : corners)
                painter.drawRect(QRectF(corner - QPointF(4, 4), QSizeF(8, 8)));
        }
    }
    painter.restore();
}

// painting

QPixmap PageView::pageImage(int page, const QSize &size, qreal dpr,
                            bool includeAnnotations)
{
    RasterStore &store = includeAnnotations ? m_pageStore : m_baseStore;
    const RasterKey key{ page, size.width(), size.height(), -1, -1, includeAnnotations };
    if (const QPixmap *cached = rasterFor(store, key, size * dpr, QRectF(), dpr))
        return *cached;
    if (store.failed.contains(key))
        return {};

    QPixmap closestPreview;
    double closestScore = std::numeric_limits<double>::max();
    for (const RasterKey &candidateKey : store.cache.keys()) {
        if (candidateKey.page != page)
            continue;
        QPixmap *candidate = store.cache.object(candidateKey);
        if (!candidate)
            continue;
        const double logicalWidth = candidate->width() / candidate->devicePixelRatio();
        const double logicalHeight = candidate->height() / candidate->devicePixelRatio();
        const double score = qAbs(qLn(qMax(1.0, logicalWidth) / qMax(1, size.width())))
                             + qAbs(qLn(qMax(1.0, logicalHeight) / qMax(1, size.height())));
        if (score < closestScore) {
            closestScore = score;
            closestPreview = *candidate;
        }
    }
    return closestPreview;
}

QPixmap PageView::pageTile(int page, const QSize &fullSize, int tileX, int tileY,
                           int tileSize, qreal dpr, bool includeAnnotations)
{
    const int pixelX = tileX * tileSize;
    const int pixelY = tileY * tileSize;
    const QSize tilePixels(qMin(tileSize, fullSize.width() - pixelX),
                           qMin(tileSize, fullSize.height() - pixelY));
    if (tilePixels.isEmpty() || page < 0 || page >= m_pageSizes.size())
        return {};

    const QSizeF pageSize = m_pageSizes.at(page);
    const QRectF pageRegion(
        pageSize.width() * pixelX / fullSize.width(),
        pageSize.height() * pixelY / fullSize.height(),
        pageSize.width() * tilePixels.width() / fullSize.width(),
        pageSize.height() * tilePixels.height() / fullSize.height());
    const RasterKey key{ page, fullSize.width(), fullSize.height(), tileX, tileY,
                         includeAnnotations };
    const QPixmap *cached = rasterFor(m_tileStore, key, tilePixels, pageRegion, dpr);
    return cached ? *cached : QPixmap();
}

const QPixmap *PageView::rasterFor(RasterStore &store, const RasterKey &key,
                                   const QSize &renderSize, const QRectF &pageRegion,
                                   qreal dpr)
{
    const QPixmap *cached = store.cache.object(key);
    if ((cached && !store.stale.contains(key)) || store.failed.contains(key)
        || store.pending.contains(key)) {
        return cached;
    }
    if (m_pageStore.pending.size() + m_baseStore.pending.size()
            + m_tileStore.pending.size() >= kMaxPendingPageRenders) {
        m_renderRequestsSaturated = true;
        return cached;
    }

    store.pending.insert(key);
    const quint64 generation = m_renderGeneration;
    const DocumentSource source = m_renderSource;
    RasterStore *target = &store;
    m_renderPool.start(QRunnable::create(
        [this, target, key, generation, source, renderSize, pageRegion, dpr]() {
            thread_local MuPdfRenderCache renderer;
            QImage image;
            QString error;
            if (renderer.open(source, &error)) {
                image = pageRegion.isNull()
                            ? renderer.render(key.page, renderSize, key.annotated, &error)
                            : renderer.renderRegion(key.page, pageRegion, renderSize,
                                                    key.annotated, &error);
                if (image.isNull() && error.isEmpty())
                    error = QStringLiteral("PDF renderer returned an empty page image.");
            }
            QMetaObject::invokeMethod(
                this,
                [this, target, key, generation, dpr, image = std::move(image),
                 error = std::move(error)]() {
                    if (generation == m_renderGeneration)
                        finishRasterRender(*target, key, dpr, image, error);
                },
                Qt::QueuedConnection);
        }), -qAbs(key.page - m_currentPage));
    return cached;
}

void PageView::finishRasterRender(RasterStore &store, const RasterKey &key, qreal dpr,
                                  const QImage &image, const QString &error)
{
    store.pending.remove(key);
    if (image.isNull()) {
        store.failed.insert(key);
        qWarning().noquote()
            << QStringLiteral("Could not render PDF page %1: %2")
                   .arg(key.page + 1).arg(error);
    } else {
        store.failed.remove(key);
        store.stale.remove(key);
        QPixmap pixmap = QPixmap::fromImage(image);
        pixmap.setDevicePixelRatio(dpr);
        const qint64 bytes = qint64(pixmap.width()) * pixmap.height() * 4;
        const int costKilobytes = int(qBound<qint64>(
            qint64(1), (bytes + 1023) / 1024,
            qint64(std::numeric_limits<int>::max())));
        if (!store.cache.insert(key, new QPixmap(pixmap), costKilobytes)) {
            store.failed.insert(key);
            qWarning().noquote()
                << QStringLiteral("Page %1 raster (%2 KB) exceeds its cache (%3 KB); "
                                  "not caching it.")
                       .arg(key.page + 1).arg(costKilobytes).arg(store.cache.maxCost());
        } else {
            enforcePageRasterBudget();
            qCDebug(lcPageRasterCache)
                << "Raster cache bytes:" << qint64(rasterCostKilobytes()) * 1024
                << "images:" << m_pageStore.cache.size() + m_baseStore.cache.size()
                                    + m_tileStore.cache.size();
            if (key.annotated)
                finishPendingRasterPreview(
                    key.page, key.isTile() ? QSize(key.width, key.height) : QSize());
        }
    }
    trimPageImageCaches();

    if (key.page >= 0 && key.page < m_pageRects.size()) {
        const QPoint offset(horizontalScrollBar()->value(), verticalScrollBar()->value());
        viewport()->update(m_pageRects.at(key.page).translated(-offset));
    }
    if (m_renderRequestsSaturated) {
        m_renderRequestsSaturated = false;
        viewport()->update();
    }
}

void PageView::drawTiledPage(QPainter &painter, int page, const QRect &target,
                             const QRect &exposed, qreal dpr)
{
    if (page < 0 || page >= m_pageSizes.size() || dpr <= 0.0)
        return;
    const QSize fullSize(qMax(1, qRound(target.width() * dpr)),
                         qMax(1, qRound(target.height() * dpr)));
    const QRect visible = target.intersected(exposed);
    if (visible.isEmpty())
        return;

    const int firstTileX = qMax(
        0, int(qFloor((visible.left() - target.left()) * dpr / kPageTileSize)));
    const int lastTileX = qMin(
        (fullSize.width() - 1) / kPageTileSize,
        int(qFloor((visible.right() - target.left()) * dpr / kPageTileSize)));
    const int firstTileY = qMax(
        0, int(qFloor((visible.top() - target.top()) * dpr / kPageTileSize)));
    const int lastTileY = qMin(
        (fullSize.height() - 1) / kPageTileSize,
        int(qFloor((visible.bottom() - target.top()) * dpr / kPageTileSize)));
    reserveTileCache((lastTileX - firstTileX + 1) * (lastTileY - firstTileY + 1));

    for (int tileY = firstTileY; tileY <= lastTileY; ++tileY) {
        for (int tileX = firstTileX; tileX <= lastTileX; ++tileX) {
            const QPixmap tile = pageTile(page, fullSize, tileX, tileY,
                                          kPageTileSize, dpr, true);
            if (tile.isNull())
                continue;
            const int pixelX = tileX * kPageTileSize;
            const int pixelY = tileY * kPageTileSize;
            const QRectF destination(
                target.left() + pixelX / dpr,
                target.top() + pixelY / dpr,
                tile.width() / dpr,
                tile.height() / dpr);
            painter.drawPixmap(destination, tile, tile.rect());
        }
    }
}

void PageView::drawStroke(QPainter &painter, const Stroke &stroke, const QRect &pageRect)
{
    if (stroke.points.isEmpty())
        return;

    QPolygonF polygon;
    for (const QPointF &p : stroke.points)
        polygon << QPointF(pageRect.x() + p.x() * m_scale, pageRect.y() + p.y() * m_scale);

    QColor color = stroke.style.color;
    color.setAlphaF(stroke.style.opacity);

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(QPen(color, qMax(1.0, stroke.style.widthPoints * m_scale),
                        Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.setBrush(Qt::NoBrush);
    if (polygon.size() == 1)
        painter.drawPoint(polygon.first());
    else
        painter.drawPolyline(polygon);
    painter.restore();
}

QRectF PageView::pageToViewport(const QRect &target, const QRectF &pageBounds) const
{
    return QRectF(target.x() + pageBounds.x() * m_scale,
                  target.y() + pageBounds.y() * m_scale,
                  pageBounds.width() * m_scale, pageBounds.height() * m_scale);
}

void PageView::drawEmptyState(QPainter &painter, const QRect &exposed)
{
    painter.fillRect(exposed, QColor(245, 247, 250));
    if (!m_loading) {
        painter.setPen(QColor(42, 52, 64));
        QFont titleFont = painter.font();
        titleFont.setPixelSize(22);
        titleFont.setWeight(QFont::DemiBold);
        painter.setFont(titleFont);
        const QRect titleRect(0, viewport()->height() / 2 - 66,
                              viewport()->width(), 34);
        painter.drawText(titleRect, Qt::AlignHCenter | Qt::AlignVCenter,
                         QStringLiteral("No PDF open"));

        QFont hintFont = painter.font();
        hintFont.setPixelSize(14);
        hintFont.setWeight(QFont::Normal);
        painter.setFont(hintFont);
        painter.setPen(QColor(100, 110, 122));
        const QRect hintRect(16, viewport()->height() / 2 - 27,
                             viewport()->width() - 32, 28);
        painter.drawText(hintRect, Qt::AlignHCenter | Qt::AlignVCenter,
                         QStringLiteral("Drag a PDF here or open one to get started"));
    }
    drawLoadingIndicator(painter);
}

void PageView::appendErasedInk(QPainterPath &erasedInk, const QVector<Stroke> &strokes) const
{
    for (const Stroke &stroke : strokes) {
        if (stroke.points.isEmpty())
            continue;
        QPainterPath strokePath;
        const QPointF &first = stroke.points.first();
        strokePath.moveTo(first.x() * m_scale, first.y() * m_scale);
        for (int i = 1; i < stroke.points.size(); ++i) {
            const QPointF &point = stroke.points.at(i);
            strokePath.lineTo(point.x() * m_scale, point.y() * m_scale);
        }

        const qreal width = qMax(0.1, stroke.style.widthPoints * m_scale);
        if (stroke.points.size() == 1) {
            const QPointF point = strokePath.currentPosition();
            erasedInk.addEllipse(point, width / 2.0, width / 2.0);
        } else {
            QPainterPathStroker stroker;
            stroker.setWidth(width);
            stroker.setCapStyle(Qt::RoundCap);
            stroker.setJoinStyle(Qt::RoundJoin);
            erasedInk.addPath(stroker.createStroke(strokePath));
        }
    }
}

void PageView::drawPageRaster(QPainter &painter, int page, const QRect &target,
                              const QRect &exposed, qreal dpr)
{
    painter.fillRect(target, Qt::white);
    const QSize fullRasterSize(qMax(1, qRound(target.width() * dpr)),
                               qMax(1, qRound(target.height() * dpr)));
    const bool erasingThisPage = m_erasing && m_erasePage == page;
    const bool tiledPage =
        (fullRasterSize.width() > kPageTileThreshold
         || fullRasterSize.height() > kPageTileThreshold
         || qint64(fullRasterSize.width()) * fullRasterSize.height()
                > kPageTileAreaThreshold)
        && !erasingThisPage
        && m_pendingErasedPage != page;
    QPixmap renderedPage;
    if (tiledPage)
        drawTiledPage(painter, page, target, exposed, dpr);
    else
        renderedPage = pageImage(page, target.size(), dpr);
    const bool exactPageImage = !renderedPage.isNull()
                                && qAbs(renderedPage.width() / dpr
                                        - target.width()) < 1.0
                                && qAbs(renderedPage.height() / dpr
                                        - target.height()) < 1.0;
    QPainterPath erasedInk;
    if (exactPageImage && erasingThisPage) {
        QVector<Stroke> erasedStrokes;
        for (const ErasePreviewStroke &preview : std::as_const(m_erasePreviewStrokes)) {
            if (preview.erased)
                erasedStrokes.append(preview.stroke);
        }
        appendErasedInk(erasedInk, erasedStrokes);
    }
    if (exactPageImage && m_pendingErasedPage == page)
        appendErasedInk(erasedInk, m_pendingErasedStrokes);
    if (!renderedPage.isNull())
        painter.drawPixmap(target, renderedPage, renderedPage.rect());
    if ((erasingThisPage || m_pendingErasedPage == page)
        && exactPageImage && !erasedInk.isEmpty()) {
        const QPixmap basePage = pageImage(page, target.size(), dpr, false);
        painter.save();
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.setClipPath(erasedInk.translated(target.topLeft()),
                            Qt::IntersectClip);
        painter.drawPixmap(target, basePage, basePage.rect());
        painter.restore();
    }
}

void PageView::drawSelectionHighlight(QPainter &painter, int page, const QRect &target)
{
    for (SelectionPart &part : m_selection) {
        if (part.page != page)
            continue;
        resolveSelectionPart(part);
        painter.save();
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(0, 120, 215, 90));
        for (const QPolygonF &polygon : part.bounds) {
            QPolygonF mapped;
            for (const QPointF &p : polygon)
                mapped << QPointF(target.x() + p.x() * m_scale,
                                  target.y() + p.y() * m_scale);
            painter.drawPolygon(mapped);
        }
        painter.restore();
    }
}

void PageView::drawTextAnnotationPreview(QPainter &painter, int page, const QRect &target,
                                         qreal dpr, const QRectF &oldBounds,
                                         const QRectF &newBounds,
                                         const PdfEditor::TextBoxContent &content)
{
    if (!oldBounds.isEmpty()) {
        const QPixmap basePage = pageImage(page, target.size(), dpr, false);
        if (!basePage.isNull()) {
            painter.save();
            painter.setCompositionMode(QPainter::CompositionMode_Source);
            painter.setClipRect(pageToViewport(target, oldBounds), Qt::IntersectClip);
            painter.drawPixmap(target, basePage, basePage.rect());
            painter.restore();
        }
    }

    if (newBounds.isEmpty() || content.runs.isEmpty())
        return;

    // Same whole-pixel rectangle the editor occupied, so the text does not move.
    const QRectF area = textBoxViewportRect(target, newBounds);
    const std::unique_ptr<QTextDocument> document =
        makeTextBoxDocument(content, m_scale, area.width(), runForStyle(m_style));
    painter.save();
    painter.setClipRect(area, Qt::IntersectClip);
    painter.translate(area.topLeft());
    document->drawContents(&painter);
    ListFormat::paintMarkers(&painter, document.get());
    painter.restore();
}

void PageView::drawImageStampPreview(QPainter &painter, int page, const QRect &target,
                                     qreal dpr, const QRectF &oldBounds,
                                     const QRectF &newBounds, const QImage &image)
{
    const QPixmap basePage = pageImage(page, target.size(), dpr, false);
    if (!basePage.isNull()) {
        painter.save();
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.setClipRect(pageToViewport(target, oldBounds), Qt::IntersectClip);
        painter.drawPixmap(target, basePage, basePage.rect());
        painter.restore();
    }
    if (!newBounds.isEmpty() && !image.isNull()) {
        painter.save();
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter.drawImage(pageToViewport(target, newBounds), image);
        painter.restore();
    }
}

void PageView::drawPageOverlays(QPainter &painter, int page, const QRect &target, qreal dpr)
{
    painter.save();
    painter.setClipRect(target, Qt::IntersectClip);

    drawSelectionHighlight(painter, page, target);
    m_reconstruction->paint(painter, page, target);

    if ((m_movingTextAnnotation || m_resizingTextAnnotation)
        && m_selectedTextAnnotationPage == page) {
        drawTextAnnotationPreview(painter, page, target, dpr,
                                  m_textAnnotationResizeOriginalBounds,
                                  m_selectedTextAnnotationBounds,
                                  m_selectedTextAnnotationContent);
    }
    if (m_pendingTextAnnotationPreview.page == page) {
        drawTextAnnotationPreview(painter, page, target, dpr,
                                  m_pendingTextAnnotationPreview.oldBounds,
                                  m_pendingTextAnnotationPreview.newBounds,
                                  m_pendingTextAnnotationPreview.content);
    }

    if (m_selectedImagePage == page) {
        if ((m_movingImageStamp || m_resizingImageStamp)
            && !m_selectedImagePixmap.isNull()) {
            drawImageStampPreview(painter, page, target, dpr, m_imageStampOriginalBounds,
                                  m_selectedImageBounds, m_selectedImagePixmap);
        }
        drawSelectionFrame(painter, pageToViewport(target, m_selectedImageBounds),
                           Qt::NoBrush);
    }
    if (m_pendingImageStampPreview.page == page) {
        drawImageStampPreview(painter, page, target, dpr,
                              m_pendingImageStampPreview.oldBounds,
                              m_pendingImageStampPreview.newBounds,
                              m_pendingImageStampPreview.image);
    }

    const bool editingAnnotation = m_editor && m_editingTextAnnotation;
    // The page still shows the old text; hide it for as long as the box is open,
    // otherwise it ghosts through the editor and sits a little off the typed text.
    if (editingAnnotation && m_editorPage == page) {
        drawTextAnnotationPreview(painter, page, target, dpr, m_editorOriginalBox,
                                  QRectF(), PdfEditor::TextBoxContent());
    }
    if (m_selectedTextAnnotationPage == page && !editingAnnotation) {
        drawSelectionFrame(painter,
                           pageToViewport(target, m_selectedTextAnnotationBounds),
                           QColor(0, 102, 204, 35));
    }

    for (const Stroke &stroke : std::as_const(m_strokes)) {
        if (stroke.page == page)
            drawStroke(painter, stroke, target);
    }
    for (const Stroke &stroke : std::as_const(m_pendingCommittedStrokes)) {
        if (stroke.page == page)
            drawStroke(painter, stroke, target);
    }
    if (m_drawing && m_activeStroke.page == page)
        drawStroke(painter, m_activeStroke, target);

    if (m_imageActive && m_imagePage == page && !m_replacedImageId.isEmpty())
        drawImageStampPreview(painter, page, target, dpr, m_replacedImageBounds,
                              QRectF(), QImage());

    if (m_imageActive && m_imagePage == page)
        drawImagePlacement(painter, target);

    if (m_drawTool && m_eraserActive && m_erasePage == page) {
        const QPointF center(m_eraserCursorPos);
        const qreal radius = qMax(4.0, m_drawStyle.widthPoints * m_scale / 2.0);
        painter.save();
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setPen(QPen(QColor(40, 40, 40, 190), 1));
        painter.setBrush(QColor(255, 255, 255, 100));
        painter.drawEllipse(center, radius, radius);
        painter.restore();
    }

    const QColor redactionLine(120, 0, 0);
    const QColor redactionFill(180, 0, 0, 150);
    for (int i = 0; i < m_redactionAreas.size(); ++i) {
        const PdfEditor::RedactionArea &area = m_redactionAreas.at(i);
        if (area.page != page)
            continue;
        if (i == m_redactionHighlight)
            drawDashedRegion(painter, pageToViewport(target, area.bounds),
                             QColor(255, 140, 0), QColor(255, 140, 0, 130));
        else
            drawDashedRegion(painter, pageToViewport(target, area.bounds),
                             redactionLine, redactionFill);
    }
    if (m_redactionDrawing && m_redactionPage == page
        && !m_redactionPreview.isEmpty()) {
        drawDashedRegion(painter, pageToViewport(target, m_redactionPreview),
                         redactionLine, redactionFill);
    }
    if (m_signatureDrawing && m_signaturePage == page
        && !m_signaturePreview.isEmpty()) {
        drawDashedRegion(painter, pageToViewport(target, m_signaturePreview),
                         QColor(0, 76, 153), QColor(0, 102, 204, 40));
    }

    painter.restore();
}

void PageView::paintEvent(QPaintEvent *event)
{
    QPainter painter(viewport());
    if (m_pageRects.isEmpty()) {
        drawEmptyState(painter, event->rect());
        return;
    }
    painter.fillRect(event->rect(), QColor(70, 70, 70));
    if (!m_document)
        return;

    const QPoint offset(horizontalScrollBar()->value(), verticalScrollBar()->value());
    const QRect visible(offset, viewport()->size());
    const qreal dpr = devicePixelRatioF();

    PdfEditor::SearchResult current;
    if (m_search && m_searchIndex >= 0
        && m_searchIndex < m_search->rowCount(QModelIndex())) {
        current = m_search->resultAtIndex(m_searchIndex);
    }

    const auto firstVisiblePage = std::lower_bound(
        m_pageRects.cbegin(), m_pageRects.cend(), visible.top(),
        [](const QRect &rect, int y) { return rect.bottom() < y; });
    for (int page = int(firstVisiblePage - m_pageRects.cbegin());
         page < m_pageRects.size(); ++page) {
        const QRect &r = m_pageRects.at(page);
        if (r.top() > visible.bottom())
            break;

        const QRect target = r.translated(-offset);
        drawPageRaster(painter, page, target, event->rect(), dpr);
        drawSearchResults(painter, page, target, current);
        drawFormFieldOverlays(painter, page, target);
        drawPageOverlays(painter, page, target, dpr);
    }

    if (m_dragging && !m_dragRect.isNull()) {
        painter.setPen(QPen(QColor(0, 102, 204), 2, Qt::DashLine));
        painter.setBrush(QColor(0, 102, 204, 40));
        painter.drawRect(m_dragRect);
    }

    drawLoadingIndicator(painter);
}

void PageView::resizeEvent(QResizeEvent *event)
{
    QAbstractScrollArea::resizeEvent(event);
    recalculateLayout(true);
}

void PageView::scrollContentsBy(int dx, int dy)
{
    QAbstractScrollArea::scrollContentsBy(dx, dy);
    positionEditor();
    positionFormEditor();
    m_reconstruction->reposition();
    if (!m_jumping)
        updateCurrentPage();
}

void PageView::wheelEvent(QWheelEvent *event)
{
    if (m_loading || m_interactionBlocked) {
        event->accept();
        return;
    }

    if (event->modifiers() & Qt::ControlModifier) {
        const double currentZoom = m_zoomTimer->isActive()
                                       ? m_pendingZoomFactor
                                       : zoomFactor();
        m_pendingZoomFactor = currentZoom
                              * (event->angleDelta().y() > 0 ? 1.1 : 1.0 / 1.1);
        m_zoomTimer->start();
        event->accept();
        return;
    }
    QAbstractScrollArea::wheelEvent(event);
}

void PageView::keyPressEvent(QKeyEvent *event)
{
    if (m_loading || m_interactionBlocked) {
        event->accept();
        return;
    }

    if (event->key() == Qt::Key_Escape && m_reconstruction->isAddingText()) {
        m_reconstruction->setAddTextMode(false);
        return;
    }

    if (m_imageAwaiting || m_imageActive) {
        if (event->key() == Qt::Key_Escape) {
            finishImage(false);
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            finishImage(true);
            return;
        }
    }

    if (event->matches(QKeySequence::Copy) && !m_selection.isEmpty()) {
        copySelection();
        return;
    }
    if (event->matches(QKeySequence::SelectAll)) {
        selectAllText();
        return;
    }
    if (event->key() == Qt::Key_Escape && !m_selection.isEmpty()) {
        clearSelection();
        return;
    }
    if (event->key() == Qt::Key_Escape && m_selectedTextAnnotationPage >= 0) {
        clearSelectedTextAnnotation();
        return;
    }
    if (event->key() == Qt::Key_Escape && m_selectedImagePage >= 0) {
        clearSelectedImageStamp();
        return;
    }
    if (event->key() == Qt::Key_Escape && m_redactionTool) {
        setRedactionToolActive(false);
        return;
    }
    if (event->key() == Qt::Key_Escape && m_signatureTool) {
        setSignatureToolActive(false);
        return;
    }
    if (event->key() == Qt::Key_Escape && m_formFieldTool) {
        if (m_formFieldMode != FormFieldMode::Select)
            emit formFieldSelectModeRequested();
        else
            setFormFieldToolActive(false);
        return;
    }
    if (event->key() == Qt::Key_Delete && m_formFieldTool && m_selectedFormPage >= 0) {
        deleteSelectedFormField();
        return;
    }
    if (event->key() == Qt::Key_Delete && m_selectedTextAnnotationPage >= 0) {
        deleteSelectedTextAnnotation();
        return;
    }
    if (event->key() == Qt::Key_Delete && m_selectedImagePage >= 0) {
        deleteSelectedImageStamp();
        return;
    }
    QAbstractScrollArea::keyPressEvent(event);
}

void PageView::commitPendingEdits()
{
    m_reconstruction->flush();
    finishEditor(true);
    finishFormEditor(true);
    commitStrokes();
    finishImage(true);
}

// text selection

void PageView::resolveSelectionPart(SelectionPart &part)
{
    if (part.resolved || !m_document)
        return;
    const PdfEditor::TextSelection selection =
        m_document->selectText(part.page, part.start, part.end);
    part.bounds = selection.bounds;
    part.text = selection.text;
    part.resolved = true;
}

void PageView::updateSelection()
{
    const QVector<SelectionPart> previous = std::move(m_selection);
    m_selection.clear();
    if (!m_document || m_selStartPage < 0 || m_selEndPage < 0)
        return;

    int firstPage = m_selStartPage;
    int lastPage = m_selEndPage;
    QPointF a = m_selStartPoint;
    QPointF b = m_selEndPoint;
    const bool sameLine = qAbs(b.y() - a.y()) < 3.0;
    if (lastPage < firstPage
        || (lastPage == firstPage && (b.y() < a.y() || (sameLine && b.x() < a.x())))) {
        std::swap(firstPage, lastPage);
        std::swap(a, b);
    }

    constexpr int kNearPages = 1;
    const QPair<int, int> visible = visiblePageRange();
    const auto previousBegin = previous.cbegin();
    const auto previousEnd = previous.cend();

    for (int page = firstPage; page <= lastPage; ++page) {
        const QSizeF size = m_pageSizes.at(page);
        const QPointF start = (page == firstPage) ? a : QPointF(0, 0);
        const QPointF end = (page == lastPage) ? b : QPointF(size.width(), size.height());
        const bool endPage = page == firstPage || page == lastPage;

        if (!endPage) {
            const auto earlier = std::lower_bound(
                previousBegin, previousEnd, page,
                [](const SelectionPart &part, int value) { return part.page < value; });
            if (earlier != previousEnd && earlier->page == page
                && earlier->start == start && earlier->end == end) {
                m_selection.append(*earlier);
                continue;
            }
        }

        SelectionPart part;
        part.page = page;
        part.start = start;
        part.end = end;
        part.resolved = false;
        const bool nearViewport = visible.first >= 0
                                  && page >= visible.first - kNearPages
                                  && page <= visible.second + kNearPages;
        if (endPage || nearViewport) {
            resolveSelectionPart(part);
            if (part.text.isEmpty())
                continue;
        }
        m_selection.append(part);
    }
}

void PageView::extendSelection(const QPoint &viewportPos)
{
    if (!m_selMoved) {
        if ((viewportPos - m_selPressPos).manhattanLength() < QApplication::startDragDistance())
            return;
        m_selMoved = true;
    }

    int page = pageAtViewportPoint(viewportPos);
    if (page < 0)
        page = nearestPage(viewportPos);
    m_selEndPage = page;
    m_selEndPoint = pagePointFor(page, viewportPos);

    updateSelection();
    viewport()->update();
}

void PageView::selectWordAt(int page, const QPointF &point)
{
    if (!m_document || page < 0 || page >= m_pageSizes.size())
        return;

    const PdfEditor::TextSelection word = m_document->selectWord(page, point);
    if (word.text.isEmpty())
        return;

    m_selection.clear();
    SelectionPart part;
    part.page = page;
    part.bounds = word.bounds;
    part.text = word.text;
    m_selection.append(part);
    m_selStartPage = page;
    m_selEndPage = page;
    m_selStartPoint = point;
    m_selEndPoint = point;
    m_selMoved = true;
    m_selecting = false;
    m_autoScroll->stop();
    viewport()->update();
    emit textSelected();
}

void PageView::clearSelection()
{
    m_selStartPage = -1;
    m_selEndPage = -1;
    if (m_selection.isEmpty())
        return;
    m_selection.clear();
    viewport()->update();
}

void PageView::selectAllText()
{
    if (m_pageSizes.isEmpty())
        return;
    const int last = int(m_pageSizes.size()) - 1;
    m_selStartPage = 0;
    m_selStartPoint = QPointF(0, 0);
    m_selEndPage = last;
    m_selEndPoint = QPointF(m_pageSizes.at(last).width(), m_pageSizes.at(last).height());

    updateSelection();
    viewport()->update();
    if (!m_selection.isEmpty())
        emit textSelected();
}

void PageView::copySelection()
{
    if (m_selection.isEmpty())
        return;

    QStringList parts;
    bool waiting = false;
    for (SelectionPart &part : m_selection) {
        if (!part.resolved && !waiting) {
            QApplication::setOverrideCursor(Qt::WaitCursor);
            waiting = true;
        }
        resolveSelectionPart(part);
        if (!part.text.isEmpty())
            parts << part.text;
    }
    if (waiting)
        QApplication::restoreOverrideCursor();
    if (parts.isEmpty())
        return;
    QString text = parts.join(QLatin1Char('\n'));
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    QGuiApplication::clipboard()->setText(text);
}

void PageView::contextMenuEvent(QContextMenuEvent *event)
{
    if (m_loading || m_interactionBlocked)
        return;

    if (m_formFieldTool) {
        if (m_formFieldMode != FormFieldMode::Select)
            return;
        const int page = pageAtViewportPoint(event->pos());
        if (page < 0 || !selectFormFieldAt(page, pagePointFor(page, event->pos())))
            return;
        QMenu menu(this);
        QAction *rename = menu.addAction("Rename field...");
        QAction *esign = nullptr;
        QAction *digital = nullptr;
        if (m_selectedFormField.type == FormField::Type::Signature) {
            menu.addSeparator();
            esign = menu.addAction("E-sign");
            digital = menu.addAction("Digital signature...");
        }
        const int widgetIndex = m_selectedFormField.widgetIndex;
        const QString name = m_selectedFormField.name;
        const QAction *chosen = menu.exec(event->globalPos());
        if (chosen && chosen == rename)
            emit formFieldRenameRequested(page, widgetIndex, name);
        else if (chosen && chosen == esign)
            emit signatureFieldESignRequested(page, widgetIndex);
        else if (chosen && chosen == digital)
            emit signatureFieldDigitalSignRequested(page, widgetIndex);
        return;
    }

    if (m_textTool || m_drawTool || m_redactionTool || m_signatureTool || m_editor
        || m_imageAwaiting || m_imageActive)
        return;

    const int page = pageAtViewportPoint(event->pos());
    if (page >= 0) {
        const QPointF point = pagePointFor(page, event->pos());
        for (const FormFieldOverlay &overlay : std::as_const(m_formFieldOverlays)) {
            if (overlay.page != page || !overlay.field.bounds.contains(point))
                continue;
            if (overlay.field.type == FormField::Type::Signature) {
                QMenu menu(this);
                QAction *esign = menu.addAction("E-sign");
                QAction *digital = menu.addAction("Digital signature...");
                const int widgetIndex = overlay.field.widgetIndex;
                const QAction *chosen = menu.exec(event->globalPos());
                if (chosen == esign || chosen == digital) {
                    clearSelectedTextAnnotation();
                    clearSelectedImageStamp();
                    clearSelection();
                }
                if (chosen == esign)
                    emit signatureFieldESignRequested(page, widgetIndex);
                else if (chosen == digital)
                    emit signatureFieldDigitalSignRequested(page, widgetIndex);
                return;
            }
            break;
        }
    }
    int annotationId = 0;
    QRectF annotationBounds;
    PdfEditor::TextBoxContent annotationContent;
    const bool onAnnotation = page >= 0 && m_textAnnotationHandler
        && m_textAnnotationHandler(page, pagePointFor(page, event->pos()),
                                   &annotationId, &annotationBounds, &annotationContent);
    if (onAnnotation) {
        clearSelectedImageStamp();
        selectTextAnnotation(page, annotationId, annotationBounds, annotationContent);
    } else {
        clearSelectedTextAnnotation();
    }

    QMenu menu(this);
    QAction *editAnnotation = nullptr;
    QAction *deleteAnnotation = nullptr;
    QAction *deleteImage = nullptr;
    if (m_selectedTextAnnotationPage >= 0) {
        editAnnotation = menu.addAction("Edit added text...");
        deleteAnnotation = menu.addAction("Delete added text");
        menu.addSeparator();
    } else if (page >= 0 && m_imageStampHandler) {
        PdfEditor::ImageStamp stamp;
        if (m_imageStampHandler(page, pagePointFor(page, event->pos()), &stamp)) {
            selectImageStamp(page, stamp);
            deleteImage = menu.addAction("Delete added image");
            menu.addSeparator();
        } else {
            clearSelectedImageStamp();
        }
    }
    QAction *copy = menu.addAction("Copy");
    copy->setShortcut(QKeySequence::Copy);
    copy->setEnabled(!m_selection.isEmpty());
    QAction *all = menu.addAction("Select all");
    all->setShortcut(QKeySequence::SelectAll);

    const QAction *chosen = menu.exec(event->globalPos());
    if (chosen && chosen == editAnnotation) {
        emit textAnnotationEditRequested(m_selectedTextAnnotationPage,
                                         m_selectedTextAnnotationId,
                                         m_selectedTextAnnotationContents);
    } else if (chosen && chosen == deleteAnnotation) {
        deleteSelectedTextAnnotation();
    } else if (chosen && chosen == deleteImage) {
        deleteSelectedImageStamp();
    } else if (chosen && chosen == copy) {
        copySelection();
    } else if (chosen && chosen == all) {
        selectAllText();
    }
}

// draw tool

void PageView::setDrawToolActive(bool active)
{
    if (!active)
        commitStrokes();
    else
        clearSelection();
    m_drawTool = active;
    m_drawing = false;
    if (active)
        viewport()->setCursor(Qt::CrossCursor);
    else if (!m_textTool)
        viewport()->setCursor(Qt::ArrowCursor);
    viewport()->update();
}

void PageView::setRedactionToolActive(bool active)
{
    if (m_redactionTool == active)
        return;

    m_redactionTool = active;
    m_redactionDrawing = false;
    m_redactionPage = -1;
    m_redactionPreview = QRectF();
    m_pressedLinkPage = -1;
    m_pressedLinkUrl = QUrl();
    m_pressedLinkDestinationPage = -1;
    m_pressedLinkLocation = QPointF();
    if (active)
        clearSelection();
    viewport()->setCursor(active ? Qt::CrossCursor
                                 : (m_textTool ? Qt::IBeamCursor : Qt::ArrowCursor));
    viewport()->update();
    emit redactionToolChanged(active);
}

void PageView::setSignatureToolActive(bool active)
{
    if (m_signatureTool == active)
        return;

    m_signatureTool = active;
    m_signatureDrawing = false;
    m_signaturePage = -1;
    m_signaturePreview = QRectF();
    if (active) {
        setTextToolActive(false);
        setDrawToolActive(false);
        setRedactionToolActive(false);
        cancelImagePlacement();
        clearSelection();
    }
    viewport()->setCursor(active ? Qt::CrossCursor
                                 : (m_textTool ? Qt::IBeamCursor : Qt::ArrowCursor));
    viewport()->update();
    emit signatureToolChanged(active);
}

void PageView::setFormFieldToolActive(bool active)
{
    if (m_formFieldTool == active)
        return;
    m_formFieldTool = active;
    m_signatureDrawing = false;
    m_signaturePage = -1;
    m_signaturePreview = QRectF();
    if (active) {
        cancelImagePlacement();
        clearSelection();
        clearSelectedTextAnnotation();
        clearSelectedImageStamp();
        m_pressedLinkPage = -1;
        m_pressedLinkUrl = QUrl();
        m_pressedLinkDestinationPage = -1;
        m_pressedLinkLocation = QPointF();
        setHoveredLink(QUrl());
        setFocus();
    } else {
        clearSelectedFormField();
    }
    viewport()->setCursor(active && m_formFieldMode != FormFieldMode::Select ? Qt::CrossCursor
                                 : (m_textTool ? Qt::IBeamCursor : Qt::ArrowCursor));
    viewport()->update();
    emit formFieldToolChanged(active);
}

void PageView::setFormFieldMode(FormFieldMode mode)
{
    m_formFieldMode = mode;
    m_signatureDrawing = false;
    m_signaturePage = -1;
    m_signaturePreview = QRectF();
    if (mode != FormFieldMode::Select)
        clearSelectedFormField();
    if (m_formFieldTool) {
        viewport()->setCursor(mode == FormFieldMode::Select ? Qt::ArrowCursor : Qt::CrossCursor);
        setFocus();
    }
    viewport()->update();
}

void PageView::setSignatureFieldTarget(int page, int widgetIndex)
{
    m_signatureFieldTargetPage = page;
    m_signatureFieldTargetIndex = widgetIndex;
    viewport()->update();
}

void PageView::clearSelectedFormField()
{
    const bool selected = m_selectedFormPage >= 0;
    m_selectedFormPage = -1;
    m_selectedFormField = FormField();
    m_additionalFormSelections.clear();
    m_formMoving = false;
    m_formResizeCorner = -1;
    if (selected)
        emit formFieldSelectionChanged(false);
    viewport()->update();
}

QVector<PageView::FormFieldSelection> PageView::selectedFormFields() const
{
    QVector<FormFieldSelection> result;
    if (m_selectedFormPage >= 0)
        result.append({m_selectedFormPage, m_selectedFormField});
    result += m_additionalFormSelections;
    return result;
}

void PageView::selectFormField(int page, const QString &name, const QString &radioValue)
{
    for (const FormFieldOverlay &overlay : std::as_const(m_formFieldOverlays)) {
        if (overlay.page == page && overlay.field.name == name
            && (radioValue.isEmpty() || overlay.field.radioValue == radioValue)) {
            m_selectedFormPage = page;
            m_selectedFormField = overlay.field;
            m_additionalFormSelections.clear();
            emit formFieldSelectionChanged(true);
            viewport()->update();
            return;
        }
    }
    clearSelectedFormField();
}

bool PageView::selectFormFieldAt(int page, const QPointF &point)
{
    for (auto it = m_formFieldOverlays.crbegin(); it != m_formFieldOverlays.crend(); ++it) {
        if (it->page == page
            && selectableFormField(it->field)
            && it->field.editBounds.contains(point)) {
            m_selectedFormPage = page;
            m_selectedFormField = it->field;
            m_additionalFormSelections.clear();
            emit formFieldSelectionChanged(true);
            viewport()->update();
            return true;
        }
    }
    clearSelectedFormField();
    return false;
}

void PageView::deleteSelectedFormField()
{
    if (!m_formFieldTool || m_selectedFormPage < 0)
        return;
    if (!m_additionalFormSelections.isEmpty()) {
        emit formFieldsDeleteRequested();
        return;
    }
    const int page = m_selectedFormPage;
    const int widgetIndex = m_selectedFormField.widgetIndex;
    clearSelectedFormField();
    emit formFieldDeleteRequested(page, widgetIndex);
}

QRectF PageView::selectedFormFieldViewportBounds() const
{
    if (m_selectedFormPage < 0 || m_selectedFormPage >= m_pageRects.size())
        return {};
    return pageToViewport(pageRectInViewport(m_selectedFormPage), m_selectedFormField.editBounds);
}

int PageView::formFieldResizeHandleAt(const QPoint &pos) const
{
    const QRectF bounds = selectedFormFieldViewportBounds();
    if (bounds.isEmpty())
        return -1;
    const QPointF corners[] = {
        bounds.topLeft(), bounds.topRight(), bounds.bottomLeft(), bounds.bottomRight()
    };
    const qreal radius = qMin(7.0, qMax(2.0, qMin(bounds.width(), bounds.height()) / 4.0));
    for (int i = 0; i < 4; ++i) {
        if (QRectF(corners[i] - QPointF(radius, radius),
                   QSizeF(radius * 2, radius * 2)).contains(pos))
            return i;
    }
    return -1;
}

void PageView::clearRedactionAreas()
{
    m_redactionHighlight = -1;
    if (m_redactionAreas.isEmpty())
        return;
    m_redactionAreas.clear();
    viewport()->update();
    emit redactionAreasChanged(0);
}

void PageView::removeRedactionArea(int index)
{
    if (index < 0 || index >= m_redactionAreas.size())
        return;
    m_redactionAreas.removeAt(index);
    m_redactionHighlight = -1;
    viewport()->update();
    emit redactionAreasChanged(m_redactionAreas.size());
}

void PageView::setHighlightedRedactionArea(int index)
{
    if (index < 0 || index >= m_redactionAreas.size())
        index = -1;
    if (m_redactionHighlight == index)
        return;
    m_redactionHighlight = index;
    viewport()->update();
}

void PageView::setEraserActive(bool active)
{
    m_eraserActive = active;
    m_erasing = false;
    m_erasePoints.clear();
    m_erasePreviewStrokes.clear();
    m_erasePage = -1;
    viewport()->setCursor(m_drawTool ? Qt::CrossCursor : Qt::ArrowCursor);
    viewport()->update();
}

void PageView::setInkStrokeHandler(
    const std::function<bool(int, QVector<Stroke> *)> &handler)
{
    m_inkStrokeHandler = handler;
}

void PageView::updateErasePreview(const QPointF &start, const QPointF &end,
                                  QRectF &changedBounds)
{
    const QRectF eraserBounds = QRectF(start, end).normalized();
    const double eraserRadius = m_drawStyle.widthPoints / 2.0;
    for (ErasePreviewStroke &preview : m_erasePreviewStrokes) {
        if (preview.erased)
            continue;
        const double hitRadius = eraserRadius + preview.stroke.style.widthPoints / 2.0;
        if (!preview.bounds.intersects(
                eraserBounds.adjusted(-hitRadius, -hitRadius, hitRadius, hitRadius)))
            continue;

        const double hitRadiusSquared = hitRadius * hitRadius;
        const QVector<QPointF> &points = preview.stroke.points;
        if (points.size() == 1) {
            preview.erased = pointSegmentDistanceSquared(
                points.first(), start, end) <= hitRadiusSquared;
        } else {
            for (int i = 1; i < points.size(); ++i) {
                if (segmentDistanceSquared(start, end, points.at(i - 1), points.at(i))
                    <= hitRadiusSquared) {
                    preview.erased = true;
                    break;
                }
            }
        }
        if (preview.erased) {
            changedBounds = changedBounds.isNull()
                                ? preview.bounds
                                : changedBounds.united(preview.bounds);
        }
    }
}

QRect PageView::erasePreviewViewportRect(const QRectF &bounds) const
{
    if (m_erasePage < 0 || m_erasePage >= m_pageRects.size() || bounds.isNull())
        return {};

    const QRect pageRect = pageRectInViewport(m_erasePage);
    return QRectF(pageRect.topLeft()
                      + QPointF(bounds.x() * m_scale, bounds.y() * m_scale),
                  QSizeF(bounds.width() * m_scale, bounds.height() * m_scale))
        .adjusted(-2, -2, 2, 2).toAlignedRect().intersected(pageRect);
}

void PageView::setDrawStyle(const DrawStyle &style)
{
    m_drawStyle = style;
}

bool PageView::undoLastStroke()
{
    if (m_strokes.isEmpty())
        return false;
    m_strokes.removeLast();
    viewport()->update();
    emit pendingStrokesChanged();
    emit pendingChangesChanged();
    return true;
}

void PageView::commitStrokes()
{
    if (m_strokes.isEmpty())
        return;
    const QVector<Stroke> strokes = m_strokes;
    preserveCommittedStrokes(strokes);
    m_strokes.clear();
    viewport()->update();
    emit pendingStrokesChanged();
    emit pendingChangesChanged();
    emit strokesPlaced(strokes);
}

void PageView::preserveCommittedStrokes(const QVector<Stroke> &strokes)
{
    m_pendingCommittedStrokes += strokes;
    viewport()->update();
}

void PageView::preserveErasedStrokes(int page, const QVector<Stroke> &strokes)
{
    if (strokes.isEmpty())
        return;
    m_pendingErasedPage = page;
    m_pendingErasedStrokes = strokes;
    viewport()->update();
}

void PageView::preserveTextAnnotationChange(int page, const QRectF &oldBounds,
                                            const QRectF &newBounds,
                                            const PdfEditor::TextBoxContent &content)
{
    m_pendingTextAnnotationPreview = { page, oldBounds, newBounds, content };
    viewport()->update();
}

// image placement

void PageView::beginImagePlacement(const QImage &image)
{
    finishImage(false);
    if (image.isNull())
        return;
    clearSelectedImageStamp();
    clearSelectedTextAnnotation();
    clearSelection();
    m_pendingImage = image;
    m_imageAwaiting = true;
    viewport()->setCursor(Qt::CrossCursor);
    setFocus();
    emit imagePlacementStateChanged(true, false);
}

void PageView::setImageCropMode(bool active)
{
    if (!m_imageActive || m_imageCropping == active)
        return;

    m_imageCropping = active;
    m_imageCropDragging = false;
    m_imageCropRect = active ? m_imageRect : QRectF();
    viewport()->setCursor(active ? Qt::CrossCursor : Qt::SizeAllCursor);
    emit imageCropModeChanged(active);
    viewport()->update();
}

void PageView::cancelImagePlacement()
{
    finishImage(false);
}

void PageView::beginImageStampCrop()
{
    if (m_selectedImagePage < 0 || m_selectedImagePixmap.isNull()
        || m_imageAwaiting || m_imageActive)
        return;

    const int page = m_selectedImagePage;
    const QString id = m_selectedImageId;
    const QRectF bounds = m_selectedImageBounds;

    QImage image = m_selectedImagePixmap.convertToFormat(QImage::Format_ARGB32);
    bool opaque = true;
    for (int y = 0; y < image.height() && opaque; ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            if (qAlpha(line[x]) < 250) {
                opaque = false;
                break;
            }
        }
    }
    if (opaque)
        image = image.convertToFormat(QImage::Format_RGB32);

    clearSelectedTextAnnotation();
    clearSelectedImageStamp();
    clearSelection();

    m_pendingImage = image;
    m_imagePage = page;
    m_imageRect = bounds;
    m_imageAwaiting = false;
    m_imageActive = true;
    m_imageDrag = ImageDrag::None;
    m_replacedImageId = id;
    m_replacedImageBounds = bounds;
    m_replacedImageKey = m_pendingImage.cacheKey();

    setFocus();
    emit imagePlacementStateChanged(true, true);
    emit pendingChangesChanged();
    setImageCropMode(true);
    viewport()->update();
}

void PageView::finishImage(bool commit)
{
    if (!m_imageAwaiting && !m_imageActive)
        return;

    const bool wasActive = m_imageActive;
    const bool wasCropping = m_imageCropping;
    const QImage image = m_pendingImage;
    const int page = m_imagePage;
    const QRectF box = m_imageRect;

    const QString replacedId = m_replacedImageId;
    const QRectF replacedBounds = m_replacedImageBounds;
    const bool unchanged = !replacedId.isEmpty() && box == replacedBounds
                           && image.cacheKey() == m_replacedImageKey;
    m_replacedImageId.clear();
    m_replacedImageBounds = QRectF();
    m_replacedImageKey = 0;

    m_imageAwaiting = false;
    m_imageActive = false;
    m_imageCropping = false;
    m_imageCropDragging = false;
    m_imageCropRect = QRectF();
    m_imageDrag = ImageDrag::None;
    m_pendingImage = QImage();
    viewport()->setCursor(Qt::ArrowCursor);
    viewport()->update();

    if (commit && wasActive) {
        if (replacedId.isEmpty()) {
            emit imagePlaced(page, box, image);
        } else if (!unchanged) {
            m_pendingImageStampPreview = { page, replacedBounds, box, image };
            emit imageStampReplaced(page, replacedId, box, image);
        }
    }
    emit imagePlacementStateChanged(false, false);
    if (wasCropping)
        emit imageCropModeChanged(false);
    emit pendingChangesChanged();
}

QRectF PageView::imagePixelRect() const
{
    const QRect page = pageRectInViewport(m_imagePage);
    return QRectF(page.x() + m_imageRect.x() * m_scale, page.y() + m_imageRect.y() * m_scale,
                  m_imageRect.width() * m_scale, m_imageRect.height() * m_scale);
}

void PageView::updateImageCropRect(const QPoint &viewportPos)
{
    const QRect page = pageRectInViewport(m_imagePage);
    const QPointF imagePoint((viewportPos.x() - page.x()) / m_scale,
                             (viewportPos.y() - page.y()) / m_scale);
    const QPointF end(qBound(m_imageRect.left(), imagePoint.x(), m_imageRect.right()),
                      qBound(m_imageRect.top(), imagePoint.y(), m_imageRect.bottom()));
    m_imageCropRect = QRectF(m_imageCropAnchor, end).normalized().intersected(m_imageRect);
    viewport()->update();
}

QRectF PageView::imageCropPixelRect() const
{
    const QRect page = pageRectInViewport(m_imagePage);
    const QRectF crop = m_imageCropRect.isEmpty() ? m_imageRect : m_imageCropRect;
    return QRectF(page.x() + crop.x() * m_scale, page.y() + crop.y() * m_scale,
                  crop.width() * m_scale, crop.height() * m_scale);
}

int PageView::imageCropHandleAt(const QPoint &viewportPos) const
{
    const QRectF rect = imageCropPixelRect();
    const QPointF corners[] = {
        rect.topLeft(), rect.topRight(), rect.bottomLeft(), rect.bottomRight()
    };
    for (int i = 0; i < 4; ++i) {
        if (QLineF(corners[i], QPointF(viewportPos)).length() <= 12.0)
            return i;
    }
    return -1;
}

void PageView::applyImageCrop()
{
    if (m_imageCropRect.width() < 3.0 || m_imageCropRect.height() < 3.0) {
        m_imageCropRect = QRectF();
        viewport()->update();
        return;
    }

    const QRectF selected = m_imageCropRect.intersected(m_imageRect);
    if (selected.width() < 3.0 || selected.height() < 3.0) {
        m_imageCropRect = m_imageRect;
        viewport()->update();
        return;
    }
    const double left = (selected.left() - m_imageRect.left()) / m_imageRect.width();
    const double top = (selected.top() - m_imageRect.top()) / m_imageRect.height();
    const double right = (selected.right() - m_imageRect.left()) / m_imageRect.width();
    const double bottom = (selected.bottom() - m_imageRect.top()) / m_imageRect.height();

    const int sourceWidth = m_pendingImage.width();
    const int sourceHeight = m_pendingImage.height();
    const int x = qBound(0, qFloor(left * sourceWidth), sourceWidth - 1);
    const int y = qBound(0, qFloor(top * sourceHeight), sourceHeight - 1);
    const int cropRight = qBound(x + 1, qCeil(right * sourceWidth), sourceWidth);
    const int cropBottom = qBound(y + 1, qCeil(bottom * sourceHeight), sourceHeight);
    const QRect sourceCrop(x, y, cropRight - x, cropBottom - y);
    const QRectF oldPageRect = m_imageRect;
    const QImage cropped = m_pendingImage.copy(sourceCrop);
    if (cropped.isNull())
        return;

    m_imageRect = QRectF(oldPageRect.left() + left * oldPageRect.width(),
                         oldPageRect.top() + top * oldPageRect.height(),
                         (right - left) * oldPageRect.width(),
                         (bottom - top) * oldPageRect.height());
    m_pendingImage = cropped;
    m_imageCropRect = m_imageRect;
    viewport()->setCursor(Qt::CrossCursor);
    emit pendingChangesChanged();
    viewport()->update();
}

int PageView::imageHandleAt(const QPoint &viewportPos) const
{
    if (m_imagePage < 0 || m_imagePage >= m_pageRects.size())
        return -1;
    const QRectF r = imagePixelRect();
    const QPointF corners[4] = { r.topLeft(), r.topRight(), r.bottomLeft(), r.bottomRight() };
    for (int i = 0; i < 4; ++i) {
        if (QLineF(corners[i], QPointF(viewportPos)).length() <= 12.0)
            return i;
    }
    return -1;
}

void PageView::updateImageCursor(const QPoint &viewportPos)
{
    const int handle = m_imageCropping
                           ? imageCropHandleAt(viewportPos) : imageHandleAt(viewportPos);
    if (handle == 0 || handle == 3)
        viewport()->setCursor(Qt::SizeFDiagCursor);
    else if (handle == 1 || handle == 2)
        viewport()->setCursor(Qt::SizeBDiagCursor);
    else if (imagePixelRect().contains(QPointF(viewportPos)))
        viewport()->setCursor(Qt::SizeAllCursor);
    else
        viewport()->setCursor(Qt::ArrowCursor);
}

void PageView::drawImagePlacement(QPainter &painter, const QRect &pageRect)
{
    const QRectF px(pageRect.x() + m_imageRect.x() * m_scale,
                    pageRect.y() + m_imageRect.y() * m_scale,
                    m_imageRect.width() * m_scale, m_imageRect.height() * m_scale);

    painter.save();
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter.drawImage(px, m_pendingImage);

    if (m_imageCropping) {
        const QRectF cropRect = imageCropPixelRect();
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(0, 0, 0, 125));
        painter.drawRect(QRectF(px.left(), px.top(), px.width(), cropRect.top() - px.top()));
        painter.drawRect(QRectF(px.left(), cropRect.bottom(),
                                px.width(), px.bottom() - cropRect.bottom()));
        painter.drawRect(QRectF(px.left(), cropRect.top(),
                                cropRect.left() - px.left(), cropRect.height()));
        painter.drawRect(QRectF(cropRect.right(), cropRect.top(),
                                px.right() - cropRect.right(), cropRect.height()));
        painter.setPen(QPen(Qt::white, 2, Qt::DashLine));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(cropRect);
        painter.setPen(QPen(QColor(0, 102, 204), 1));
        painter.setBrush(Qt::white);
        const QPointF cropCorners[] = {
            cropRect.topLeft(), cropRect.topRight(),
            cropRect.bottomLeft(), cropRect.bottomRight()
        };
        for (const QPointF &corner : cropCorners)
            painter.drawRect(QRectF(corner.x() - 5, corner.y() - 5, 10, 10));
    }

    if (m_imageCropping) {
        painter.restore();
        return;
    }

    painter.setPen(QPen(QColor(0, 102, 204), 2, Qt::DashLine));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(px);
    painter.setPen(QPen(QColor(0, 102, 204), 1));
    painter.setBrush(Qt::white);
    const QPointF corners[4] = { px.topLeft(), px.topRight(), px.bottomLeft(), px.bottomRight() };
    for (const QPointF &c : corners)
        painter.drawRect(QRectF(c.x() - 5, c.y() - 5, 10, 10));
    painter.restore();
}

// text tool

void PageView::setTextToolActive(bool active)
{
    if (!active) {
        finishEditor(true);
    } else {
        clearSelection();
        clearSelectedTextAnnotation();
    }
    m_textTool = active;
    m_dragging = false;
    m_dragRect = QRect();
    if (active)
        viewport()->setCursor(Qt::IBeamCursor);
    else if (!m_drawTool)
        viewport()->setCursor(Qt::ArrowCursor);
    viewport()->update();
}

void PageView::setTextStyle(const TextStyle &style)
{
    m_style = style;
}

bool PageView::applyTextFormatChange(const TextStyle &style, TextProperty property)
{
    if (m_editor) {
        applyEditorProperty(style, property);
        return true;
    }
    if (!canRestyleSelectedTextAnnotation())
        return false;
    applySelectedTextAnnotationProperty(style, property);
    return true;
}

bool PageView::canRestyleSelectedTextAnnotation() const
{
    return m_selectedTextAnnotationPage >= 0 && !m_editor && !m_movingTextAnnotation
           && !m_resizingTextAnnotation && !m_textTool && !m_drawTool && !m_redactionTool
           && !m_signatureTool && !m_formFieldTool && !m_reconstruction->isActive();
}

void PageView::applySelectedTextAnnotationProperty(const TextStyle &style,
                                                   TextProperty property)
{
    PdfEditor::TextBoxContent content = m_selectedTextAnnotationContent;
    for (PdfEditor::TextBoxRun &run : content.runs)
        applyPropertyToRun(run, style, property);
    if (property == TextProperty::Alignment)
        content.alignment = AnnotationFonts::alignmentCode(style.alignment);
    if (content.sameAs(m_selectedTextAnnotationContent))
        return;

    const int page = m_selectedTextAnnotationPage;
    const int annotationId = m_selectedTextAnnotationId;
    const QString text = m_selectedTextAnnotationContents;
    QTimer::singleShot(0, this, [this, page, annotationId, text, content]() {
        if (m_selectedTextAnnotationPage != page
            || m_selectedTextAnnotationId != annotationId
            || m_selectedTextAnnotationContents != text
            || content.sameAs(m_selectedTextAnnotationContent))
            return;
        emit textAnnotationEdited(page, annotationId, text, content);
    });
}

void PageView::setFormFieldHandler(
    const std::function<bool(int, const QPointF &, FormField *)> &handler)
{
    m_formFieldHandler = handler;
}

void PageView::setFormFieldValueHandler(
    const std::function<bool(int, int, const QString &)> &handler)
{
    m_formFieldValueHandler = handler;
}

void PageView::setListBoxValueHandler(
    const std::function<bool(int, int, const QStringList &)> &handler)
{
    m_listBoxValueHandler = handler;
}

void PageView::setTextAnnotationHandler(
    const std::function<bool(int, const QPointF &, int *, QRectF *,
                             PdfEditor::TextBoxContent *)> &handler)
{
    m_textAnnotationHandler = handler;
}

void PageView::setImageStampHandler(
    const std::function<bool(int, const QPointF &, PdfEditor::ImageStamp *)> &handler)
{
    m_imageStampHandler = handler;
}

void PageView::editTextAnnotationInline(int page, int annotationId, const QString &text)
{
    Q_UNUSED(text);
    if (m_selectedTextAnnotationPage != page
        || m_selectedTextAnnotationId != annotationId)
        return;

    const PdfEditor::TextBoxContent content = m_selectedTextAnnotationContent;
    startAnnotationEditor(page, annotationId, m_selectedTextAnnotationBounds, content);
}

void PageView::refreshSelectedTextAnnotation()
{
    if (m_selectedTextAnnotationPage < 0)
        return;

    int annotationId = 0;
    QRectF bounds;
    PdfEditor::TextBoxContent content;
    const QPointF center = m_selectedTextAnnotationBounds.center();
    if (m_textAnnotationHandler
        && m_textAnnotationHandler(m_selectedTextAnnotationPage, center,
                                   &annotationId, &bounds, &content)) {
        selectTextAnnotation(m_selectedTextAnnotationPage, annotationId, bounds, content);
    } else {
        clearSelectedTextAnnotation();
    }
}

void PageView::deleteSelectedTextAnnotation()
{
    if (m_selectedTextAnnotationPage < 0)
        return;

    if (m_editor && m_editingTextAnnotation)
        finishEditor(false);

    const int page = m_selectedTextAnnotationPage;
    const int annotationId = m_selectedTextAnnotationId;
    const QString text = m_selectedTextAnnotationContents;
    clearSelectedTextAnnotation();
    emit textAnnotationDeleteRequested(page, annotationId, text);
}

void PageView::deleteSelectedImageStamp()
{
    if (m_selectedImagePage < 0)
        return;

    const int page = m_selectedImagePage;
    const QString id = m_selectedImageId;
    m_pendingImageStampPreview = {
        page, m_selectedImageBounds, QRectF(), m_selectedImagePixmap
    };
    clearSelectedImageStamp();
    emit imageStampDeleteRequested(page, id);
}

void PageView::selectImageStamp(int page, const PdfEditor::ImageStamp &stamp)
{
    const bool wasSelected = m_selectedImagePage >= 0;
    m_selectedImagePage = page;
    m_selectedImageId = stamp.id;
    m_selectedImageBounds = stamp.bounds;
    m_imageStampOriginalBounds = stamp.bounds;
    m_selectedImagePixmap = stamp.image;
    if (!wasSelected)
        emit imageStampSelectionChanged(true);
    viewport()->update();
}

void PageView::clearSelectedImageStamp()
{
    if (m_selectedImagePage < 0)
        return;
    m_selectedImagePage = -1;
    m_selectedImageId.clear();
    m_selectedImageBounds = QRectF();
    m_imageStampOriginalBounds = QRectF();
    m_selectedImagePixmap = QImage();
    m_movingImageStamp = false;
    m_resizingImageStamp = false;
    m_imageStampResizeCorner = -1;
    emit imageStampSelectionChanged(false);
    viewport()->update();
}

void PageView::selectTextAnnotation(int page, int annotationId, const QRectF &bounds,
                                    const PdfEditor::TextBoxContent &content)
{
    const bool wasSelected = m_selectedTextAnnotationPage >= 0;
    m_selectedTextAnnotationPage = page;
    m_selectedTextAnnotationId = annotationId;
    m_selectedTextAnnotationBounds = bounds;
    m_selectedTextAnnotationContent = content;
    m_selectedTextAnnotationContents = content.plainText();
    if (!wasSelected)
        emit textAnnotationSelectionChanged(true);
    emit selectedTextAnnotationStyleChanged(displayStyle(content));
    viewport()->update();
}

void PageView::clearSelectedTextAnnotation()
{
    if (m_selectedTextAnnotationPage < 0)
        return;
    m_selectedTextAnnotationPage = -1;
    m_selectedTextAnnotationId = 0;
    m_selectedTextAnnotationBounds = QRectF();
    m_selectedTextAnnotationContents.clear();
    m_selectedTextAnnotationContent = PdfEditor::TextBoxContent();
    emit textAnnotationSelectionChanged(false);
    viewport()->update();
}

QRectF PageView::selectedTextAnnotationViewportBounds() const
{
    if (m_selectedTextAnnotationPage < 0
        || m_selectedTextAnnotationPage >= m_pageRects.size())
        return {};
    const QRect page = pageRectInViewport(m_selectedTextAnnotationPage);
    return QRectF(page.x() + m_selectedTextAnnotationBounds.x() * m_scale,
                  page.y() + m_selectedTextAnnotationBounds.y() * m_scale,
                  m_selectedTextAnnotationBounds.width() * m_scale,
                  m_selectedTextAnnotationBounds.height() * m_scale);
}

QRectF PageView::selectedImageViewportBounds() const
{
    if (m_selectedImagePage < 0 || m_selectedImagePage >= m_pageRects.size())
        return {};
    const QRect page = pageRectInViewport(m_selectedImagePage);
    return QRectF(page.x() + m_selectedImageBounds.x() * m_scale,
                  page.y() + m_selectedImageBounds.y() * m_scale,
                  m_selectedImageBounds.width() * m_scale,
                  m_selectedImageBounds.height() * m_scale);
}

int PageView::imageStampResizeHandleAt(const QPoint &pos) const
{
    const QRectF bounds = selectedImageViewportBounds();
    if (bounds.isEmpty())
        return -1;
    const QPointF corners[] = {
        bounds.topLeft(), bounds.topRight(), bounds.bottomLeft(), bounds.bottomRight()
    };
    for (int i = 0; i < 4; ++i) {
        if (QRectF(corners[i] - QPointF(7, 7), QSizeF(14, 14)).contains(pos))
            return i;
    }
    return -1;
}

int PageView::textAnnotationResizeHandleAt(const QPoint &pos) const
{
    const QRectF bounds = selectedTextAnnotationViewportBounds();
    if (bounds.isEmpty())
        return -1;
    const QPointF corners[] = {
        bounds.topLeft(), bounds.topRight(), bounds.bottomLeft(), bounds.bottomRight()
    };
    for (int i = 0; i < 4; ++i) {
        if (QRectF(corners[i] - QPointF(7, 7), QSizeF(14, 14)).contains(pos))
            return i;
    }
    return -1;
}

void PageView::setFormFields(int page, const QVector<FormField> &fields)
{
    bool selectionChanged = false;
    for (int i = m_additionalFormSelections.size() - 1; i >= 0; --i) {
        FormFieldSelection &selection = m_additionalFormSelections[i];
        if (selection.page != page)
            continue;
        bool found = false;
        for (const FormField &field : fields) {
            if (field.widgetIndex == selection.field.widgetIndex
                && field.name == selection.field.name && field.type == selection.field.type) {
                selection.field = field;
                found = true;
                break;
            }
        }
        if (!found) {
            m_additionalFormSelections.removeAt(i);
            selectionChanged = true;
        }
    }
    if (m_selectedFormPage == page) {
        bool found = false;
        for (const FormField &field : fields) {
            if (field.widgetIndex == m_selectedFormField.widgetIndex
                && field.name == m_selectedFormField.name && field.type == m_selectedFormField.type) {
                m_selectedFormField = field;
                found = true;
                break;
            }
        }
        if (!found) {
            if (m_additionalFormSelections.isEmpty()) {
                clearSelectedFormField();
            } else {
                const FormFieldSelection next = m_additionalFormSelections.takeFirst();
                m_selectedFormPage = next.page;
                m_selectedFormField = next.field;
                selectionChanged = true;
            }
        }
    }
    for (int i = m_formFieldOverlays.size() - 1; i >= 0; --i) {
        if (m_formFieldOverlays.at(i).page == page)
            m_formFieldOverlays.removeAt(i);
    }
    for (const FormField &field : fields) {
        FormFieldOverlay overlay;
        overlay.page = page;
        overlay.field = field;
        switch (field.type) {
        case FormField::Type::Text:
        case FormField::Type::CheckBox:
        case FormField::Type::RadioButton:
        case FormField::Type::ComboBox:
        case FormField::Type::ListBox:
        case FormField::Type::Signature:
            m_formFieldOverlays.append(overlay);
            break;
        case FormField::Type::None:
            break;
        }
    }
    if (selectionChanged)
        emit formFieldSelectionChanged(m_selectedFormPage >= 0);
    viewport()->update();
}

void PageView::clearFormFieldOverlays()
{
    clearSelectedFormField();
    if (m_formFieldOverlays.isEmpty())
        return;
    m_formFieldOverlays.clear();
    viewport()->update();
}

bool PageView::hasPendingChanges() const
{
    if (m_reconstruction->hasPendingEdit())
        return true;
    if (!m_strokes.isEmpty() || m_drawing || m_erasing || m_imageActive)
        return true;
    if (m_editor) {
        const QString text = m_editor->toPlainText();
        if (m_editingTextAnnotation)
            return !editorContent().sameAs(m_editingTextAnnotationOriginalContent)
                   || m_editorBox != m_editorOriginalBox;
        return !text.trimmed().isEmpty();
    }
    return m_formEditor && (m_formListEditor
        ? formEditorListValues() != m_formEditorInitialValues
        : formEditorValue() != m_formEditorInitialValue);
}

// mouse

void PageView::mousePressEvent(QMouseEvent *event)
{
    if (m_loading || m_interactionBlocked) {
        event->accept();
        return;
    }

    const QPoint pos = event->position().toPoint();

    if (m_reconstruction->handleMousePress(event))
        return;

    if (m_formEditor) {
        finishFormEditor(true);
        if (m_interactionBlocked || m_formEditor) {
            event->accept();
            return;
        }
    }

    if (m_editor) {
        finishEditor(true);
        return;
    }

    if (m_redactionTool) {
        if (event->button() == Qt::LeftButton) {
            const int page = pageAtViewportPoint(pos);
            if (page >= 0) {
                m_redactionPage = page;
                m_redactionStart = pagePointFor(page, pos);
                m_redactionPreview = QRectF(m_redactionStart, QSizeF());
                m_redactionDrawing = true;
                viewport()->update();
            }
        }
        event->accept();
        return;
    }

    if (m_formFieldTool && m_formFieldMode == FormFieldMode::Select) {
        if (event->button() == Qt::LeftButton) {
            setFocus();
            if (event->modifiers() & Qt::ShiftModifier) {
                const int page = pageAtViewportPoint(pos);
                if (page >= 0) {
                    const QPointF point = pagePointFor(page, pos);
                    for (auto it = m_formFieldOverlays.crbegin(); it != m_formFieldOverlays.crend(); ++it) {
                        if (it->page != page || !selectableFormField(it->field)
                            || !it->field.editBounds.contains(point))
                            continue;
                        if (m_selectedFormPage == page
                            && m_selectedFormField.widgetIndex == it->field.widgetIndex) {
                            if (m_additionalFormSelections.isEmpty()) {
                                clearSelectedFormField();
                                return;
                            }
                            const FormFieldSelection next = m_additionalFormSelections.takeFirst();
                            m_selectedFormPage = next.page;
                            m_selectedFormField = next.field;
                        } else {
                            int existing = -1;
                            for (int i = 0; i < m_additionalFormSelections.size(); ++i) {
                                const FormFieldSelection &selected = m_additionalFormSelections[i];
                                if (selected.page == page && selected.field.widgetIndex == it->field.widgetIndex) {
                                    existing = i;
                                    break;
                                }
                            }
                            if (existing >= 0)
                                m_additionalFormSelections.removeAt(existing);
                            else if (m_selectedFormPage < 0) {
                                m_selectedFormPage = page;
                                m_selectedFormField = it->field;
                            } else {
                                m_additionalFormSelections.append({page, it->field});
                            }
                        }
                        emit formFieldSelectionChanged(true);
                        viewport()->update();
                        break;
                    }
                }
                event->accept();
                return;
            }
            if (!m_additionalFormSelections.isEmpty()) {
                clearSelectedFormField();
                const int page = pageAtViewportPoint(pos);
                if (page >= 0)
                    selectFormFieldAt(page, pagePointFor(page, pos));
                event->accept();
                return;
            }
            const int corner = formFieldResizeHandleAt(pos);
            if (corner >= 0) {
                m_formResizeCorner = corner;
                m_formOriginalBounds = m_selectedFormField.editBounds;
            } else if (m_selectedFormPage >= 0
                       && selectedFormFieldViewportBounds().contains(pos)) {
                m_formMoving = true;
                m_formOriginalBounds = m_selectedFormField.editBounds;
                m_formMoveStart = pagePointFor(m_selectedFormPage, pos);
            } else {
                clearSelectedFormField();
                const int page = pageAtViewportPoint(pos);
                if (page >= 0) {
                    const QPointF point = pagePointFor(page, pos);
                    if (selectFormFieldAt(page, point)) {
                        m_formMoving = true;
                        m_formOriginalBounds = m_selectedFormField.editBounds;
                        m_formMoveStart = point;
                    }
                }
            }
        }
        event->accept();
        return;
    }

    if (m_signatureTool || m_formFieldTool) {
        if (event->button() == Qt::LeftButton) {
            const int page = pageAtViewportPoint(pos);
            if (page >= 0) {
                m_signaturePage = page;
                m_signatureStart = pagePointFor(page, pos);
                m_formPressViewport = pos;
                m_signaturePreview = QRectF(m_signatureStart, QSizeF());
                m_signatureDrawing = true;
                viewport()->update();
            }
        }
        event->accept();
        return;
    }

    if (m_imageActive) {
        if (event->button() != Qt::LeftButton)
            return;
        if (m_imageCropping) {
            const int handle = imageCropHandleAt(pos);
            if (handle >= 0) {
                m_imageCropDragging = true;
                switch (handle) {
                case 0: m_imageCropAnchor = m_imageCropRect.bottomRight(); break;
                case 1: m_imageCropAnchor = m_imageCropRect.bottomLeft(); break;
                case 2: m_imageCropAnchor = m_imageCropRect.topRight(); break;
                default: m_imageCropAnchor = m_imageCropRect.topLeft(); break;
                }
            } else {
                m_imageDrag = ImageDrag::Move;
                m_imageGrab = pagePointFor(m_imagePage, pos) - m_imageRect.topLeft();
            }
            return;
        }
        const int handle = imageHandleAt(pos);
        if (handle >= 0) {
            m_imageDrag = ImageDrag::Resize;
            m_imageHandle = handle;
            switch (handle) {
            case 0: m_imageAnchor = m_imageRect.bottomRight(); break;
            case 1: m_imageAnchor = m_imageRect.bottomLeft(); break;
            case 2: m_imageAnchor = m_imageRect.topRight(); break;
            default: m_imageAnchor = m_imageRect.topLeft(); break;
            }
            return;
        }
        if (imagePixelRect().contains(QPointF(pos))) {
            m_imageDrag = ImageDrag::Move;
            m_imageGrab = pagePointFor(m_imagePage, pos) - m_imageRect.topLeft();
            return;
        }
        finishImage(true);
        return;
    }

    if (m_imageAwaiting) {
        if (event->button() != Qt::LeftButton)
            return;
        const int page = pageAtViewportPoint(pos);
        if (page < 0)
            return;

        const QSizeF pageSize = m_pageSizes.at(page);
        const double aspect = double(m_pendingImage.width()) / qMax(1, m_pendingImage.height());
        double width = qMax(30.0, qMin(m_pendingImage.width() * 0.75, pageSize.width() * 0.4));
        double height = width / aspect;
        if (height > pageSize.height() * 0.5) {
            height = pageSize.height() * 0.5;
            width = height * aspect;
        }

        const QPointF center = pagePointFor(page, pos);
        QRectF rect(center.x() - width / 2, center.y() - height / 2, width, height);
        rect.moveLeft(qBound(0.0, rect.left(), qMax(0.0, pageSize.width() - width)));
        rect.moveTop(qBound(0.0, rect.top(), qMax(0.0, pageSize.height() - height)));

        m_imagePage = page;
        m_imageRect = rect;
        m_imageAwaiting = false;
        m_imageActive = true;
        emit imagePlacementStateChanged(true, true);
        emit pendingChangesChanged();
        viewport()->update();
        return;
    }

    if (m_textTool && event->button() == Qt::LeftButton) {
        m_dragging = true;
        m_dragStart = pos;
        m_dragRect = QRect();
        return;
    }
    if (m_drawTool && event->button() == Qt::LeftButton) {
        const int page = pageAtViewportPoint(pos);
        if (m_eraserActive) {
            if (page >= 0) {
                m_erasing = true;
                m_erasePage = page;
                m_eraserCursorPos = pos;
                m_erasePoints.clear();
                const QPointF point = pagePointFor(page, pos);
                m_erasePoints << point;
                m_erasePreviewStrokes.clear();
                if (m_inkStrokeHandler) {
                    QVector<Stroke> strokes;
                    if (m_inkStrokeHandler(page, &strokes)) {
                        m_erasePreviewStrokes.reserve(strokes.size());
                        for (Stroke &stroke : strokes) {
                            ErasePreviewStroke preview;
                            preview.stroke = std::move(stroke);
                            if (!preview.stroke.points.isEmpty()) {
                                qreal minX = preview.stroke.points.first().x();
                                qreal maxX = minX;
                                qreal minY = preview.stroke.points.first().y();
                                qreal maxY = minY;
                                for (const QPointF &strokePoint : preview.stroke.points) {
                                    minX = qMin(minX, strokePoint.x());
                                    maxX = qMax(maxX, strokePoint.x());
                                    minY = qMin(minY, strokePoint.y());
                                    maxY = qMax(maxY, strokePoint.y());
                                }
                                preview.bounds.setCoords(minX, minY, maxX, maxY);
                                const double halfWidth =
                                    preview.stroke.style.widthPoints / 2.0;
                                preview.bounds.adjust(-halfWidth, -halfWidth,
                                                      halfWidth, halfWidth);
                            }
                            m_erasePreviewStrokes.append(std::move(preview));
                        }
                    }
                }
                QRectF changedBounds;
                updateErasePreview(point, point, changedBounds);
                const int radius = qMax(
                    4, qRound(m_drawStyle.widthPoints * m_scale / 2.0)) + 2;
                QRect dirtyRect = QRect(pos.x() - radius, pos.y() - radius,
                                        radius * 2, radius * 2);
                if (!changedBounds.isNull())
                    dirtyRect = dirtyRect.united(
                        erasePreviewViewportRect(changedBounds));
                viewport()->update(dirtyRect);
            }
            return;
        }
        if (page >= 0) {
            m_activeStroke = Stroke();
            m_activeStroke.page = page;
            m_activeStroke.style = m_drawStyle;
            m_activeStroke.points << pagePointFor(page, pos);
            m_drawing = true;
            emit pendingChangesChanged();
        }
        return;
    }

    if (event->button() == Qt::LeftButton && !m_textTool && !m_drawTool) {
        setFocus();
        if (m_selectedImagePage >= 0) {
            const int resizeCorner = imageStampResizeHandleAt(pos);
            if (resizeCorner >= 0) {
                m_resizingImageStamp = true;
                m_imageStampResizeCorner = resizeCorner;
                m_imageStampOriginalBounds = m_selectedImageBounds;
                return;
            }
            if (selectedImageViewportBounds().contains(QPointF(pos))) {
                m_movingImageStamp = true;
                m_imageStampMoveStart = pagePointFor(m_selectedImagePage, pos);
                m_imageStampOriginalBounds = m_selectedImageBounds;
                return;
            }
        }
        if (m_selectedTextAnnotationPage >= 0) {
            const int resizeCorner = textAnnotationResizeHandleAt(pos);
            if (resizeCorner >= 0) {
                m_resizingTextAnnotation = true;
                m_textAnnotationResizeCorner = resizeCorner;
                m_textAnnotationResizeOriginalBounds = m_selectedTextAnnotationBounds;
                return;
            }
            if (selectedTextAnnotationViewportBounds().contains(QPointF(pos))) {
                m_movingTextAnnotation = true;
                m_textAnnotationMoveStart = pagePointFor(
                    m_selectedTextAnnotationPage, pos);
                m_textAnnotationResizeOriginalBounds = m_selectedTextAnnotationBounds;
                return;
            }
        }
        const int page = pageAtViewportPoint(pos);
        int annotationId = 0;
        QRectF annotationBounds;
        PdfEditor::TextBoxContent annotationContent;
        if (page >= 0 && m_textAnnotationHandler
            && m_textAnnotationHandler(page, pagePointFor(page, pos),
                                       &annotationId, &annotationBounds,
                                       &annotationContent)) {
            clearSelectedImageStamp();
            selectTextAnnotation(page, annotationId, annotationBounds, annotationContent);
            clearSelection();
            return;
        }
        clearSelectedTextAnnotation();
        PdfEditor::ImageStamp imageStamp;
        if (page >= 0 && m_imageStampHandler
            && m_imageStampHandler(page, pagePointFor(page, pos), &imageStamp)) {
            selectImageStamp(page, imageStamp);
            m_movingImageStamp = true;
            m_imageStampMoveStart = pagePointFor(page, pos);
            m_imageStampOriginalBounds = imageStamp.bounds;
            clearSelection();
            return;
        }
        clearSelectedImageStamp();
        if (page >= 0 && m_formFieldHandler) {
            FormField field;
            if (m_formFieldHandler(page, pagePointFor(page, pos), &field)) {
                clearSelection();
                if (!field.readOnly
                    && (field.type == FormField::Type::Text
                        || field.type == FormField::Type::ComboBox
                        || field.type == FormField::Type::ListBox))
                    startFormEditor(page, field);
                return;
            }
        }
        const PdfEditor::Link link = page >= 0 ? linkAtViewportPoint(pos)
                                               : PdfEditor::Link();
        if (link.isValid()) {
            m_pressedLinkPage = page;
            m_linkPressPos = pos;
            m_pressedLinkUrl = link.url;
            m_pressedLinkDestinationPage = link.page;
            m_pressedLinkLocation = link.location;
            event->accept();
            return;
        }

        const bool extending = page >= 0 && (event->modifiers() & Qt::ShiftModifier)
                               && !m_selection.isEmpty() && m_selStartPage >= 0;
        if (!extending)
            clearSelection();
        if (page >= 0) {
            m_selecting = true;
            m_selMoved = extending;
            m_selPressPos = pos;
            m_lastMouse = pos;
            if (!extending) {
                m_selStartPage = page;
                m_selStartPoint = pagePointFor(page, pos);
            }
            m_selEndPage = page;
            m_selEndPoint = m_selStartPoint;
            if (extending) {
                m_selEndPoint = pagePointFor(page, pos);
                updateSelection();
                viewport()->update();
            }
            m_autoScroll->start();
        }
        return;
    }
    QAbstractScrollArea::mousePressEvent(event);
}

void PageView::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (m_loading || m_interactionBlocked) {
        event->accept();
        return;
    }

    if (!m_textTool && !m_drawTool && event->button() == Qt::LeftButton) {
        const QPoint pos = event->position().toPoint();
        const int page = pageAtViewportPoint(pos);
        int annotationId = 0;
        QRectF bounds;
        PdfEditor::TextBoxContent content;
        if (page >= 0 && m_textAnnotationHandler
            && m_textAnnotationHandler(page, pagePointFor(page, pos),
                                       &annotationId, &bounds, &content)) {
            clearSelectedImageStamp();
            selectTextAnnotation(page, annotationId, bounds, content);
            emit textAnnotationEditRequested(page, annotationId, content.plainText());
            return;
        }
        if (page >= 0) {
            clearSelectedTextAnnotation();
            PdfEditor::ImageStamp stamp;
            if (m_imageStampHandler
                && m_imageStampHandler(page, pagePointFor(page, pos), &stamp)) {
                selectImageStamp(page, stamp);
                return;
            }
            clearSelectedImageStamp();
            selectWordAt(page, pagePointFor(page, pos));
            return;
        }
    }
    QAbstractScrollArea::mouseDoubleClickEvent(event);
}

void PageView::mouseMoveEvent(QMouseEvent *event)
{
    if (m_loading || m_interactionBlocked)
        return;

    const QPoint pos = event->position().toPoint();

    if (m_reconstruction->handleMouseMove(pos))
        return;

    if (m_redactionTool) {
        if (m_redactionDrawing && m_redactionPage >= 0
            && m_redactionPage < m_pageSizes.size()) {
            QPointF end = pagePointFor(m_redactionPage, pos);
            const QSizeF pageSize = m_pageSizes.at(m_redactionPage);
            end.setX(qBound(0.0, end.x(), pageSize.width()));
            end.setY(qBound(0.0, end.y(), pageSize.height()));
            m_redactionPreview = QRectF(m_redactionStart, end).normalized();
            viewport()->update();
        }
        return;
    }
    if (m_formFieldTool && m_formFieldMode == FormFieldMode::Select) {
        if (m_selectedFormPage >= 0 && (m_formMoving || m_formResizeCorner >= 0)) {
            const QPointF point = pagePointFor(m_selectedFormPage, pos);
            const QSizeF size = m_pageSizes.at(m_selectedFormPage);
            QRectF bounds = m_formOriginalBounds;
            if (m_formMoving) {
                const QPointF delta = point - m_formMoveStart;
                bounds.moveLeft(qBound(0.0, bounds.left() + delta.x(),
                                       qMax(0.0, size.width() - bounds.width())));
                bounds.moveTop(qBound(0.0, bounds.top() + delta.y(),
                                      qMax(0.0, size.height() - bounds.height())));
            } else {
                const qreal x = qBound(0.0, point.x(), size.width());
                const qreal y = qBound(0.0, point.y(), size.height());
                if (m_formResizeCorner == 0 || m_formResizeCorner == 2)
                    bounds.setLeft(qMin(x, bounds.right() - 6.0));
                else
                    bounds.setRight(qMax(x, bounds.left() + 6.0));
                if (m_formResizeCorner == 0 || m_formResizeCorner == 1)
                    bounds.setTop(qMin(y, bounds.bottom() - 6.0));
                else
                    bounds.setBottom(qMax(y, bounds.top() + 6.0));
            }
            m_selectedFormField.editBounds = bounds;
            viewport()->update();
        }
        return;
    }
    if (m_signatureTool || m_formFieldTool) {
        if (m_signatureDrawing && m_signaturePage >= 0
            && m_signaturePage < m_pageSizes.size()) {
            QPointF end = pagePointFor(m_signaturePage, pos);
            const QSizeF pageSize = m_pageSizes.at(m_signaturePage);
            end.setX(qBound(0.0, end.x(), pageSize.width()));
            end.setY(qBound(0.0, end.y(), pageSize.height()));
            m_signaturePreview = QRectF(m_signatureStart, end).normalized();
            viewport()->update();
        }
        return;
    }

    const bool pointerBusy = m_resizingTextAnnotation || m_movingTextAnnotation
                             || m_resizingImageStamp || m_movingImageStamp
                             || m_imageActive || (m_drawTool && m_eraserActive)
                             || m_drawing || m_dragging || m_selecting;
    PdfEditor::Link hoveredLink;
    if (!pointerBusy)
        hoveredLink = linkAtViewportPoint(pos);
    setHoveredLink(hoveredLink.url);

    if (m_pressedLinkPage >= 0) {
        if ((pos - m_linkPressPos).manhattanLength() >= QApplication::startDragDistance())
            m_pressedLinkPage = -1;
        else
            return;
    }

    if (m_resizingTextAnnotation) {
        const QPointF point = pagePointFor(m_selectedTextAnnotationPage, pos);
        const QSizeF pageSize = m_pageSizes.at(m_selectedTextAnnotationPage);
        const qreal x = qBound(0.0, point.x(), pageSize.width());
        const qreal y = qBound(0.0, point.y(), pageSize.height());
        QRectF bounds = m_textAnnotationResizeOriginalBounds;
        constexpr qreal minWidth = 20.0;
        constexpr qreal minHeight = 14.0;
        switch (m_textAnnotationResizeCorner) {
        case 0:
            bounds.setLeft(qMin(x, bounds.right() - minWidth));
            bounds.setTop(qMin(y, bounds.bottom() - minHeight));
            break;
        case 1:
            bounds.setRight(qMax(x, bounds.left() + minWidth));
            bounds.setTop(qMin(y, bounds.bottom() - minHeight));
            break;
        case 2:
            bounds.setLeft(qMin(x, bounds.right() - minWidth));
            bounds.setBottom(qMax(y, bounds.top() + minHeight));
            break;
        case 3:
            bounds.setRight(qMax(x, bounds.left() + minWidth));
            bounds.setBottom(qMax(y, bounds.top() + minHeight));
            break;
        default:
            break;
        }
        m_selectedTextAnnotationBounds = bounds;
        viewport()->update();
        return;
    }

    if (m_movingTextAnnotation) {
        const QPointF point = pagePointFor(m_selectedTextAnnotationPage, pos);
        const QSizeF pageSize = m_pageSizes.at(m_selectedTextAnnotationPage);
        const QPointF delta = point - m_textAnnotationMoveStart;
        QRectF bounds = m_textAnnotationResizeOriginalBounds;
        const qreal x = qBound(0.0, bounds.left() + delta.x(),
                               qMax(0.0, pageSize.width() - bounds.width()));
        const qreal y = qBound(0.0, bounds.top() + delta.y(),
                               qMax(0.0, pageSize.height() - bounds.height()));
        bounds.moveTopLeft(QPointF(x, y));
        m_selectedTextAnnotationBounds = bounds;
        viewport()->update();
        return;
    }

    if (m_resizingImageStamp) {
        const QPointF point = pagePointFor(m_selectedImagePage, pos);
        const QSizeF pageSize = m_pageSizes.at(m_selectedImagePage);
        const QRectF original = m_imageStampOriginalBounds;
        const bool right = m_imageStampResizeCorner == 1
                           || m_imageStampResizeCorner == 3;
        const bool down = m_imageStampResizeCorner == 2
                          || m_imageStampResizeCorner == 3;
        const QPointF anchor(
            right ? original.left() : original.right(),
            down ? original.top() : original.bottom());
        const qreal aspect = original.width() / original.height();
        const qreal signX = right ? 1.0 : -1.0;
        const qreal signY = down ? 1.0 : -1.0;
        const qreal availableWidth = right ? pageSize.width() - anchor.x() : anchor.x();
        const qreal availableHeight = down ? pageSize.height() - anchor.y() : anchor.y();
        const qreal maxWidth = qMin(availableWidth, availableHeight * aspect);
        qreal width = qMax(signX * (point.x() - anchor.x()),
                           signY * (point.y() - anchor.y()) * aspect);
        width = qBound(qMin(12.0, maxWidth), width, maxWidth);
        const qreal height = width / aspect;
        m_selectedImageBounds = QRectF(
            right ? anchor.x() : anchor.x() - width,
            down ? anchor.y() : anchor.y() - height, width, height);
        viewport()->update();
        return;
    }

    if (m_movingImageStamp) {
        const QPointF point = pagePointFor(m_selectedImagePage, pos);
        const QSizeF pageSize = m_pageSizes.at(m_selectedImagePage);
        const QPointF delta = point - m_imageStampMoveStart;
        QRectF bounds = m_imageStampOriginalBounds;
        const qreal x = qBound(0.0, bounds.left() + delta.x(),
                               qMax(0.0, pageSize.width() - bounds.width()));
        const qreal y = qBound(0.0, bounds.top() + delta.y(),
                               qMax(0.0, pageSize.height() - bounds.height()));
        bounds.moveTopLeft(QPointF(x, y));
        m_selectedImageBounds = bounds;
        viewport()->update();
        return;
    }

    if (m_imageActive) {
        if (m_imageCropping) {
            if (m_imageCropDragging)
                updateImageCropRect(pos);
            else {
                const int handle = imageCropHandleAt(pos);
                if (handle >= 0)
                    viewport()->setCursor((handle == 0 || handle == 3)
                                              ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
                else if (imagePixelRect().contains(QPointF(pos)))
                    viewport()->setCursor(Qt::SizeAllCursor);
                else
                    viewport()->setCursor(Qt::ArrowCursor);
            }
            return;
        }
        if (m_imageDrag == ImageDrag::None) {
            updateImageCursor(pos);
            return;
        }

        const QPointF p = pagePointFor(m_imagePage, pos);
        const QSizeF pageSize = m_pageSizes.at(m_imagePage);

        if (m_imageDrag == ImageDrag::Move) {
            QPointF topLeft = p - m_imageGrab;
            topLeft.setX(qBound(0.0, topLeft.x(),
                                qMax(0.0, pageSize.width() - m_imageRect.width())));
            topLeft.setY(qBound(0.0, topLeft.y(),
                                qMax(0.0, pageSize.height() - m_imageRect.height())));
            m_imageRect.moveTopLeft(topLeft);
        } else {
            const double aspect = double(m_pendingImage.width())
                                  / qMax(1, m_pendingImage.height());
            const bool right = (m_imageHandle == 1 || m_imageHandle == 3);
            const bool down = (m_imageHandle == 2 || m_imageHandle == 3);

            double width = right ? p.x() - m_imageAnchor.x() : m_imageAnchor.x() - p.x();
            const double roomX = right ? pageSize.width() - m_imageAnchor.x() : m_imageAnchor.x();
            const double roomY = down ? pageSize.height() - m_imageAnchor.y() : m_imageAnchor.y();
            const double maxWidth = qMin(roomX, roomY * aspect);
            width = qBound(10.0, width, qMax(10.0, maxWidth));
            const double height = width / aspect;

            m_imageRect = QRectF(right ? m_imageAnchor.x() : m_imageAnchor.x() - width,
                                 down ? m_imageAnchor.y() : m_imageAnchor.y() - height,
                                 width, height);
        }
        viewport()->update();
        return;
    }

    if (m_drawTool && m_eraserActive) {
        const QPoint previousCursorPos = m_eraserCursorPos;
        m_eraserCursorPos = pos;
        const int radius = qMax(
            4, qRound(m_drawStyle.widthPoints * m_scale / 2.0)) + 2;
        QRect dirtyRect(previousCursorPos.x() - radius,
                        previousCursorPos.y() - radius,
                        radius * 2, radius * 2);
        dirtyRect = dirtyRect.united(
            QRect(pos.x() - radius, pos.y() - radius, radius * 2, radius * 2));
        if (m_erasing) {
            const QPointF point = pagePointFor(m_erasePage, pos);
            const QPointF previous = m_erasePoints.last();
            if (point != previous) {
                m_erasePoints << point;
                QRectF changedBounds;
                updateErasePreview(previous, point, changedBounds);
                if (!changedBounds.isNull())
                    dirtyRect = dirtyRect.united(
                        erasePreviewViewportRect(changedBounds));
            }
        } else {
            m_erasePage = pageAtViewportPoint(pos);
        }
        viewport()->update(dirtyRect);
        return;
    }

    if (m_drawing) {
        const QPointF point = pagePointFor(m_activeStroke.page, pos);
        if (QLineF(m_activeStroke.points.last(), point).length() * m_scale >= 1.5)
            m_activeStroke.points << point;
        viewport()->update();
        return;
    }
    if (m_dragging) {
        m_dragRect = QRect(m_dragStart, pos).normalized();
        viewport()->update();
        return;
    }

    if (m_selecting) {
        m_lastMouse = pos;
        extendSelection(pos);
        return;
    }

    if (!m_textTool && !m_drawTool && !m_imageAwaiting && !m_editor) {
        const int imageHandle = imageStampResizeHandleAt(pos);
        if (imageHandle >= 0) {
            viewport()->setCursor((imageHandle == 0 || imageHandle == 3)
                                      ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
        } else if (selectedImageViewportBounds().contains(QPointF(pos))) {
            viewport()->setCursor(Qt::SizeAllCursor);
        } else {
            const int handle = textAnnotationResizeHandleAt(pos);
            if (handle >= 0) {
                viewport()->setCursor((handle == 0 || handle == 3)
                                          ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
            } else if (selectedTextAnnotationViewportBounds().contains(QPointF(pos))) {
                viewport()->setCursor(Qt::SizeAllCursor);
            } else {
                viewport()->setCursor(hoveredLink.isValid()
                                          ? Qt::PointingHandCursor
                                          : pageAtViewportPoint(pos) >= 0
                                                ? Qt::IBeamCursor : Qt::ArrowCursor);
            }
        }
    }
    QAbstractScrollArea::mouseMoveEvent(event);
}

void PageView::mouseReleaseEvent(QMouseEvent *event)
{
    if (m_loading || m_interactionBlocked) {
        event->accept();
        return;
    }

    if (m_reconstruction->handleMouseRelease(event))
        return;

    if (m_redactionTool) {
        if (m_redactionDrawing && event->button() == Qt::LeftButton
            && m_redactionPage >= 0 && m_redactionPage < m_pageSizes.size()) {
            QPointF end = pagePointFor(
                m_redactionPage, event->position().toPoint());
            const QSizeF pageSize = m_pageSizes.at(m_redactionPage);
            end.setX(qBound(0.0, end.x(), pageSize.width()));
            end.setY(qBound(0.0, end.y(), pageSize.height()));
            const QRectF bounds = QRectF(m_redactionStart, end).normalized();
            if (bounds.width() >= 6.0 && bounds.height() >= 6.0) {
                m_redactionAreas.append({ m_redactionPage, bounds });
                emit redactionAreasChanged(m_redactionAreas.size());
            }
            m_redactionDrawing = false;
            m_redactionPage = -1;
            m_redactionPreview = QRectF();
            viewport()->update();
        }
        event->accept();
        return;
    }

    if (m_formFieldTool && m_formFieldMode == FormFieldMode::Select) {
        if (event->button() == Qt::LeftButton
            && (m_formMoving || m_formResizeCorner >= 0)) {
            m_formMoving = false;
            m_formResizeCorner = -1;
            if (m_selectedFormPage >= 0 && m_selectedFormField.editBounds != m_formOriginalBounds)
                emit formFieldBoundsChanged(m_selectedFormPage, m_selectedFormField.widgetIndex,
                                            m_selectedFormField.editBounds);
        }
        event->accept();
        return;
    }
    if (m_signatureTool || m_formFieldTool) {
        if (m_signatureDrawing && event->button() == Qt::LeftButton
            && m_signaturePage >= 0 && m_signaturePage < m_pageSizes.size()) {
            QPointF end = pagePointFor(m_signaturePage,
                                       event->position().toPoint());
            const QSizeF pageSize = m_pageSizes.at(m_signaturePage);
            end.setX(qBound(0.0, end.x(), pageSize.width()));
            end.setY(qBound(0.0, end.y(), pageSize.height()));
            QRectF bounds = QRectF(m_signatureStart, end).normalized();
            if (m_formFieldTool
                && (event->position().toPoint() - m_formPressViewport).manhattanLength()
                       < QApplication::startDragDistance()) {
                const QSizeF defaultSize = (m_formFieldMode == FormFieldMode::AddCheckBox
                                             || m_formFieldMode == FormFieldMode::AddRadioButton)
                                               ? QSizeF(14, 14)
                                               : m_formFieldMode == FormFieldMode::AddListBox
                                                     ? QSizeF(144, 72)
                                                     : m_formFieldMode == FormFieldMode::AddSignature
                                                           ? QSizeF(144, 36) : QSizeF(144, 22);
                const qreal width = qMin(defaultSize.width(), pageSize.width());
                const qreal height = qMin(defaultSize.height(), pageSize.height());
                const qreal x = qBound(0.0, m_signatureStart.x(), pageSize.width() - width);
                const qreal y = qBound(0.0, m_signatureStart.y(), pageSize.height() - height);
                bounds = QRectF(x, y, width, height);
            }
            const int page = m_signaturePage;
            m_signatureDrawing = false;
            m_signaturePage = -1;
            m_signaturePreview = QRectF();
            viewport()->update();
            if (m_formFieldTool && bounds.width() >= 6.0 && bounds.height() >= 6.0) {
                emit formFieldPlacementRequested(page, bounds);
            } else if (m_signatureTool && bounds.width() >= 24.0 && bounds.height() >= 18.0) {
                setSignatureToolActive(false);
                emit signaturePlacementRequested(page, bounds);
            }
        }
        event->accept();
        return;
    }

    if (m_pressedLinkPage >= 0 && event->button() == Qt::LeftButton) {
        const int pressedPage = m_pressedLinkPage;
        const QUrl pressedUrl = m_pressedLinkUrl;
        const int destinationPage = m_pressedLinkDestinationPage;
        const QPointF destinationLocation = m_pressedLinkLocation;
        m_pressedLinkPage = -1;
        m_pressedLinkUrl = QUrl();
        m_pressedLinkDestinationPage = -1;
        m_pressedLinkLocation = QPointF();

        const int releasePage = pageAtViewportPoint(event->position().toPoint());
        if (releasePage == pressedPage) {
            if (!pressedUrl.isEmpty())
                emit externalLinkRequested(pressedUrl);
            else if (destinationPage >= 0)
                jumpToPage(destinationPage, destinationLocation);
        }
        viewport()->setCursor(Qt::ArrowCursor);
        event->accept();
        return;
    }

    if (m_movingTextAnnotation && event->button() == Qt::LeftButton) {
        m_movingTextAnnotation = false;
        viewport()->setCursor(Qt::ArrowCursor);
        if (m_selectedTextAnnotationBounds != m_textAnnotationResizeOriginalBounds) {
            emit textAnnotationBoundsChanged(m_selectedTextAnnotationPage,
                                             m_selectedTextAnnotationId,
                                             m_selectedTextAnnotationContents,
                                             m_textAnnotationResizeOriginalBounds,
                                             m_selectedTextAnnotationBounds,
                                             m_selectedTextAnnotationContent);
        }
        return;
    }

    if (m_movingImageStamp && event->button() == Qt::LeftButton) {
        m_movingImageStamp = false;
        viewport()->setCursor(Qt::ArrowCursor);
        if (m_selectedImageBounds != m_imageStampOriginalBounds) {
            m_pendingImageStampPreview = {
                m_selectedImagePage, m_imageStampOriginalBounds,
                m_selectedImageBounds, m_selectedImagePixmap
            };
            emit imageStampBoundsChanged(m_selectedImagePage, m_selectedImageId,
                                         m_imageStampOriginalBounds,
                                         m_selectedImageBounds);
        }
        return;
    }

    if (m_resizingImageStamp && event->button() == Qt::LeftButton) {
        m_resizingImageStamp = false;
        m_imageStampResizeCorner = -1;
        viewport()->setCursor(Qt::ArrowCursor);
        if (m_selectedImageBounds != m_imageStampOriginalBounds) {
            m_pendingImageStampPreview = {
                m_selectedImagePage, m_imageStampOriginalBounds,
                m_selectedImageBounds, m_selectedImagePixmap
            };
            emit imageStampBoundsChanged(m_selectedImagePage, m_selectedImageId,
                                         m_imageStampOriginalBounds,
                                         m_selectedImageBounds);
        }
        return;
    }

    if (m_resizingTextAnnotation && event->button() == Qt::LeftButton) {
        m_resizingTextAnnotation = false;
        m_textAnnotationResizeCorner = -1;
        viewport()->setCursor(Qt::ArrowCursor);
        if (m_selectedTextAnnotationBounds != m_textAnnotationResizeOriginalBounds) {
            emit textAnnotationBoundsChanged(m_selectedTextAnnotationPage,
                                             m_selectedTextAnnotationId,
                                             m_selectedTextAnnotationContents,
                                             m_textAnnotationResizeOriginalBounds,
                                             m_selectedTextAnnotationBounds,
                                             m_selectedTextAnnotationContent);
        }
        return;
    }

    if (m_erasing && event->button() == Qt::LeftButton) {
        const int page = m_erasePage;
        const QVector<QPointF> path = m_erasePoints;
        const double radius = m_drawStyle.widthPoints / 2.0;
        QVector<Stroke> erasedStrokes;
        for (const ErasePreviewStroke &preview : std::as_const(m_erasePreviewStrokes)) {
            if (preview.erased)
                erasedStrokes.append(preview.stroke);
        }
        preserveErasedStrokes(page, erasedStrokes);
        m_erasing = false;
        m_erasePoints.clear();
        m_erasePreviewStrokes.clear();
        viewport()->update();
        if (!path.isEmpty())
            emit eraseRequested(page, path, radius);
        emit pendingChangesChanged();
        return;
    }

    if (m_selecting && event->button() == Qt::LeftButton) {
        m_selecting = false;
        m_autoScroll->stop();
        if (!m_selection.isEmpty())
            emit textSelected();
        return;
    }

    if (m_imageDrag != ImageDrag::None) {
        m_imageDrag = ImageDrag::None;
        viewport()->update();
        return;
    }

    if (m_imageCropping && m_imageCropDragging && event->button() == Qt::LeftButton) {
        updateImageCropRect(event->position().toPoint());
        m_imageCropDragging = false;
        applyImageCrop();
        return;
    }

    if (m_drawing && event->button() == Qt::LeftButton) {
        m_drawing = false;
        if (m_activeStroke.points.size() == 1)
            m_activeStroke.points << m_activeStroke.points.first() + QPointF(0.1, 0.0);
        m_strokes.append(m_activeStroke);
        m_activeStroke = Stroke();
        viewport()->update();
        emit pendingStrokesChanged();
        emit pendingChangesChanged();
        return;
    }

    if (!m_dragging || event->button() != Qt::LeftButton) {
        QAbstractScrollArea::mouseReleaseEvent(event);
        return;
    }
    m_dragging = false;

    QRect box = QRect(m_dragStart, event->position().toPoint()).normalized();
    m_dragRect = QRect();
    viewport()->update();

    if (box.width() < 12 || box.height() < 12)
        box = QRect(m_dragStart, QSize(int(200 * m_scale), int(60 * m_scale)));

    const int page = pageAtViewportPoint(m_dragStart);
    if (page < 0)
        return;

    const QRect pageRect = pageRectInViewport(page);
    box = box.intersected(pageRect);
    if (box.width() < 12 || box.height() < 12)
        return;

    QRectF boxPoints((box.x() - pageRect.x()) / m_scale,
                     (box.y() - pageRect.y()) / m_scale,
                     box.width() / m_scale, box.height() / m_scale);
    // Give a tiny drag a usable size up front, so the box on screen and the box
    // that is committed are the same box.
    const QSizeF pageSize = m_pageSizes.at(page);
    boxPoints.setWidth(qMin(pageSize.width(),
                            qMax(boxPoints.width(), qMax(20.0, 40.0 / m_scale))));
    boxPoints.setHeight(qMin(pageSize.height(),
                             qMax(boxPoints.height(), qMax(14.0, 24.0 / m_scale))));
    boxPoints.moveLeft(qBound(0.0, boxPoints.left(),
                              qMax(0.0, pageSize.width() - boxPoints.width())));
    boxPoints.moveTop(qBound(0.0, boxPoints.top(),
                             qMax(0.0, pageSize.height() - boxPoints.height())));
    startEditor(page, boxPoints);
}

// text editor

void PageView::startEditor(int page, const QRectF &boxPoints,
                           const PdfEditor::TextBoxContent &initial)
{
    destroyEditorHandles();
    m_editorPage = page;
    m_editorBox = boxPoints;
    m_editorOriginalBox = boxPoints;
    m_editingTextAnnotation = false;
    m_editingTextAnnotationId = 0;
    m_editingTextAnnotationOriginal.clear();
    m_editingTextAnnotationOriginalContent = PdfEditor::TextBoxContent();

    m_editorInitial = initial;
    m_editorScale = 0.0;
    m_editorBackground.clear();
    if (!initial.runs.isEmpty()) {
        m_editorTyping = initial.leadingRun();
        m_editorAlignment = AnnotationFonts::alignmentFromCode(initial.alignment);
    } else {
        m_editorTyping = runForStyle(m_style);
        m_editorAlignment = m_style.alignment;
        m_editorInitial.alignment = AnnotationFonts::alignmentCode(m_editorAlignment);
    }
    m_editorTyping.text.clear();

    if (initial.runs.isEmpty() && m_defaultListStyle != ListFormat::NoList) {
        ListFormat::Item item;
        item.style = m_defaultListStyle;
        m_editorInitial.lists = { item };
    }

    m_editor = new ListTextEdit(viewport());
    m_editor->setFrameShape(QFrame::NoFrame);
    // A scrollbar would take ~16px off the wrap width and wrap the text differently
    // from the committed box; the box grows with the text instead.
    m_editor->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_editor->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_editor->setAcceptRichText(false);
    m_editor->installEventFilter(this);
    connect(m_editor, &QTextEdit::textChanged,
            this, &PageView::pendingChangesChanged);
    connect(m_editor, &QTextEdit::textChanged, this, [this]() {
        refitEditorLineHeights();
        growEditorToFitText();
    });
    connect(m_editor, &QTextEdit::currentCharFormatChanged, this, [this]() {
        if (m_editorRebuilding)
            return;
        updateEditorBackground();
        emitEditorFormat();
    });
    connect(m_editor, &QTextEdit::cursorPositionChanged, this, [this]() { emitEditorList(); });

    m_editorMoveHandle = new EditorMoveHandle(viewport());
    m_editorMoveHandle->installEventFilter(this);
    for (int corner = 0; corner < 4; ++corner) {
        m_editorResizeHandles[corner] = new EditorResizeHandle(viewport(), corner);
        m_editorResizeHandles[corner]->installEventFilter(this);
    }

    applyEditorStyle();
    positionEditor();
    m_editor->show();
    m_editorMoveHandle->show();
    for (QWidget *handle : m_editorResizeHandles)
        handle->show();
    m_editor->setFocus();
    emitEditorFormat();
    emitEditorList();
    emit pendingChangesChanged();
}

void PageView::startAnnotationEditor(int page, int annotationId, const QRectF &boxPoints,
                                     const PdfEditor::TextBoxContent &content)
{
    const PdfEditor::TextBoxContent initial = content;
    finishEditor(false);
    m_textTool = false;
    startEditor(page, boxPoints, initial);
    m_editingTextAnnotation = true;
    m_editingTextAnnotationId = annotationId;
    m_editingTextAnnotationOriginal = initial.plainText();
    m_editingTextAnnotationOriginalContent = initial;
    m_editor->moveCursor(QTextCursor::End);
    m_editor->setFocus();
    emitEditorFormat();
}

void PageView::applyEditorStyle()
{
    if (!m_editor || m_editorRebuilding)
        return;
    if (m_editorScale <= 0.0 || !qFuzzyCompare(m_editorScale, m_scale))
        rebuildEditorDocument();
    updateEditorBackground();
}

void PageView::updateEditorBackground()
{
    if (!m_editor || m_editorRebuilding)
        return;

    const QBrush brush = m_editor->currentCharFormat().foreground();
    const QColor color = brush.style() != Qt::NoBrush ? brush.color() : m_editorTyping.color;
    const QString background = color.lightness() > 200
        ? QStringLiteral("rgba(60,60,60,225)")
        : QStringLiteral("rgba(255,255,255,215)");
    if (background == m_editorBackground)
        return;

    m_editorBackground = background;
    m_editor->setStyleSheet(
        QStringLiteral("QTextEdit { background: %1; border: %2px solid #0066cc;"
                       " padding: 0px; }")
            .arg(background)
            .arg(kEditorBorder));
}

void PageView::rebuildEditorDocument()
{
    if (!m_editor || m_editorRebuilding)
        return;
    m_editorRebuilding = true;

    QTextDocument *old = m_editor->document();
    const bool weOwnOld = old && old->parent() == m_editor;

    PdfEditor::TextBoxContent content = m_editorInitial;
    int cursorPosition = -1;
    int anchorPosition = -1;
    bool modified = false;
    if (m_editorScale > 0.0 && old) {
        content = editorContent();
        m_editorTyping = runFromFormat(m_editor->currentCharFormat(), m_editorScale,
                                       m_editorTyping);
        m_editorTyping.text.clear();
        const QTextCursor cursor = m_editor->textCursor();
        cursorPosition = cursor.position();
        anchorPosition = cursor.anchor();
        modified = old->isModified();
    }

    std::unique_ptr<QTextDocument> document = makeTextBoxDocument(
        content, m_scale, m_editor->viewport()->width(), m_editorTyping);
    document->setParent(m_editor);
    QTextDocument *created = document.release();
    m_editor->setDocument(created);
    if (weOwnOld && old != created)
        old->deleteLater();
    m_editorScale = m_scale;

    if (cursorPosition >= 0) {
        const int last = qMax(0, created->characterCount() - 1);
        QTextCursor cursor(created);
        cursor.setPosition(qMin(anchorPosition, last));
        cursor.setPosition(qMin(cursorPosition, last), QTextCursor::KeepAnchor);
        m_editor->setTextCursor(cursor);
    }
    if (created->isEmpty())
        m_editor->setCurrentCharFormat(runFormat(m_editorTyping, m_scale));
    created->setModified(modified);

    m_editorRebuilding = false;
    emitEditorFormat();
}

PdfEditor::TextBoxContent PageView::editorContent() const
{
    PdfEditor::TextBoxContent content;
    content.alignment = AnnotationFonts::alignmentCode(m_editorAlignment);
    if (!m_editor)
        return content;

    const double scale = m_editorScale > 0.0 ? m_editorScale : m_scale;
    PdfEditor::TextBoxRun last = m_editorTyping;
    for (QTextBlock block = m_editor->document()->begin(); block.isValid();
         block = block.next()) {
        for (QTextBlock::iterator it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            if (!fragment.isValid())
                continue;

            PdfEditor::TextBoxRun run =
                runFromFormat(fragment.charFormat(), scale, m_editorTyping);
            run.text = fragment.text();
            run.text.replace(QChar(QChar::LineSeparator), QChar(QChar::LineFeed));
            last = run;
            content.runs.append(run);
        }
        if (block.next().isValid()) {
            PdfEditor::TextBoxRun newline = last;
            newline.text = QStringLiteral("\n");
            content.runs.append(newline);
        }
    }
    content.normalize();
    content.lists = ListFormat::itemsOf(m_editor->document());
    return content;
}

void PageView::emitEditorFormat()
{
    if (!m_editor || m_editorRebuilding)
        return;

    const PdfEditor::TextBoxRun run = runFromFormat(
        m_editor->currentCharFormat(), m_editorScale > 0.0 ? m_editorScale : m_scale,
        m_editorTyping);
    TextStyle style = styleForRun(run);
    style.alignment = m_editorAlignment;
    emit textEditorFormatChanged(style);
}

void PageView::applyEditorFormat(const QTextCharFormat &change)
{
    if (!m_editor)
        return;
    m_editor->mergeCurrentCharFormat(change);
    refitEditorLineHeights();
    growEditorToFitText();
    updateEditorBackground();
    emitEditorFormat();
}

void PageView::applyEditorProperty(const TextStyle &style, TextProperty property)
{
    if (!m_editor)
        return;

    if (property == TextProperty::Alignment) {
        setEditorAlignment(style.alignment);
        return;
    }

    const double scale = m_editorScale > 0.0 ? m_editorScale : m_scale;
    QTextCharFormat change;
    switch (property) {
    case TextProperty::Family:
        change.setFont(familyFont(style.family), QTextCharFormat::FontPropertiesSpecifiedOnly);
        change.setProperty(kRunFamilyProperty, style.family);
        break;
    case TextProperty::Size: {
        QFont font;
        Reconstruction::setExactPixelSize(font, style.sizePoints * scale, 1);
        change.setFont(font, QTextCharFormat::FontPropertiesSpecifiedOnly);
        change.setProperty(kRunSizeProperty, style.sizePoints);
        break;
    }
    case TextProperty::Color:
        change.setForeground(style.color);
        break;
    case TextProperty::Bold:
        change.setFontWeight(style.bold ? QFont::Bold : QFont::Normal);
        break;
    case TextProperty::Italic:
        change.setFontItalic(style.italic);
        break;
    case TextProperty::Underline:
        change.setFontUnderline(style.underline);
        break;
    case TextProperty::Alignment:
        break;
    }
    applyEditorFormat(change);
}

void PageView::toggleEditorFormat(int which)
{
    if (!m_editor)
        return;

    const PdfEditor::TextBoxRun run = runFromFormat(
        m_editor->currentCharFormat(), m_editorScale > 0.0 ? m_editorScale : m_scale,
        m_editorTyping);
    QTextCharFormat change;
    if (which == 0)
        change.setFontWeight(run.bold ? QFont::Normal : QFont::Bold);
    else if (which == 1)
        change.setFontItalic(!run.italic);
    else
        change.setFontUnderline(!run.underline);
    applyEditorFormat(change);
}

void PageView::setEditorAlignment(Qt::AlignmentFlag alignment)
{
    if (!m_editor)
        return;

    m_editorAlignment = alignment;
    QTextDocument *document = m_editor->document();

    QTextOption option = document->defaultTextOption();
    option.setAlignment(alignment);
    document->setDefaultTextOption(option);

    QTextBlockFormat format;
    format.setAlignment(alignment);
    QTextCursor all(document);
    all.select(QTextCursor::Document);
    all.mergeBlockFormat(format);

    emitEditorFormat();
    emit pendingChangesChanged();
}

void PageView::positionEditor()
{
    if (!m_editor || m_editorPage < 0 || m_editorPage >= m_pageRects.size())
        return;
    const QRect box = textBoxViewportRect(pageRectInViewport(m_editorPage), m_editorBox);
    // The frame is drawn outside the box, so the text area is exactly the box.
    m_editor->setGeometry(box.adjusted(-kEditorBorder, -kEditorBorder,
                                       kEditorBorder, kEditorBorder));
    positionEditorHandles();
}

// A text box in whole viewport pixels. The editor, the preview shown while the PDF
// is rebuilt and the selection frame all use this one rectangle.
QRect PageView::textBoxViewportRect(const QRect &pageRect, const QRectF &box) const
{
    return QRect(pageRect.x() + qRound(box.x() * m_scale),
                 pageRect.y() + qRound(box.y() * m_scale),
                 qMax(1, qRound(box.width() * m_scale)),
                 qMax(1, qRound(box.height() * m_scale)));
}

// Text that no longer fits would be hidden behind the bottom edge while editing and
// clipped in the PDF. Grow the box with the text so what is typed is what is kept.
void PageView::growEditorToFitText()
{
    if (!m_editor || m_editorRebuilding || m_editorPage < 0
        || m_editorPage >= m_pageSizes.size())
        return;

    const double scale = m_editorScale > 0.0 ? m_editorScale : m_scale;
    if (scale <= 0.0)
        return;

    const double neededPoints = m_editor->document()->size().height() / scale;
    if (neededPoints <= m_editorBox.height() + 0.01)
        return;

    const double room = m_pageSizes.at(m_editorPage).height() - m_editorBox.top();
    const double newHeight = qMin(neededPoints, room);
    if (newHeight <= m_editorBox.height())
        return;

    m_editorBox.setHeight(newHeight);
    positionEditor();
    viewport()->update();
}

// Lines of an added text box have a fixed pitch (kTextBoxLineHeight times the font
// size of the paragraph). New paragraphs inherit the old one's height and a size
// change makes it stale, so recompute whatever is out of date.
void PageView::refitEditorLineHeights()
{
    if (!m_editor || m_editorRebuilding || m_editorRefitting)
        return;

    const double scale = m_editorScale > 0.0 ? m_editorScale : m_scale;
    if (scale <= 0.0)
        return;

    QTextDocument *document = m_editor->document();
    const QTextBlock cursorBlock = m_editor->textCursor().block();

    QVector<QPair<int, qreal>> changes;
    for (QTextBlock block = document->begin(); block.isValid(); block = block.next()) {
        double points = tallestRunPoints(block, scale, 0.0);
        if (points <= 0.0 && block == cursorBlock)
            points = formatSizePoints(m_editor->currentCharFormat(), scale);
        if (points <= 0.0)
            points = m_editorTyping.sizePoints;

        const qreal height = points * kTextBoxLineHeight * scale;
        const QTextBlockFormat format = block.blockFormat();
        if (format.lineHeightType() == QTextBlockFormat::FixedHeight
            && qAbs(format.lineHeight() - height) < 0.01)
            continue;
        changes.append(qMakePair(block.position(), height));
    }
    m_editorRefitting = true;
    if (!changes.isEmpty()) {
        QTextCursor cursor(document);
        cursor.joinPreviousEditBlock();
        for (const QPair<int, qreal> &change : std::as_const(changes)) {
            cursor.setPosition(change.first);
            QTextBlockFormat format = cursor.blockFormat();
            format.setLineHeight(change.second, QTextBlockFormat::FixedHeight);
            cursor.setBlockFormat(format);
        }
        cursor.endEditBlock();
    }
    // A list paragraph is indented by an amount that depends on its font size.
    ListFormat::applyLists(document, ListFormat::itemsOf(document), scale,
                           m_editorTyping.sizePoints);
    m_editorRefitting = false;
}

void PageView::emitEditorList()
{
    if (!m_editor)
        return;
    const ListFormat::Item item = ListFormat::itemOf(m_editor->textCursor().blockFormat());
    emit textEditorListChanged(item.style, item.level);
}

void PageView::setEditorListStyle(int style)
{
    if (!m_editor)
        return;
    const double scale = m_editorScale > 0.0 ? m_editorScale : m_scale;
    ListFormat::setStyle(m_editor->textCursor(), style, scale, m_editorTyping.sizePoints);
    growEditorToFitText();
    emitEditorList();
    emit pendingChangesChanged();
}

void PageView::changeEditorListLevel(int delta)
{
    if (!m_editor)
        return;
    const double scale = m_editorScale > 0.0 ? m_editorScale : m_scale;
    ListFormat::changeLevel(m_editor->textCursor(), delta, scale, m_editorTyping.sizePoints);
    growEditorToFitText();
    emitEditorList();
    emit pendingChangesChanged();
}

// Tab, Shift+Tab, Backspace at the start of an item and Enter on an empty item work
// on the list instead of on the text.
bool PageView::handleEditorListKey(QKeyEvent *key)
{
    if (!m_editor)
        return false;
    const double scale = m_editorScale > 0.0 ? m_editorScale : m_scale;
    if (!ListFormat::handleKey(m_editor->textCursor(), key->key(), key->modifiers(), scale,
                               m_editorTyping.sizePoints))
        return false;
    growEditorToFitText();
    emitEditorList();
    emit pendingChangesChanged();
    return true;
}

void PageView::positionEditorHandles()
{
    if (!m_editor)
        return;

    const QRect box = m_editor->geometry();
    const QPoint corners[4] = { box.topLeft(), box.topRight(), box.bottomLeft(),
                                box.bottomRight() };
    for (int corner = 0; corner < 4; ++corner) {
        if (!m_editorResizeHandles[corner])
            continue;
        m_editorResizeHandles[corner]->move(corners[corner] - QPoint(5, 5));
        m_editorResizeHandles[corner]->raise();
    }

    if (m_editorMoveHandle) {
        const int above = box.y() - m_editorMoveHandle->height();
        m_editorMoveHandle->move(box.x() + (box.width() - m_editorMoveHandle->width()) / 2,
                                 above >= 0 ? above : box.bottom() + 1);
        m_editorMoveHandle->raise();
    }
}

void PageView::destroyEditorHandles()
{
    m_editorDrag = EditorDrag::None;
    m_editorResizeCorner = -1;
    for (QWidget *&handle : m_editorResizeHandles) {
        if (handle) {
            handle->hide();
            handle->deleteLater();
            handle = nullptr;
        }
    }
    if (m_editorMoveHandle) {
        m_editorMoveHandle->hide();
        m_editorMoveHandle->deleteLater();
        m_editorMoveHandle = nullptr;
    }
}

bool PageView::handleEditorHandleEvent(QObject *watched, QEvent *event)
{
    int corner = -1;
    for (int i = 0; i < 4; ++i) {
        if (m_editorResizeHandles[i] && watched == m_editorResizeHandles[i])
            corner = i;
    }
    const bool isMove = m_editorMoveHandle && watched == m_editorMoveHandle;
    if (!m_editor || (!isMove && corner < 0))
        return false;

    switch (event->type()) {
    case QEvent::MouseButtonPress: {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton) {
            m_editorDrag = isMove ? EditorDrag::Move : EditorDrag::Resize;
            m_editorResizeCorner = corner;
            m_editorDragStartMouse = mouse->globalPosition();
            m_editorDragStartBox = m_editorBox;
        }
        m_editor->setFocus(Qt::MouseFocusReason);
        return true;
    }
    case QEvent::MouseMove:
        if (m_editorDrag != EditorDrag::None && m_scale > 0.0) {
            const QPointF moved =
                static_cast<QMouseEvent *>(event)->globalPosition() - m_editorDragStartMouse;
            dragEditorBox(moved / m_scale);
        }
        return true;
    case QEvent::MouseButtonRelease: {
        const bool dragged = m_editorDrag != EditorDrag::None;
        m_editorDrag = EditorDrag::None;
        m_editorResizeCorner = -1;
        if (dragged)
            emit pendingChangesChanged();
        return true;
    }
    default:
        return false;
    }
}

void PageView::dragEditorBox(const QPointF &delta)
{
    if (!m_editor || m_editorPage < 0 || m_editorPage >= m_pageSizes.size())
        return;

    const QSizeF pageSize = m_pageSizes.at(m_editorPage);
    QRectF box = m_editorDragStartBox;

    if (m_editorDrag == EditorDrag::Move) {
        box.moveTopLeft(box.topLeft() + delta);
        box.moveLeft(qBound(0.0, box.left(), qMax(0.0, pageSize.width() - box.width())));
        box.moveTop(qBound(0.0, box.top(), qMax(0.0, pageSize.height() - box.height())));
    } else if (m_editorDrag == EditorDrag::Resize) {
        const qreal minWidth = qMax(20.0, 40.0 / m_scale);
        const qreal minHeight = qMax(14.0, 24.0 / m_scale);
        const bool leftSide = m_editorResizeCorner == 0 || m_editorResizeCorner == 2;
        const bool topSide = m_editorResizeCorner == 0 || m_editorResizeCorner == 1;
        if (leftSide)
            box.setLeft(qMax(0.0, qMin(box.left() + delta.x(), box.right() - minWidth)));
        else
            box.setRight(qMin(pageSize.width(),
                              qMax(box.right() + delta.x(), box.left() + minWidth)));
        if (topSide)
            box.setTop(qMax(0.0, qMin(box.top() + delta.y(), box.bottom() - minHeight)));
        else
            box.setBottom(qMin(pageSize.height(),
                               qMax(box.bottom() + delta.y(), box.top() + minHeight)));
    } else {
        return;
    }

    m_editorBox = box;
    positionEditor();
    viewport()->update();
}

void PageView::finishEditor(bool commit)
{
    if (!m_editor)
        return;

    PdfEditor::TextBoxContent content = editorContent();
    QTextEdit *editor = m_editor;
    m_editor = nullptr;

    const int page = m_editorPage;
    const QRectF box = m_editorBox;
    const QRectF originalBox = m_editorOriginalBox;
    const bool editingAnnotation = m_editingTextAnnotation;
    const int annotationId = m_editingTextAnnotationId;
    const QString originalText = m_editingTextAnnotationOriginal;
    const PdfEditor::TextBoxContent originalContent = m_editingTextAnnotationOriginalContent;
    m_editingTextAnnotation = false;
    m_editingTextAnnotationId = 0;
    m_editingTextAnnotationOriginal.clear();
    m_editingTextAnnotationOriginalContent = PdfEditor::TextBoxContent();
    m_editorInitial = PdfEditor::TextBoxContent();
    m_editorScale = 0.0;

    editor->hide();
    editor->deleteLater();
    destroyEditorHandles();

    if (!editingAnnotation) {
        m_textTool = false;
        viewport()->setCursor(Qt::ArrowCursor);
        setFocus();
        emit textToolFinished();
    }

    if (commit) {
        if (editingAnnotation) {
            const bool edited = !content.sameAs(originalContent);
            const bool moved = box != originalBox;
            if (edited)
                emit textAnnotationEdited(page, annotationId, originalText, content);
            if (moved && (!edited || !content.bodyText().trimmed().isEmpty()))
                emit textAnnotationBoundsChanged(
                    page, annotationId, edited ? content.plainText() : originalText,
                    originalBox, box, content);
        } else {
            content.trim();
            if (!content.runs.isEmpty())
                emit textPlaced(page, box, content);
        }
    }

    if (m_selectedTextAnnotationPage >= 0)
        emit selectedTextAnnotationStyleChanged(displayStyle(m_selectedTextAnnotationContent));
    emit textEditorClosed();
    emit pendingChangesChanged();
}

void PageView::startFormEditor(int page, const FormField &field)
{
    finishFormEditor(false);
    m_activeFormField = field;
    m_formEditorPage = page;
    m_formEditorInitialValue = field.value;
    m_formEditorInitialValues = field.selectedValues;

    if (field.type == FormField::Type::ListBox && field.editableListBox) {
        m_formListEditor = new QListWidget(viewport());
        m_formListEditor->setToolTip("Click to select; press Enter to apply, Escape to cancel, "
                                     "or Delete to clear the selection.");
        m_formListEditor->setSelectionMode(field.multiSelect
            ? QAbstractItemView::MultiSelection : QAbstractItemView::SingleSelection);
        for (int i = 0; i < field.options.size(); ++i) {
            auto *item = new QListWidgetItem(field.options[i], m_formListEditor);
            item->setData(Qt::UserRole, field.optionValues.value(i, field.options[i]));
            item->setSelected(field.selectedValues.contains(item->data(Qt::UserRole).toString()));
        }
        m_formListEditor->installEventFilter(this);
        connect(m_formListEditor, &QListWidget::itemSelectionChanged,
                this, &PageView::pendingChangesChanged);
        m_formEditor = m_formListEditor;
    } else if (field.type == FormField::Type::Text && field.multiline) {
        m_formTextEditor = new QPlainTextEdit(viewport());
        m_formTextEditor->setPlainText(field.value);
        m_formTextEditor->installEventFilter(this);
        connect(m_formTextEditor, &QPlainTextEdit::textChanged,
                this, &PageView::pendingChangesChanged);
        m_formEditor = m_formTextEditor;
    } else if (field.type == FormField::Type::Text) {
        m_formLineEditor = new QLineEdit(viewport());
        m_formLineEditor->setText(field.value);
        m_formLineEditor->setEchoMode(field.password ? QLineEdit::Password
                                                     : QLineEdit::Normal);
        m_formLineEditor->installEventFilter(this);
        connect(m_formLineEditor, &QLineEdit::textChanged, this, [this]() {
            positionFormEditor();
            emit pendingChangesChanged();
        });
        m_formEditor = m_formLineEditor;
    } else {
        m_formChoiceEditor = new QComboBox(viewport());
        m_formChoiceEditor->setEditable(field.editableChoice);
        for (int i = 0; i < field.options.size(); ++i) {
            const QString optionValue = i < field.optionValues.size()
                ? field.optionValues.at(i) : field.options.at(i);
            m_formChoiceEditor->addItem(field.options.at(i), optionValue);
        }
        int current = field.optionValues.indexOf(field.value);
        if (current < 0)
            current = field.options.indexOf(field.value);
        if (current < 0 && !field.editableChoice) {
            m_formChoiceEditor->insertItem(0, field.value, field.value);
            current = 0;
        }
        if (current >= 0) {
            m_formChoiceEditor->setCurrentIndex(current);
        } else if (field.editableChoice) {
            m_formChoiceEditor->setEditText(field.value);
        }
        m_formChoiceEditor->installEventFilter(this);
        connect(m_formChoiceEditor, &QComboBox::currentTextChanged,
                this, &PageView::pendingChangesChanged);
        if (field.type == FormField::Type::ComboBox) {
            connect(m_formChoiceEditor, QOverload<int>::of(&QComboBox::activated),
                    this, [this](int) { finishFormEditor(true); });
        }
        if (m_formChoiceEditor->lineEdit())
            m_formChoiceEditor->lineEdit()->installEventFilter(this);
        m_formEditor = m_formChoiceEditor;
    }

    QString editorStyle = QStringLiteral(
        "QLineEdit, QPlainTextEdit, QComboBox, QListWidget {"
        " color: %1; background: %2; border: 2px solid #0066cc; padding: 1px; }")
        .arg(field.type == FormField::Type::Text ? field.color.name() : QStringLiteral("#111111"),
             m_formListEditor ? QStringLiteral("#ffffff") : QStringLiteral("rgba(255,255,255,245)"));
    if (m_formListEditor)
        editorStyle += QStringLiteral(
            "QListWidget::item:selected { background: #145da6; color: white; }");
    m_formEditor->setStyleSheet(editorStyle);
    if (field.type == FormField::Type::Text) {
        QFont font = m_formEditor->font();
        font.setFamily(field.fontFamily);
        m_formEditor->setFont(font);
    }
    positionFormEditor();
    m_formEditor->show();
    m_formEditor->setFocus();
    if (m_formListEditor && field.listTopIndex < m_formListEditor->count())
        m_formListEditor->scrollToItem(m_formListEditor->item(field.listTopIndex),
                                       QAbstractItemView::PositionAtTop);
    if (m_formLineEditor)
        m_formLineEditor->selectAll();
    if (field.type == FormField::Type::ComboBox && m_formChoiceEditor) {
        QComboBox *choice = m_formChoiceEditor;
        QTimer::singleShot(0, this, [this, choice]() {
            if (m_formChoiceEditor == choice)
                choice->showPopup();
        });
    }
    emit pendingChangesChanged();
}

void PageView::positionFormEditor()
{
    if (!m_formEditor || m_formEditorPage < 0 || m_formEditorPage >= m_pageRects.size())
        return;
    const QRect page = pageRectInViewport(m_formEditorPage);
    const QRect bounds(
        page.x() + qRound(m_activeFormField.bounds.x() * m_scale),
        page.y() + qRound(m_activeFormField.bounds.y() * m_scale),
        qMax(1, qRound(m_activeFormField.bounds.width() * m_scale)),
        qMax(1, qRound(m_activeFormField.bounds.height() * m_scale)));
    m_formEditor->setGeometry(bounds);
    if (m_formListEditor) {
        QFont font(QStringLiteral("Helvetica"));
        font.setPixelSize(qMax(1, qRound(12 * m_scale)));
        m_formListEditor->setFont(font);
    } else if (m_formLineEditor) {
        const QString text = m_activeFormField.password
            ? QString(m_formLineEditor->text().size(), QLatin1Char('*'))
            : m_formLineEditor->text();
        m_formLineEditor->setFont(formTextFont(m_formLineEditor->font(),
                                               m_activeFormField.fontSize, m_scale,
                                               bounds.size(), text));
    }
}

void PageView::finishFormEditor(bool commit)
{
    if (!m_formEditor)
        return;

    const int page = m_formEditorPage;
    const FormField field = m_activeFormField;
    const QString initialValue = m_formEditorInitialValue;
    const QString value = formEditorValue();
    const QStringList initialValues = m_formEditorInitialValues;
    const QStringList values = formEditorListValues();
    const bool listBox = m_formListEditor != nullptr;

    QWidget *editor = m_formEditor;
    m_formEditor = nullptr;
    m_formLineEditor = nullptr;
    m_formTextEditor = nullptr;
    m_formChoiceEditor = nullptr;
    m_formListEditor = nullptr;
    m_formEditorPage = -1;
    m_activeFormField = FormField();
    editor->hide();
    editor->deleteLater();
    setFocus();
    m_formEditorInitialValue.clear();
    m_formEditorInitialValues.clear();

    const bool changed = listBox ? values != initialValues : value != initialValue;
    if (commit && changed && (listBox ? bool(m_listBoxValueHandler)
                                      : bool(m_formFieldValueHandler))) {
        const bool succeeded = listBox
            ? m_listBoxValueHandler(page, field.widgetIndex, values)
            : m_formFieldValueHandler(page, field.widgetIndex, value);
        if (!succeeded) {
            FormField retryField = field;
            retryField.value = value;
            retryField.selectedValues = values;
            if (page >= 0 && page < m_pageRects.size()) {
                startFormEditor(page, retryField);
                if (listBox)
                    m_formEditorInitialValues = initialValues;
            }
            return;
        }

        FormFieldOverlay overlay;
        overlay.page = page;
        overlay.field = field;
        overlay.field.value = value;
        if (listBox)
            overlay.field.selectedValues = values;
        int existing = -1;
        for (int i = 0; i < m_formFieldOverlays.size(); ++i) {
            if (m_formFieldOverlays.at(i).page == page
                && m_formFieldOverlays.at(i).field.widgetIndex == field.widgetIndex) {
                existing = i;
                break;
            }
        }
        if (existing >= 0) {
            if (listBox)
                m_formFieldOverlays[existing].field.selectedValues = values;
            else
                m_formFieldOverlays[existing].field.value = value;
        } else {
            m_formFieldOverlays.append(overlay);
        }
        viewport()->update();
    }
    emit pendingChangesChanged();
}

QStringList PageView::formEditorListValues() const
{
    QStringList values;
    if (m_formListEditor) {
        for (int i = 0; i < m_formListEditor->count(); ++i) {
            const QListWidgetItem *item = m_formListEditor->item(i);
            if (item->isSelected())
                values.append(item->data(Qt::UserRole).toString());
        }
    }
    return values;
}

QString PageView::formEditorValue() const
{
    if (m_formLineEditor)
        return m_formLineEditor->text();
    if (m_formTextEditor)
        return m_formTextEditor->toPlainText();
    if (!m_formChoiceEditor)
        return QString();

    if (!m_formChoiceEditor->isEditable())
        return m_formChoiceEditor->currentData().toString();
    const int matchingOption = m_formChoiceEditor->findText(
        m_formChoiceEditor->currentText());
    if (m_formChoiceEditor->isEditable() && matchingOption < 0)
        return m_formChoiceEditor->currentText();
    return m_formChoiceEditor->itemData(
        matchingOption >= 0 ? matchingOption
                            : m_formChoiceEditor->currentIndex()).toString();
}

bool PageView::eventFilter(QObject *watched, QEvent *event)
{
    if (m_interactionBlocked
        && (event->type() == QEvent::KeyPress || event->type() == QEvent::KeyRelease
            || event->type() == QEvent::MouseButtonPress
            || event->type() == QEvent::MouseButtonRelease
            || event->type() == QEvent::MouseButtonDblClick))
        return true;

    if (watched == viewport() && event->type() == QEvent::Leave)
        setHoveredLink(QUrl());

    if (m_editor && handleEditorHandleEvent(watched, event))
        return true;

    if (m_formEditor
        && (watched == m_formEditor
            || (m_formChoiceEditor && watched == m_formChoiceEditor->lineEdit()))) {
        if (event->type() == QEvent::KeyPress) {
            auto *key = static_cast<QKeyEvent *>(event);
            if (key->key() == Qt::Key_Escape) {
                finishFormEditor(false);
                return true;
            }
            if (m_formListEditor && key->key() == Qt::Key_Delete) {
                m_formListEditor->clearSelection();
                return true;
            }
            const bool enter = key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter;
            const bool multiline = m_formTextEditor != nullptr;
            if (enter && (!multiline || (key->modifiers() & Qt::ControlModifier))) {
                finishFormEditor(true);
                return true;
            }
        } else if (event->type() == QEvent::FocusOut) {
            const Qt::FocusReason reason = static_cast<QFocusEvent *>(event)->reason();
            if (reason != Qt::ActiveWindowFocusReason && reason != Qt::PopupFocusReason) {
                QTimer::singleShot(0, this, [this]() {
                    if (!m_formEditor)
                        return;
                    QWidget *focus = QApplication::focusWidget();
                    if ((focus && (focus == m_formEditor || m_formEditor->isAncestorOf(focus)))
                        || QApplication::activePopupWidget())
                        return;
                    finishFormEditor(true);
                });
            }
        }
    }

    if (m_editor && watched == m_editor) {
        if (event->type() == QEvent::Wheel
            && (static_cast<QWheelEvent *>(event)->modifiers() & Qt::ControlModifier)) {
            wheelEvent(static_cast<QWheelEvent *>(event));
            return true;
        }

        const auto isFormatShortcut = [](const QKeyEvent *key) {
            const Qt::KeyboardModifiers modifiers = key->modifiers();
            return (modifiers & Qt::ControlModifier)
                   && !(modifiers & (Qt::ShiftModifier | Qt::AltModifier))
                   && (key->key() == Qt::Key_B || key->key() == Qt::Key_I
                       || key->key() == Qt::Key_U);
        };

        if (event->type() == QEvent::ShortcutOverride) {
            if (isFormatShortcut(static_cast<QKeyEvent *>(event))) {
                event->accept();
                return true;
            }
        } else if (event->type() == QEvent::KeyPress) {
            auto *key = static_cast<QKeyEvent *>(event);
            if (key->key() == Qt::Key_Escape) {
                finishEditor(false);
                return true;
            }
            if (handleEditorListKey(key))
                return true;
            if (isFormatShortcut(key)) {
                toggleEditorFormat(key->key() == Qt::Key_B ? 0
                                   : key->key() == Qt::Key_I ? 1 : 2);
                return true;
            }
            if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)
                && (key->modifiers() & Qt::ControlModifier)) {
                finishEditor(true);
                return true;
            }
        } else if (event->type() == QEvent::FocusOut) {
            const Qt::FocusReason reason = static_cast<QFocusEvent *>(event)->reason();
            if (reason != Qt::ActiveWindowFocusReason && reason != Qt::PopupFocusReason) {
                QTimer::singleShot(0, this, [this]() {
                    if (!m_editor)
                        return;
                    QWidget *focus = QApplication::focusWidget();
                    const auto isTextStyleControl = [](QWidget *widget) {
                        for (; widget; widget = widget->parentWidget()) {
                            if (widget->property("textEditorStyleControl").toBool())
                                return true;
                        }
                        return false;
                    };
                    if (isTextStyleControl(focus)
                        || isTextStyleControl(QApplication::widgetAt(QCursor::pos())))
                        return;
                    if (QApplication::activePopupWidget())
                        return;
                    finishEditor(true);
                });
            }
        }
    }
    return QAbstractScrollArea::eventFilter(watched, event);
}