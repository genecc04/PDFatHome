#pragma once

// Bulleted and numbered lists for text the user types (the Add text box and the
// reconstruct editor).
//
// A list paragraph is an ordinary paragraph (QTextBlock) that carries two extra
// properties: a list style and a level. The bullet or number is NOT part of the
// text. It is worked out from the paragraphs around it (computeMarkers) and drawn
// in the left margin of the paragraph, right-aligned to the text, so wrapped lines
// hang under the first line, numbers renumber themselves, and the cursor can never
// land inside a marker. The same numbers are used to put the markers into the PDF.
//
// Header only, so the editors, the previews and the PDF writer all share it.

#include <QAbstractTextDocumentLayout>
#include <QChar>
#include <QColor>
#include <QFont>
#include <QFontMetricsF>
#include <QPainter>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextFormat>
#include <QTextFragment>
#include <QTextLayout>
#include <QTextLine>
#include <QVector>
#include <QtGlobal>

namespace ListFormat {

// Block properties. Distinct from the character properties used elsewhere.
inline constexpr int kStyleProperty = QTextFormat::UserProperty + 20;
inline constexpr int kLevelProperty = QTextFormat::UserProperty + 21;

// The character property that holds a run's size in points. Both editors store it
// under this id (PageView::kRunSizeProperty, Reconstruction::kFontSizeProperty).
inline constexpr int kRunSizeProperty = QTextFormat::UserProperty + 2;

inline constexpr int kMaxLevel = 7;

// ---------------------------------------------------------------- styles

// Style ids. 0 is "not a list", 1-5 are bullets, and 100 + counter * 10 +
// decoration is a numbered style, e.g. orderedStyle(UpperRoman, Dot) is "I.".
enum Style { NoList = 0, Disc = 1, Dash = 2, Circle = 3, Arrow = 4, Asterisk = 5 };
enum Counter { Decimal = 0, DecimalZero = 1, LowerAlpha = 2, UpperAlpha = 3,
               LowerRoman = 4, UpperRoman = 5 };
enum Decoration { Dot = 0, Paren = 1, Parens = 2 };  // "1."  "1)"  "(1)"

inline constexpr int orderedStyle(int counter, int decoration)
{
    return 100 + counter * 10 + decoration;
}
inline bool isOrdered(int style) { return style >= 100; }
inline int counterOf(int style) { return (style - 100) / 10; }
inline int decorationOf(int style) { return (style - 100) % 10; }

// Every style the UI offers, in menu order. Only characters the standard PDF fonts
// have are used, so what is on screen is what ends up in the PDF.
inline QVector<int> allStyles()
{
    QVector<int> styles = { Disc, Dash, Circle, Arrow, Asterisk };
    const int counters[] = { Decimal, DecimalZero, UpperAlpha, LowerAlpha,
                             UpperRoman, LowerRoman };
    for (int counter : counters) {
        for (int decoration : { int(Dot), int(Paren), int(Parens) }) {
            if (counter == DecimalZero && decoration == Parens)
                continue;
            styles.append(orderedStyle(counter, decoration));
        }
    }
    return styles;
}

inline QString alphaLabel(int n, bool upper)
{
    QString label;
    while (n > 0) {
        --n;
        label.prepend(QChar((upper ? 'A' : 'a') + n % 26));
        n /= 26;
    }
    return label;
}

inline QString romanLabel(int n, bool upper)
{
    if (n <= 0 || n >= 4000)
        return QString::number(n);

    static const struct { int value; const char *text; } table[] = {
        { 1000, "m" }, { 900, "cm" }, { 500, "d" }, { 400, "cd" }, { 100, "c" },
        { 90, "xc" }, { 50, "l" }, { 40, "xl" }, { 10, "x" }, { 9, "ix" },
        { 5, "v" }, { 4, "iv" }, { 1, "i" }
    };
    QString label;
    for (const auto &entry : table) {
        while (n >= entry.value) {
            label += QLatin1String(entry.text);
            n -= entry.value;
        }
    }
    return upper ? label.toUpper() : label;
}

inline QString counterLabel(int counter, int n)
{
    switch (counter) {
    case DecimalZero: return QStringLiteral("%1").arg(n, 2, 10, QLatin1Char('0'));
    case LowerAlpha:  return alphaLabel(n, false);
    case UpperAlpha:  return alphaLabel(n, true);
    case LowerRoman:  return romanLabel(n, false);
    case UpperRoman:  return romanLabel(n, true);
    default:          return QString::number(n);
    }
}

inline QString bulletText(int style)
{
    switch (style) {
    case Dash:     return QString(QChar(0x2013));
    case Circle:   return QStringLiteral("o");
    case Arrow:    return QString(QChar(0x00BB));
    case Asterisk: return QStringLiteral("*");
    default:       return QString(QChar(0x2022));
    }
}

// The marker of the n-th item (n starts at 1) of a list in this style.
inline QString markerText(int style, int n)
{
    if (!isOrdered(style))
        return bulletText(style);

    const QString label = counterLabel(counterOf(style), n);
    switch (decorationOf(style)) {
    case Paren:  return label + QLatin1Char(')');
    case Parens: return QLatin1Char('(') + label + QLatin1Char(')');
    default:     return label + QLatin1Char('.');
    }
}

// What the style picker shows: the bullet, or the first three numbers.
inline QString styleLabel(int style)
{
    if (!isOrdered(style)) {
        static const char *const names[] = { "", "Bullet", "Dash", "Circle", "Arrow", "Asterisk" };
        return bulletText(style) + QStringLiteral("  ")
               + QString::fromLatin1(names[qBound(1, style, 5)]);
    }
    return markerText(style, 1) + QLatin1Char(' ') + markerText(style, 2) + QLatin1Char(' ')
           + markerText(style, 3);
}

// The style a sub-level starts with, when the user has not used one there before:
// bullets go round disc, circle, dash; numbers go 1. a. i. (keeping ")" or "(1)").
inline int styleForLevel(int style, int level)
{
    if (style == NoList)
        return NoList;
    if (!isOrdered(style)) {
        static const int cycle[] = { Disc, Circle, Dash };
        return cycle[level % 3];
    }
    static const int counters[] = { Decimal, LowerAlpha, LowerRoman };
    return orderedStyle(counters[level % 3], decorationOf(style));
}

// ----------------------------------------------------------- paragraph data

struct Item
{
    int style = NoList;
    int level = 0;

    bool isList() const { return style != NoList; }

    friend bool operator==(const Item &a, const Item &b)
    {
        return a.style == b.style && (a.style == NoList || a.level == b.level);
    }
    friend bool operator!=(const Item &a, const Item &b) { return !(a == b); }
};

// The marker of every paragraph, empty for paragraphs that are not list items.
// Each level counts on its own; a shallower item, a paragraph that is not a list
// item, or a change of style at the same level starts the count again.
inline QStringList computeMarkers(const QVector<Item> &items)
{
    QStringList markers;
    int counters[kMaxLevel + 1] = {};
    int styles[kMaxLevel + 1] = {};

    for (const Item &item : items) {
        if (!item.isList()) {
            for (int level = 0; level <= kMaxLevel; ++level) {
                counters[level] = 0;
                styles[level] = NoList;
            }
            markers << QString();
            continue;
        }

        const int level = qBound(0, item.level, kMaxLevel);
        for (int deeper = level + 1; deeper <= kMaxLevel; ++deeper) {
            counters[deeper] = 0;
            styles[deeper] = NoList;
        }
        if (counters[level] > 0 && styles[level] == item.style)
            ++counters[level];
        else
            counters[level] = 1;
        styles[level] = item.style;
        markers << markerText(item.style, counters[level]);
    }
    return markers;
}

// ----------------------------------------------------------------- geometry

// The same numbers (points) are used for the editor, the preview, the PDF writer
// and the CSS written into the annotation.
inline double hangPoints(double sizePt) { return qMax(22.0, sizePt * 2.0); }

inline double leftMarginPoints(const Item &item, double sizePt)
{
    return item.isList() ? (qBound(0, item.level, kMaxLevel) + 1) * hangPoints(sizePt) : 0.0;
}

// ------------------------------------------------------ blocks and documents

inline Item itemOf(const QTextBlockFormat &format)
{
    Item item;
    item.style = format.property(kStyleProperty).toInt();
    item.level = item.isList() ? format.property(kLevelProperty).toInt() : 0;
    return item;
}

inline QVector<Item> itemsOf(const QTextDocument *document)
{
    QVector<Item> items;
    if (!document)
        return items;
    for (QTextBlock block = document->begin(); block.isValid(); block = block.next())
        items.append(itemOf(block.blockFormat()));
    return items;
}

// Size in points of the biggest run of a paragraph; it sets the paragraph's indent.
inline double blockSizePoints(const QTextBlock &block, double pixelsPerPoint, double fallback)
{
    const auto sizeOf = [pixelsPerPoint](const QTextCharFormat &format) {
        double size = format.property(kRunSizeProperty).toDouble();
        if (size <= 0.0 && pixelsPerPoint > 0.0 && format.font().pixelSize() > 0)
            size = format.font().pixelSize() / pixelsPerPoint;
        return size;
    };

    double biggest = 0.0;
    for (QTextBlock::iterator it = block.begin(); !it.atEnd(); ++it) {
        const QTextFragment fragment = it.fragment();
        if (fragment.isValid())
            biggest = qMax(biggest, sizeOf(fragment.charFormat()));
    }
    if (biggest <= 0.0)
        biggest = sizeOf(block.charFormat());
    return biggest > 0.0 ? biggest : fallback;
}

inline void setItem(QTextBlockFormat &format, const Item &item, double leftMarginPixels)
{
    if (!item.isList()) {
        format.clearProperty(kStyleProperty);
        format.clearProperty(kLevelProperty);
        format.setLeftMargin(0.0);
        return;
    }
    format.setProperty(kStyleProperty, item.style);
    format.setProperty(kLevelProperty, item.level);
    format.setLeftMargin(leftMarginPixels);
}

// Gives one block its list properties and the matching left margin. Does nothing
// (and so records no edit) when the block already looks like that.
inline void applyItem(QTextCursor &editCursor, const QTextBlock &block, const Item &item,
                      double pixelsPerPoint, double fallbackPoints)
{
    QTextBlockFormat format = block.blockFormat();
    const double sizePoints = blockSizePoints(block, pixelsPerPoint, fallbackPoints);
    setItem(format, item, leftMarginPoints(item, sizePoints) * pixelsPerPoint);
    if (format == block.blockFormat())
        return;
    editCursor.setPosition(block.position());
    editCursor.setBlockFormat(format);
}

// Applies one item per block, in order (missing entries are not list items).
inline void applyLists(QTextDocument *document, const QVector<Item> &items,
                       double pixelsPerPoint, double fallbackPoints)
{
    if (!document)
        return;
    QTextCursor edit(document);
    int index = 0;
    for (QTextBlock block = document->begin(); block.isValid(); block = block.next(), ++index) {
        const Item item = index < items.size() ? items.at(index) : Item();
        applyItem(edit, block, item, pixelsPerPoint, fallbackPoints);
    }
}

// ------------------------------------------------------------------ markers

struct Marker
{
    QString text;
    QFont font;
    QColor color;
    QTextCharFormat format;  // of the paragraph's first character
    QPointF origin;          // left end of the baseline, in document pixels
    double width = 0.0;      // pixels
};

// Where the marker of every list paragraph goes. The marker takes the font, size
// and color of the paragraph's first character and ends one space before the text,
// which is also what a marker followed by a space looks like in the annotation.
inline QVector<Marker> layoutMarkers(const QTextDocument *document)
{
    QVector<Marker> result;
    if (!document)
        return result;

    const QStringList texts = computeMarkers(itemsOf(document));
    int index = 0;
    for (QTextBlock block = document->begin(); block.isValid(); block = block.next(), ++index) {
        if (index >= texts.size() || texts.at(index).isEmpty())
            continue;

        // Asking for the block's rectangle lays the document out if it is not yet.
        const double top = document->documentLayout()->blockBoundingRect(block).top();
        const QTextLayout *layout = block.layout();
        if (!layout || layout->lineCount() == 0)
            continue;

        QTextCharFormat format = block.charFormat();
        for (QTextBlock::iterator it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            if (fragment.isValid()) {
                format = fragment.charFormat();
                break;
            }
        }

        QFont font = format.font();
        font.setUnderline(false);
        font.setStrikeOut(false);
        const QFontMetricsF metrics(font);

        Marker marker;
        marker.text = texts.at(index);
        marker.font = font;
        marker.format = format;
        marker.color = format.foreground().style() != Qt::NoBrush ? format.foreground().color()
                                                                  : QColor(Qt::black);
        marker.width = metrics.horizontalAdvance(marker.text);
        const double gap = metrics.horizontalAdvance(QLatin1Char(' '));
        const QTextLine line = layout->lineAt(0);
        marker.origin = QPointF(block.blockFormat().leftMargin() - gap - marker.width,
                                top + line.y() + line.ascent());
        result.append(marker);
    }
    return result;
}

// Draws the markers of a document that was drawn with drawContents() (or shown in
// an editor) with its top left at `offset`.
inline void paintMarkers(QPainter *painter, const QTextDocument *document,
                         const QPointF &offset = QPointF())
{
    const QVector<Marker> markers = layoutMarkers(document);
    for (const Marker &marker : markers) {
        painter->save();
        painter->setFont(marker.font);
        painter->setPen(marker.color);
        painter->drawText(marker.origin + offset, marker.text);
        painter->restore();
    }
}

// ------------------------------------------------------------------ editing

// The blocks a cursor touches: its own block, or every block of its selection
// (a selection that ends at the very start of a block does not include it).
inline QVector<QTextBlock> selectedBlocks(const QTextCursor &cursor)
{
    QVector<QTextBlock> blocks;
    QTextDocument *document = cursor.document();
    if (!document)
        return blocks;

    const QTextBlock first = document->findBlock(cursor.selectionStart());
    QTextBlock last = document->findBlock(cursor.selectionEnd());
    if (cursor.hasSelection() && last != first && last.position() == cursor.selectionEnd())
        last = last.previous();

    for (QTextBlock block = first; block.isValid(); block = block.next()) {
        blocks.append(block);
        if (block == last)
            break;
    }
    return blocks;
}

// Makes the selected paragraphs list items in `style` (NoList takes them out of the
// list). Paragraphs that already were list items keep their level.
inline void setStyle(const QTextCursor &cursor, int style, double pixelsPerPoint,
                     double fallbackPoints)
{
    QTextDocument *document = cursor.document();
    if (!document)
        return;

    const QVector<QTextBlock> blocks = selectedBlocks(cursor);
    QTextCursor edit(document);
    edit.beginEditBlock();
    for (const QTextBlock &block : blocks) {
        const Item old = itemOf(block.blockFormat());
        Item item;
        item.style = style;
        item.level = (style != NoList && old.isList()) ? old.level : 0;
        applyItem(edit, block, item, pixelsPerPoint, fallbackPoints);
    }
    edit.endEditBlock();
}

// The style a paragraph gets when it moves to `newLevel`: the one the closest
// earlier item of that level in the same list uses (so going back out restores
// what was there), otherwise the default for that level.
inline int styleForNewLevel(const QTextBlock &block, int newLevel, int currentStyle)
{
    for (QTextBlock previous = block.previous(); previous.isValid();
         previous = previous.previous()) {
        const Item item = itemOf(previous.blockFormat());
        if (!item.isList())
            break;
        if (item.level == newLevel)
            return item.style;
    }
    return styleForLevel(currentStyle, newLevel);
}

// Moves the selected list items `delta` levels in or out. Returns false if none of
// the paragraphs is a list item.
inline bool changeLevel(const QTextCursor &cursor, int delta, double pixelsPerPoint,
                        double fallbackPoints)
{
    QTextDocument *document = cursor.document();
    if (!document)
        return false;

    const QVector<QTextBlock> blocks = selectedBlocks(cursor);
    bool touchedList = false;
    QTextCursor edit(document);
    edit.beginEditBlock();
    for (const QTextBlock &block : blocks) {
        const Item old = itemOf(block.blockFormat());
        if (!old.isList())
            continue;
        touchedList = true;

        Item item = old;
        item.level = qBound(0, old.level + delta, kMaxLevel);
        if (item.level == old.level)
            continue;
        item.style = styleForNewLevel(block, item.level, old.style);
        applyItem(edit, block, item, pixelsPerPoint, fallbackPoints);
    }
    edit.endEditBlock();
    return touchedList;
}

// The list keys. Returns true when the key was used and must not reach the editor:
//   Tab / Shift+Tab           one level in / out for the list items selected
//   Backspace at the start    a list item becomes one level shallower, and finally
//                             an ordinary paragraph
//   Enter on an empty item    the same, which is how a list is ended
// Enter anywhere else is left to the editor: the new paragraph inherits the list.
inline bool handleKey(const QTextCursor &cursor, int key, Qt::KeyboardModifiers modifiers,
                      double pixelsPerPoint, double fallbackPoints)
{
    if (!cursor.document() || modifiers.testFlag(Qt::ControlModifier)
        || modifiers.testFlag(Qt::AltModifier))
        return false;

    if (key == Qt::Key_Tab || key == Qt::Key_Backtab) {
        const int delta = (key == Qt::Key_Backtab || modifiers.testFlag(Qt::ShiftModifier)) ? -1 : 1;
        return changeLevel(cursor, delta, pixelsPerPoint, fallbackPoints);
    }

    if (cursor.hasSelection())
        return false;
    const QTextBlock block = cursor.block();
    const Item item = itemOf(block.blockFormat());
    if (!item.isList())
        return false;

    const bool backspace = key == Qt::Key_Backspace && cursor.atBlockStart();
    const bool enterOnEmpty = (key == Qt::Key_Return || key == Qt::Key_Enter)
                              && block.text().isEmpty();
    if (!backspace && !enterOnEmpty)
        return false;

    QTextCursor here(cursor.document());
    here.setPosition(block.position());
    if (item.level > 0)
        changeLevel(here, -1, pixelsPerPoint, fallbackPoints);
    else
        setStyle(here, NoList, pixelsPerPoint, fallbackPoints);
    return true;
}

}  // namespace ListFormat