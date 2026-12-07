#include "PdfEditor.h"
#include "AnnotationFonts.h"
#include "Geometry.h"

#include <QByteArray>
#include <QFont>
#include <QFontMetricsF>
#include <QHash>
#include <QStringList>
#include <QUuid>
#include <QXmlStreamReader>
#include <vector>
#include <algorithm>
#include <cstring>
#include <utility>
#include <cmath>
#include <limits>

extern "C" {
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
}

namespace {

constexpr size_t kEditorStoreBytes = 64u * 1024u * 1024u;
constexpr size_t kSelectionTextPages = 4;

}

struct PdfEditor::SelectionTextCache
{
    fz_stext_page *page = nullptr;
    int pageIndex = -1;
};

namespace {

QRectF quadBounds(const fz_quad &quad)
{
    const float left = qMin(qMin(quad.ul.x, quad.ur.x), qMin(quad.ll.x, quad.lr.x));
    const float top = qMin(qMin(quad.ul.y, quad.ur.y), qMin(quad.ll.y, quad.lr.y));
    const float right = qMax(qMax(quad.ul.x, quad.ur.x), qMax(quad.ll.x, quad.lr.x));
    const float bottom = qMax(qMax(quad.ul.y, quad.ur.y), qMax(quad.ll.y, quad.lr.y));
    return QRectF(left, top, right - left, bottom - top);
}

QPolygonF quadPolygon(const fz_quad &quad)
{
    return { QPointF(quad.ul.x, quad.ul.y), QPointF(quad.ur.x, quad.ur.y),
             QPointF(quad.lr.x, quad.lr.y), QPointF(quad.ll.x, quad.ll.y) };
}

struct SearchQuadGroups {
    std::vector<std::vector<fz_quad>> hits;
};

int collectSearchQuads(fz_context *, void *opaque, int count, fz_quad *quads)
{
    auto *groups = static_cast<SearchQuadGroups *>(opaque);
    groups->hits.emplace_back(quads, quads + count);
    return 0;
}

using Geometry::segmentDistanceSquared;

pdf_obj *lookupBookmarkName(fz_context *ctx, pdf_document *doc, pdf_obj *name)
{
    pdf_obj *result = pdf_lookup_dest(ctx, doc, name);
    if (result)
        return result;
    if (!pdf_is_name(ctx, name))
        return pdf_lookup_name(ctx, doc, PDF_NAME(Dests), name);

    pdf_obj *text = nullptr;
    fz_var(text);
    fz_var(result);
    fz_try(ctx)
    {
        text = pdf_new_text_string(ctx, pdf_to_name(ctx, name));
        result = pdf_lookup_name(ctx, doc, PDF_NAME(Dests), text);
    }
    fz_always(ctx)
    {
        pdf_drop_obj(ctx, text);
    }
    fz_catch(ctx)
    {
        fz_rethrow(ctx);
    }
    return result;
}

pdf_obj *resolveBookmarkDestination(fz_context *ctx, pdf_document *doc, pdf_obj *dest)
{
    for (int depth = 0; dest && depth < 32; ++depth) {
        if (pdf_is_array(ctx, dest))
            return dest;
        if (pdf_is_name(ctx, dest) || pdf_is_string(ctx, dest))
            dest = lookupBookmarkName(ctx, doc, dest);
        else if (pdf_is_dict(ctx, dest))
            dest = pdf_dict_get(ctx, dest, PDF_NAME(D));
        else
            return nullptr;
    }
    return nullptr;
}

void updateBookmarkDestination(fz_context *ctx, pdf_document *doc, pdf_obj *owner,
                               pdf_obj *key, pdf_obj *removeOwner, pdf_obj *removeKey,
                               int deletedPage, bool preparingReorder)
{
    pdf_obj *original = pdf_dict_get(ctx, owner, key);
    if (!original)
        return;
    pdf_obj *dest = resolveBookmarkDestination(ctx, doc, original);
    if (!dest) {
        if (preparingReorder && (pdf_is_name(ctx, original) || pdf_is_string(ctx, original)))
            fz_throw(ctx, FZ_ERROR_FORMAT, "Cannot preserve unresolved bookmark destination: %s.",
                     pdf_is_name(ctx, original) ? pdf_to_name(ctx, original)
                                                : pdf_to_text_string(ctx, original));
        return;
    }

    pdf_obj *page = pdf_array_get(ctx, dest, 0);
    const bool numberedPage = pdf_is_int(ctx, page);
    if (numberedPage) {
        const int number = pdf_to_int(ctx, page);
        if (number < 0 || number >= pdf_count_pages(ctx, doc))
            fz_throw(ctx, FZ_ERROR_FORMAT, "Invalid bookmark page number.");
        page = pdf_lookup_page_obj(ctx, doc, number);
    }

    if (deletedPage >= 0
        && pdf_objcmp(ctx, page, pdf_lookup_page_obj(ctx, doc, deletedPage)) == 0) {
        pdf_dict_del(ctx, removeOwner, removeKey);
        return;
    }

    if (numberedPage || (preparingReorder && dest != original)) {
        pdf_obj *copy = nullptr;
        fz_var(copy);
        fz_try(ctx)
        {
            copy = pdf_copy_array(ctx, dest);
            if (numberedPage)
                pdf_array_put(ctx, copy, 0, page);
            pdf_dict_put(ctx, owner, key, copy);
        }
        fz_always(ctx)
        {
            pdf_drop_obj(ctx, copy);
        }
        fz_catch(ctx)
        {
            fz_rethrow(ctx);
        }
    }
}

void updateBookmarkTree(fz_context *ctx, pdf_document *doc, pdf_obj *item,
                        pdf_mark_bits *marks, int deletedPage, bool preparingReorder)
{
    for (; item; item = pdf_dict_get(ctx, item, PDF_NAME(Next))) {
        if (pdf_mark_bits_set(ctx, marks, item))
            fz_throw(ctx, FZ_ERROR_FORMAT, "Cycle detected in bookmarks.");

        updateBookmarkDestination(ctx, doc, item, PDF_NAME(Dest), item, PDF_NAME(Dest),
                                  deletedPage, preparingReorder);
        pdf_obj *action = pdf_dict_get(ctx, item, PDF_NAME(A));
        if (pdf_name_eq(ctx, pdf_dict_get(ctx, action, PDF_NAME(S)), PDF_NAME(GoTo)))
            updateBookmarkDestination(ctx, doc, action, PDF_NAME(D), item, PDF_NAME(A),
                                      deletedPage, preparingReorder);
        updateBookmarkTree(ctx, doc, pdf_dict_get(ctx, item, PDF_NAME(First)), marks,
                           deletedPage, preparingReorder);
    }
}

void updateBookmarksForPageChange(fz_context *ctx, pdf_document *doc, int deletedPage,
                                  bool preparingReorder)
{
    pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
    pdf_obj *outlines = pdf_dict_get(ctx, root, PDF_NAME(Outlines));
    if (!outlines)
        return;
    pdf_mark_bits *marks = nullptr;
    fz_var(marks);
    fz_try(ctx)
    {
        marks = pdf_new_mark_bits(ctx, doc);
        updateBookmarkTree(ctx, doc, pdf_dict_get(ctx, outlines, PDF_NAME(First)), marks,
                           deletedPage, preparingReorder);
    }
    fz_always(ctx)
    {
        pdf_drop_mark_bits(ctx, marks);
    }
    fz_catch(ctx)
    {
        fz_rethrow(ctx);
    }
}

struct LineSegment {
    QPointF start;
    QPointF end;
    QRectF bounds;
};

QRectF segmentBounds(const QPointF &start, const QPointF &end)
{
    return QRectF(start, end).normalized();
}

bool boundsIntersect(const QRectF &a, const QRectF &b)
{
    return a.left() <= b.right() && a.right() >= b.left()
           && a.top() <= b.bottom() && a.bottom() >= b.top();
}

constexpr const char *kTextAnnotPrefix = "OfflinePdfReaderText:";
constexpr const char *kImageAnnotPrefix = "OfflinePdfReaderImage:";

bool annotNameHasPrefix(fz_context *ctx, pdf_annot *annot, const char *prefix)
{
    const char *name = pdf_to_text_string(
        ctx, pdf_dict_gets(ctx, pdf_annot_obj(ctx, annot), "NM"));
    return name && std::strncmp(name, prefix, std::strlen(prefix)) == 0;
}

bool isAppTextAnnotation(fz_context *ctx, pdf_annot *annot)
{
    return annotNameHasPrefix(ctx, annot, kTextAnnotPrefix);
}

bool isAppImageAnnotation(fz_context *ctx, pdf_annot *annot)
{
    return annotNameHasPrefix(ctx, annot, kImageAnnotPrefix);
}

int quaddingFor(int alignment)
{
    return alignment == 1 || alignment == 2 ? alignment : 0;
}

using TextBoxRun = PdfEditor::TextBoxRun;
using TextBoxContent = PdfEditor::TextBoxContent;

QString cssFamilyFor(const QString &family)
{
    if (family == QLatin1String("Times"))
        return QStringLiteral("serif");
    if (family == QLatin1String("Courier"))
        return QStringLiteral("monospace");
    return QStringLiteral("sans-serif");
}

QString cssAlignmentFor(int alignment)
{
    return alignment == 1 ? QStringLiteral("center")
         : alignment == 2 ? QStringLiteral("right")
         : alignment == 3 ? QStringLiteral("justify")
                          : QStringLiteral("left");
}

QString cssForRun(const TextBoxRun &run)
{
    return QStringLiteral("font-family:%1;font-size:%2pt;color:%3;font-weight:%4;"
                          "font-style:%5;text-decoration:%6")
        .arg(cssFamilyFor(run.family), QString::number(run.sizePoints, 'f', 1),
             run.color.name(),
             run.bold ? QStringLiteral("bold") : QStringLiteral("normal"),
             run.italic ? QStringLiteral("italic") : QStringLiteral("normal"),
             run.underline ? QStringLiteral("underline") : QStringLiteral("none"));
}

struct RichPiece {
    TextBoxRun run;
    QString text;
};

// Width in points of `text` set in the font of `run`. Measured at a large size so it
// scales linearly; the standard PDF fonts have the same advances as Arial, Times New
// Roman and Courier New.
double advancePoints(const TextBoxRun &run, const QString &text)
{
    QFont font;
    font.setFamily(run.family);
    if (run.family == QLatin1String("Times"))
        font.setStyleHint(QFont::Serif);
    else if (run.family == QLatin1String("Courier"))
        font.setStyleHint(QFont::TypeWriter);
    else
        font.setStyleHint(QFont::SansSerif);
    font.setPixelSize(1000);
    font.setBold(run.bold);
    font.setItalic(run.italic);
    return QFontMetricsF(font).horizontalAdvance(text) * run.sizePoints / 1000.0;
}

QByteArray richTextFor(const TextBoxContent &content)
{
    const QString align = cssAlignmentFor(content.alignment);

    // Pin everything that would otherwise come from the renderer's default style
    // sheet (paragraph margins, padding, line height). The editor and the preview in
    // PageView lay text out with exactly these numbers (kTextBoxLineHeight = 1.2).
    const QString fixedLayout = QStringLiteral("margin:0;padding:0;line-height:1.2;");

    QVector<QVector<RichPiece>> paragraphs(1);
    for (const TextBoxRun &run : content.runs) {
        const QStringList parts = run.text.split(QLatin1Char('\n'));
        for (int i = 0; i < int(parts.size()); ++i) {
            if (i > 0)
                paragraphs.append(QVector<RichPiece>());
            if (!parts.at(i).isEmpty())
                paragraphs.last().append(RichPiece{ run, parts.at(i) });
        }
    }

    QVector<ListFormat::Item> items = content.lists;
    items.resize(paragraphs.size());
    const QStringList markers = ListFormat::computeMarkers(items);

    QString html = QStringLiteral("<?xml version=\"1.0\"?>"
                                  "<body xmlns=\"http://www.w3.org/1999/xhtml\" "
                                  "style=\"%1%2;text-align:%3\">")
                       .arg(fixedLayout, cssForRun(content.leadingRun()), align);
    for (int index = 0; index < int(paragraphs.size()); ++index) {
        const QVector<RichPiece> &paragraph = paragraphs.at(index);

        // The paragraph's own size sets its line height; the biggest run wins.
        double tallest = 0.0;
        for (const RichPiece &piece : paragraph)
            tallest = qMax(tallest, piece.run.sizePoints);
        if (tallest <= 0.0)
            tallest = content.leadingRun().sizePoints;

        // A list item: the bullet or number is written as the first word of the
        // paragraph, hung out to the left of the text. The paragraph is indented
        // by the amount the editor indents it, and its first line starts back by
        // the width of "marker + space", so the marker ends one space before the
        // text, exactly where the editor draws it. Wrapped lines hang under the text.
        QString listAttributes;
        QString listStyle;
        QString markerHtml;
        if (!markers.at(index).isEmpty()) {
            TextBoxRun markerRun = paragraph.isEmpty() ? content.leadingRun()
                                                       : paragraph.first().run;
            markerRun.underline = false;
            const QString marker = markers.at(index) + QStringLiteral(" ");
            const double margin = ListFormat::leftMarginPoints(items.at(index), tallest);
            const double hang = advancePoints(markerRun, marker);

            listAttributes = QStringLiteral(" data-ls=\"%1\" data-lv=\"%2\"")
                                 .arg(items.at(index).style)
                                 .arg(items.at(index).level);
            listStyle = QStringLiteral("margin-left:%1pt;text-indent:-%2pt;")
                            .arg(margin, 0, 'f', 2)
                            .arg(hang, 0, 'f', 2);
            markerHtml = QStringLiteral("<span data-m=\"1\" style=\"") + cssForRun(markerRun)
                         + QStringLiteral("\">") + marker.toHtmlEscaped()
                         + QStringLiteral("</span>");
        }

        html += QStringLiteral("<p") + listAttributes + QStringLiteral(" style=\"")
                + fixedLayout + listStyle + QStringLiteral("font-size:")
                + QString::number(tallest, 'f', 1) + QStringLiteral("pt;text-align:") + align
                + QStringLiteral("\">") + markerHtml;
        if (paragraph.isEmpty())
            html += QStringLiteral("<br/>");
        for (const RichPiece &piece : paragraph) {
            html += QStringLiteral("<span style=\"") + cssForRun(piece.run)
                    + QStringLiteral("\">") + piece.text.toHtmlEscaped()
                    + QStringLiteral("</span>");
        }
        html += QStringLiteral("</p>");
    }
    html += QStringLiteral("</body>");
    return html.toUtf8();
}

// Every added text box carries its rich text (RC). That way all of them are drawn
// by the same layout code with the pinned margins and line height from
// richTextFor(); plain text no longer takes a different path with its own padding
// and line spacing, which is what made it move when it was committed.
bool needsRichText(const TextBoxContent &, const TextBoxRun &)
{
    return true;
}

void applyCssToRun(const QString &css, TextBoxRun *run)
{
    const QStringList declarations = css.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString &declaration : declarations) {
        const int colon = declaration.indexOf(QLatin1Char(':'));
        if (colon < 0)
            continue;
        const QString name = declaration.left(colon).trimmed().toLower();
        const QString value = declaration.mid(colon + 1).trimmed().toLower();

        if (name == QLatin1String("font-family")) {
            if (value.contains(QLatin1String("mono")) || value.contains(QLatin1String("courier")))
                run->family = QStringLiteral("Courier");
            else if (value.contains(QLatin1String("sans")) || value.contains(QLatin1String("helvetica"))
                     || value.contains(QLatin1String("arial")))
                run->family = QStringLiteral("Helvetica");
            else if (value.contains(QLatin1String("serif")) || value.contains(QLatin1String("times")))
                run->family = QStringLiteral("Times");
        } else if (name == QLatin1String("font-size")) {
            QString number = value;
            if (number.endsWith(QLatin1String("pt")))
                number.chop(2);
            bool ok = false;
            const double size = number.toDouble(&ok);
            if (ok && size > 0.0)
                run->sizePoints = size;
        } else if (name == QLatin1String("color")) {
            const QColor color(value);
            if (color.isValid())
                run->color = color;
        } else if (name == QLatin1String("font-weight")) {
            run->bold = value == QLatin1String("bold") || value == QLatin1String("bolder")
                        || value.toInt() >= 600;
        } else if (name == QLatin1String("font-style")) {
            run->italic = value == QLatin1String("italic") || value == QLatin1String("oblique");
        } else if (name == QLatin1String("text-decoration")) {
            run->underline = value.contains(QLatin1String("underline"));
        }
    }
}

// Reads rich text back. The bullet or number of a list paragraph is written into
// the text as a span marked data-m; it is skipped here, because it is worked out
// again from the list style and level kept on the paragraph (data-ls, data-lv).
bool parseRichText(const QString &xml, const TextBoxRun &base, QVector<TextBoxRun> *runs,
                   QVector<ListFormat::Item> *lists)
{
    QXmlStreamReader reader(xml);
    TextBoxRun current = base;
    current.text.clear();
    QVector<TextBoxRun> stack;
    QVector<bool> markerStack;
    QVector<TextBoxRun> parsed;
    QVector<ListFormat::Item> parsedLists;
    int paragraphDepth = 0;
    int paragraphCount = 0;
    int markerDepth = 0;

    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartElement()) {
            const QString tag = reader.name().toString().toLower();
            const QXmlStreamAttributes attributes = reader.attributes();
            stack.append(current);
            const bool isMarker = attributes.hasAttribute(QLatin1String("data-m"));
            markerStack.append(isMarker);
            if (isMarker)
                ++markerDepth;
            applyCssToRun(attributes.value(QLatin1String("style")).toString(), &current);
            if (tag == QLatin1String("b") || tag == QLatin1String("strong"))
                current.bold = true;
            else if (tag == QLatin1String("i") || tag == QLatin1String("em"))
                current.italic = true;
            else if (tag == QLatin1String("u"))
                current.underline = true;
            else if (tag == QLatin1String("p")) {
                if (paragraphCount++ > 0) {
                    TextBoxRun newline = parsed.isEmpty() ? current : parsed.last();
                    newline.text = QStringLiteral("\n");
                    parsed.append(newline);
                }
                ++paragraphDepth;

                ListFormat::Item item;
                item.style = attributes.value(QLatin1String("data-ls")).toString().toInt();
                item.level = item.isList()
                                 ? qBound(0, attributes.value(QLatin1String("data-lv")).toString().toInt(),
                                          ListFormat::kMaxLevel)
                                 : 0;
                parsedLists.append(item);
            }
        } else if (reader.isEndElement()) {
            if (reader.name().toString().toLower() == QLatin1String("p") && paragraphDepth > 0)
                --paragraphDepth;
            if (!markerStack.isEmpty() && markerStack.takeLast())
                --markerDepth;
            if (!stack.isEmpty())
                current = stack.takeLast();
        } else if (reader.isCharacters() && paragraphDepth > 0 && markerDepth == 0) {
            TextBoxRun run = current;
            run.text = reader.text().toString();
            if (!run.text.isEmpty())
                parsed.append(run);
        }
    }

    if (reader.hasError() || parsed.isEmpty())
        return false;
    *runs = parsed;
    if (lists)
        *lists = parsedLists;
    return true;
}

bool applyEncryption(pdf_write_options &options, PdfEditor::Encryption mode,
                     const QByteArray &password, QString *error)
{
    switch (mode) {
    case PdfEditor::Encryption::Keep:
        return true;
    case PdfEditor::Encryption::Remove:
        options.do_encrypt = PDF_ENCRYPT_NONE;
        return true;
    case PdfEditor::Encryption::Aes256:
        if (password.isEmpty() || password.size() >= int(sizeof(options.upwd_utf8))) {
            *error = QStringLiteral("The password must be between 1 and 127 characters.");
            return false;
        }
        options.do_encrypt = PDF_ENCRYPT_AES_256;
        options.permissions = -1;
        std::memset(options.upwd_utf8, 0, sizeof(options.upwd_utf8));
        std::memset(options.opwd_utf8, 0, sizeof(options.opwd_utf8));
        std::memcpy(options.upwd_utf8, password.constData(), size_t(password.size()));
        std::memcpy(options.opwd_utf8, password.constData(), size_t(password.size()));
        return true;
    }
    return false;
}

bool pageHasWidgetAnnots(fz_context *ctx, pdf_document *doc, int pageIndex)
{
    pdf_obj *pageObj = pdf_lookup_page_obj(ctx, doc, pageIndex);
    pdf_obj *annots = pdf_dict_get(ctx, pageObj, PDF_NAME(Annots));
    const int count = pdf_array_len(ctx, annots);
    for (int i = 0; i < count; ++i) {
        pdf_obj *subtype = pdf_dict_get(ctx, pdf_array_get(ctx, annots, i),
                                        PDF_NAME(Subtype));
        if (pdf_name_eq(ctx, subtype, PDF_NAME(Widget)))
            return true;
    }
    return false;
}

bool pageHasAppAnnot(fz_context *ctx, pdf_document *doc, int pageIndex,
                     const char *prefix)
{
    pdf_obj *pageObj = pdf_lookup_page_obj(ctx, doc, pageIndex);
    pdf_obj *annots = pdf_dict_get(ctx, pageObj, PDF_NAME(Annots));
    const int count = pdf_array_len(ctx, annots);
    const size_t prefixLength = std::strlen(prefix);
    for (int i = 0; i < count; ++i) {
        pdf_obj *annot = pdf_array_get(ctx, annots, i);
        const char *name = pdf_to_text_string(ctx, pdf_dict_gets(ctx, annot, "NM"));
        if (name && std::strncmp(name, prefix, prefixLength) == 0)
            return true;
    }
    return false;
}

class ErasePathIndex
{
public:
    explicit ErasePathIndex(QVector<LineSegment> segments)
        : m_segments(std::move(segments))
        , m_lastQuery(m_segments.size(), quint32(0))
    {
        if (!m_segments.isEmpty()) {
            double left = m_segments.first().bounds.left();
            double top = m_segments.first().bounds.top();
            double right = m_segments.first().bounds.right();
            double bottom = m_segments.first().bounds.bottom();
            for (const LineSegment &segment : std::as_const(m_segments)) {
                left = qMin(left, segment.bounds.left());
                top = qMin(top, segment.bounds.top());
                right = qMax(right, segment.bounds.right());
                bottom = qMax(bottom, segment.bounds.bottom());
            }
            m_bounds = QRectF(QPointF(left, top), QPointF(right, bottom));
        }

        m_cells = qBound(1, 2 * int(std::sqrt(double(m_segments.size()))), kMaxCells);
        m_cellWidth = qMax(m_bounds.width() / m_cells, 1e-6);
        m_cellHeight = qMax(m_bounds.height() / m_cells, 1e-6);
        m_grid.resize(m_cells * m_cells);

        for (int i = 0; i < m_segments.size(); ++i) {
            const QRectF &b = m_segments.at(i).bounds;
            const int x0 = cellX(b.left());
            const int x1 = cellX(b.right());
            const int y0 = cellY(b.top());
            const int y1 = cellY(b.bottom());
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x)
                    m_grid[y * m_cells + x].append(i);
            }
        }
    }

    const QRectF &bounds() const { return m_bounds; }

    bool hits(const QPointF &a, const QPointF &b, double hitRadius,
              double hitRadiusSquared)
    {
        const QRectF query = segmentBounds(a, b).adjusted(
            -hitRadius, -hitRadius, hitRadius, hitRadius);
        ++m_queryId;
        const int x0 = cellX(query.left());
        const int x1 = cellX(query.right());
        const int y0 = cellY(query.top());
        const int y1 = cellY(query.bottom());
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                for (int index : m_grid.at(y * m_cells + x)) {
                    if (m_lastQuery[index] == m_queryId)
                        continue;
                    m_lastQuery[index] = m_queryId;

                    const LineSegment &segment = m_segments.at(index);
                    if (!boundsIntersect(query, segment.bounds))
                        continue;
                    if (segmentDistanceSquared(segment.start, segment.end, a, b)
                        <= hitRadiusSquared)
                        return true;
                }
            }
        }
        return false;
    }

private:
    static constexpr int kMaxCells = 64;

    int cellIndex(double position) const
    {
        if (!(position > 0.0))
            return 0;
        if (position >= m_cells - 1)
            return m_cells - 1;
        return int(position);
    }
    int cellX(double x) const { return cellIndex((x - m_bounds.left()) / m_cellWidth); }
    int cellY(double y) const { return cellIndex((y - m_bounds.top()) / m_cellHeight); }

    QVector<LineSegment> m_segments;
    QVector<quint32> m_lastQuery;
    QVector<QVector<int>> m_grid;
    QRectF m_bounds;
    int m_cells = 1;
    double m_cellWidth = 1.0;
    double m_cellHeight = 1.0;
    quint32 m_queryId = 0;
};

void readInkStroke(fz_context *ctx, pdf_annot *annot, int stroke,
                   std::vector<fz_point> &out)
{
    const int vertexCount = pdf_annot_ink_list_stroke_count(ctx, annot, stroke);
    out.clear();
    if (vertexCount > 0)
        out.reserve(size_t(vertexCount));
    for (int vertex = 0; vertex < vertexCount; ++vertex)
        out.push_back(pdf_annot_ink_list_stroke_vertex(ctx, annot, stroke, vertex));
}

bool strokeHitsPath(const std::vector<fz_point> &vertices, ErasePathIndex &path,
                    double hitRadius)
{
    if (vertices.empty())
        return false;

    double minX = vertices.front().x;
    double maxX = minX;
    double minY = vertices.front().y;
    double maxY = minY;
    for (size_t i = 1; i < vertices.size(); ++i) {
        minX = qMin(minX, double(vertices[i].x));
        maxX = qMax(maxX, double(vertices[i].x));
        minY = qMin(minY, double(vertices[i].y));
        maxY = qMax(maxY, double(vertices[i].y));
    }
    const QRectF expandedPath = path.bounds().adjusted(
        -hitRadius, -hitRadius, hitRadius, hitRadius);
    if (!boundsIntersect(QRectF(QPointF(minX, minY), QPointF(maxX, maxY)), expandedPath))
        return false;

    const double hitRadiusSquared = hitRadius * hitRadius;
    if (vertices.size() == 1) {
        const QPointF point(vertices.front().x, vertices.front().y);
        return path.hits(point, point, hitRadius, hitRadiusSquared);
    }
    for (size_t i = 1; i < vertices.size(); ++i) {
        const QPointF start(vertices[i - 1].x, vertices[i - 1].y);
        const QPointF end(vertices[i].x, vertices[i].y);
        if (path.hits(start, end, hitRadius, hitRadiusSquared))
            return true;
    }
    return false;
}

}

PdfEditor::PdfEditor()
{
    m_ctx = fz_new_context(nullptr, nullptr, kEditorStoreBytes);
}

PdfEditor::~PdfEditor()
{
    close();
    if (m_ctx)
        fz_drop_context(m_ctx);
}

void PdfEditor::close()
{
    clearSelectionTextCache();
    m_hasDigitalSignatures = false;
    if (m_doc) {
        pdf_drop_document(m_ctx, m_doc);
        m_doc = nullptr;
    }
    m_path.clear();
}

void PdfEditor::clearSelectionTextCache()
{
    if (m_ctx) {
        for (const std::unique_ptr<SelectionTextCache> &entry : m_selectionTextCache) {
            if (entry && entry->page)
                fz_drop_stext_page(m_ctx, entry->page);
        }
    }
    m_selectionTextCache.clear();
}

bool PdfEditor::cacheSelectionTextPage(int pageIndex)
{
    for (size_t i = 0; i < m_selectionTextCache.size(); ++i) {
        if (m_selectionTextCache[i]->pageIndex == pageIndex) {
            std::rotate(m_selectionTextCache.begin(), m_selectionTextCache.begin() + i,
                        m_selectionTextCache.begin() + i + 1);
            return true;
        }
    }

    auto cache = std::make_unique<SelectionTextCache>();
    fz_page *page = nullptr;
    fz_stext_page *textPage = nullptr;
    int succeeded = 0;
    fz_var(page);
    fz_var(textPage);
    fz_var(succeeded);

    fz_try(m_ctx)
    {
        page = fz_load_page(m_ctx, &m_doc->super, pageIndex);
        textPage = fz_new_stext_page_from_page(m_ctx, page, nullptr);
        succeeded = 1;
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, page);
        if (!succeeded && textPage)
            fz_drop_stext_page(m_ctx, textPage);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }

    cache->page = textPage;
    cache->pageIndex = pageIndex;
    m_selectionTextCache.insert(m_selectionTextCache.begin(), std::move(cache));
    while (m_selectionTextCache.size() > kSelectionTextPages) {
        fz_drop_stext_page(m_ctx, m_selectionTextCache.back()->page);
        m_selectionTextCache.pop_back();
    }
    return true;
}

static void countSignedSignatureFields(fz_context *ctx, pdf_obj *field, void *arg,
                                       pdf_obj **inherited)
{
    pdf_obj *value = pdf_dict_get_inheritable(ctx, field, PDF_NAME(V));
    if (pdf_name_eq(ctx, inherited[0], PDF_NAME(Sig)) && value && !pdf_is_null(ctx, value))
        ++*static_cast<int *>(arg);
}

bool PdfEditor::open(const QString &path, const QString &password)
{
    close();
    m_error.clear();
    if (!m_ctx) {
        m_error = "Could not start the PDF engine.";
        return false;
    }

    const QByteArray pathUtf8 = path.toUtf8();
    const QByteArray passUtf8 = password.toUtf8();
    const char *cPath = pathUtf8.constData();
    const char *cPass = passUtf8.constData();

    pdf_document *doc = nullptr;
    int signatureCount = 0;
    fz_var(doc);
    fz_var(signatureCount);

    fz_try(m_ctx)
    {
        doc = pdf_open_document(m_ctx, cPath);
        if (fz_needs_password(m_ctx, &doc->super)
            && !fz_authenticate_password(m_ctx, &doc->super, cPass))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Incorrect or missing password");
        pdf_obj *fields = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, doc), "Root/AcroForm/Fields");
        pdf_obj *names[] = { PDF_NAME(FT), nullptr };
        pdf_obj *inherited[] = { nullptr, nullptr };
        pdf_walk_tree(m_ctx, fields, PDF_NAME(Kids), countSignedSignatureFields, nullptr,
                      &signatureCount, names, inherited);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        pdf_drop_document(m_ctx, doc);
        return false;
    }

    m_doc = doc;
    m_path = path;
    m_hasDigitalSignatures = signatureCount > 0;
    return true;
}

int PdfEditor::pageCount()
{
    if (!m_doc)
        return -1;

    int count = -1;
    fz_var(count);
    fz_try(m_ctx)
    {
        count = pdf_count_pages(m_ctx, m_doc);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return -1;
    }
    return count;
}

QVector<QSizeF> PdfEditor::pageSizes()
{
    m_error.clear();
    QVector<QSizeF> sizes;
    const int count = pageCount();
    if (count < 0)
        return sizes;
    sizes.reserve(count);
    fz_try(m_ctx)
    {
        for (int page = 0; page < count; ++page) {
            pdf_obj *pageObject = pdf_lookup_page_obj(m_ctx, m_doc, page);
            fz_rect box = fz_empty_rect;
            fz_matrix ctm = fz_identity;
            pdf_page_obj_transform(m_ctx, pageObject, &box, &ctm);
            box = fz_transform_rect(box, ctm);
            const QSizeF size(box.x1 - box.x0, box.y1 - box.y0);
            if (size.isEmpty())
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Page has no size.");
            sizes.append(size);
        }
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return {};
    }
    return sizes;
}

QVector<PdfEditor::Link> PdfEditor::linksOnPage(int pageIndex)
{
    QVector<Link> links;
    m_error.clear();
    if (!m_doc) {
        m_error = QStringLiteral("No document is open.");
        return links;
    }

    fz_page *page = nullptr;
    fz_link *pageLinks = nullptr;
    fz_var(page);
    fz_var(pageLinks);
    fz_var(links);
    fz_try(m_ctx)
    {
        page = fz_load_page(m_ctx, &m_doc->super, pageIndex);
        pageLinks = fz_load_links(m_ctx, page);
        for (fz_link *item = pageLinks; item; item = item->next) {
            links.append(Link());
            Link &link = links.last();
            link.bounds = QRectF(item->rect.x0, item->rect.y0,
                                 item->rect.x1 - item->rect.x0,
                                 item->rect.y1 - item->rect.y0);
            if (item->uri) {
                if (fz_is_external_link(m_ctx, item->uri)) {
                    link.url = QUrl(QString::fromUtf8(item->uri));
                } else {
                    float x = 0.0f;
                    float y = 0.0f;
                    const fz_location destination =
                        fz_resolve_link(m_ctx, &m_doc->super, item->uri, &x, &y);
                    link.page = fz_page_number_from_location(
                        m_ctx, &m_doc->super, destination);
                    link.location = QPointF(x, y);
                }
            }
        }
    }
    fz_always(m_ctx)
    {
        fz_drop_link(m_ctx, pageLinks);
        if (page)
            fz_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx)
    {
        links.clear();
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
    }
    return links;
}

QVector<PdfEditor::SearchResult> PdfEditor::search(
    const QString &text, const std::function<bool()> &isCancelled)
{
    QVector<SearchResult> results;
    m_error.clear();
    if (!m_doc) {
        m_error = QStringLiteral("No document is open.");
        return results;
    }
    const QString needleText = text.trimmed();
    if (needleText.isEmpty())
        return results;

    const QByteArray needle = needleText.toUtf8();
    const QString contextNeedle = needleText.simplified();
    const int count = pageCount();
    if (count < 0)
        return results;

    fz_var(results);
    for (int pageIndex = 0; pageIndex < count; ++pageIndex) {
        if (isCancelled && isCancelled())
            return {};

        fz_page *page = nullptr;
        fz_stext_page *textPage = nullptr;
        char *fullText = nullptr;
        QString pageText;
        SearchQuadGroups groups;
        fz_var(page);
        fz_var(textPage);
        fz_var(fullText);
        fz_var(pageText);
        fz_var(groups);
        fz_try(m_ctx)
        {
            page = fz_load_page(m_ctx, &m_doc->super, pageIndex);
            textPage = fz_new_stext_page_from_page(m_ctx, page, nullptr);
            fz_search_stext_page_cb(m_ctx, textPage, needle.constData(),
                                    collectSearchQuads, &groups);
            if (!groups.hits.empty()) {
                const fz_rect bounds = fz_bound_page(m_ctx, page);
                fullText = fz_copy_selection(
                    m_ctx, textPage, fz_make_point(bounds.x0, bounds.y0),
                    fz_make_point(bounds.x1, bounds.y1), 0);
                pageText = QString::fromUtf8(fullText ? fullText : "").simplified();
            }
        }
        fz_always(m_ctx)
        {
            fz_free(m_ctx, fullText);
            fz_drop_stext_page(m_ctx, textPage);
            fz_drop_page(m_ctx, page);
        }
        fz_catch(m_ctx)
        {
            results.clear();
            m_error = QString::fromUtf8(fz_caught_message(m_ctx));
            return results;
        }

        int searchOffset = 0;
        for (const std::vector<fz_quad> &hit : groups.hits) {
            if (hit.empty())
                continue;
            SearchResult result;
            result.page = pageIndex;
            for (const fz_quad &quad : hit) {
                const QRectF rect = quadBounds(quad);
                result.rectangles.append(rect);
                if (result.rectangles.size() == 1)
                    result.location = rect.topLeft();
            }
            const int matchIndex = pageText.indexOf(
                contextNeedle, searchOffset, Qt::CaseInsensitive);
            if (matchIndex >= 0) {
                result.contextBefore = pageText.mid(qMax(0, matchIndex - 48),
                                                    qMin(48, matchIndex));
                result.contextAfter = pageText.mid(
                    matchIndex + contextNeedle.size(), 48);
                searchOffset = matchIndex + contextNeedle.size();
            }
            results.append(std::move(result));
        }
    }
    return results;
}

QVector<PdfEditor::Bookmark> PdfEditor::bookmarks()
{
    QVector<Bookmark> result;
    m_error.clear();
    if (!m_doc) {
        m_error = QStringLiteral("No document is open.");
        return result;
    }

    fz_outline *outline = nullptr;
    fz_var(outline);
    fz_var(result);
    fz_try(m_ctx)
    {
        outline = fz_load_outline(m_ctx, &m_doc->super);
        const auto appendItems = [this](auto &&self, fz_outline *item,
                                         QVector<Bookmark> &items) -> void {
            for (; item; item = item->next) {
                items.append(Bookmark());
                Bookmark &bookmark = items.last();
                bookmark.title = QString::fromUtf8(item->title ? item->title : "");
                bookmark.page = fz_page_number_from_location(
                    m_ctx, &m_doc->super, item->page);
                bookmark.location = QPointF(item->x, item->y);
                self(self, item->down, bookmark.children);
            }
        };
        appendItems(appendItems, outline, result);
    }
    fz_always(m_ctx)
    {
        fz_drop_outline(m_ctx, outline);
    }
    fz_catch(m_ctx)
    {
        result.clear();
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
    }
    return result;
}

PdfEditor::TextSelection PdfEditor::selectText(int pageIndex, const QPointF &start,
                                               const QPointF &end, bool snapToWords)
{
    TextSelection selection;
    m_error.clear();
    if (!m_doc) {
        m_error = QStringLiteral("No document is open.");
        return selection;
    }

    if (!cacheSelectionTextPage(pageIndex))
        return selection;

    fz_stext_page *const textPage = m_selectionTextCache.front()->page;
    char *text = nullptr;
    constexpr int kMaxSelectionQuads = 65536;
    static thread_local std::vector<fz_quad> quads;
    if (quads.size() != kMaxSelectionQuads)
        quads.resize(kMaxSelectionQuads);
    fz_var(text);
    fz_try(m_ctx)
    {
        fz_point a = fz_make_point(float(start.x()), float(start.y()));
        fz_point b = fz_make_point(float(end.x()), float(end.y()));
        if (snapToWords)
            fz_snap_selection(m_ctx, textPage, &a, &b, FZ_SELECT_WORDS);
        text = fz_copy_selection(m_ctx, textPage, a, b, 0);

        const int count = fz_highlight_selection(
            m_ctx, textPage, a, b, quads.data(), int(quads.size()));
        selection.text = QString::fromUtf8(text ? text : "");
        selection.bounds.reserve(qMax(0, count));
        for (int i = 0; i < count; ++i)
            selection.bounds.append(quadPolygon(quads[size_t(i)]));
    }
    fz_always(m_ctx)
    {
        fz_free(m_ctx, text);
    }
    fz_catch(m_ctx)
    {
        selection = {};
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
    }
    return selection;
}

PdfEditor::TextSelection PdfEditor::selectWord(int pageIndex, const QPointF &point)
{
    return selectText(pageIndex, point, point, true);
}

bool PdfEditor::saveAs(const QString &path, bool removeUnused,
                       Encryption encryption, const QString &password)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    const QByteArray pathUtf8 = path.toUtf8();
    const QByteArray passUtf8 = password.toUtf8();
    const char *cPath = pathUtf8.constData();
    pdf_write_options opts = pdf_default_write_options;

    if (removeUnused)
        opts.do_garbage = 2;

    if (!applyEncryption(opts, encryption, passUtf8, &m_error))
        return false;

    fz_try(m_ctx)
    {
        pdf_save_document(m_ctx, m_doc, cPath, &opts);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::rotatePage(int pageIndex, int deltaDegrees)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    clearSelectionTextCache();
    fz_try(m_ctx)
    {
        pdf_obj *pageObj = pdf_lookup_page_obj(m_ctx, m_doc, pageIndex);

        const int current = pdf_to_int(m_ctx,
            pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(Rotate)));

        const int updated = ((current + deltaDegrees) % 360 + 360) % 360;

        pdf_dict_put_int(m_ctx, pageObj, PDF_NAME(Rotate), updated);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::deletePage(int pageIndex)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    clearSelectionTextCache();
    fz_try(m_ctx)
    {
        const int count = pdf_count_pages(m_ctx, m_doc);
        if (pageIndex < 0 || pageIndex >= count)
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "That page does not exist.");
        if (count <= 1)
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "A PDF must keep at least one page.");

        updateBookmarksForPageChange(m_ctx, m_doc, pageIndex, false);
        pdf_delete_page(m_ctx, m_doc, pageIndex);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::movePage(int fromIndex, int toIndex)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    int count = 0;
    fz_var(count);
    fz_try(m_ctx)
    {
        count = pdf_count_pages(m_ctx, m_doc);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }

    if (fromIndex < 0 || fromIndex >= count || toIndex < 0 || toIndex >= count) {
        m_error = "That page does not exist.";
        return false;
    }
    if (fromIndex == toIndex)
        return true;

    clearSelectionTextCache();
    std::vector<int> order;
    for (int i = 0; i < count; ++i) {
        if (i != fromIndex)
            order.push_back(i);
    }
    order.insert(order.begin() + toIndex, fromIndex);
    const int *pages = order.data();

    fz_try(m_ctx)
    {
        updateBookmarksForPageChange(m_ctx, m_doc, -1, true);
        pdf_rearrange_pages(m_ctx, m_doc, count, pages, PDF_CLEAN_STRUCTURE_DROP);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::optimizeAs(const QString &path, Encryption encryption,
                           const QString &password)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    const QByteArray pathUtf8 = path.toUtf8();
    const QByteArray passUtf8 = password.toUtf8();
    pdf_write_options opts = pdf_default_write_options;
    opts.do_garbage = 3;
    opts.do_compress = 1;
    opts.do_compress_images = 1;
    opts.do_compress_fonts = 1;

    if (!applyEncryption(opts, encryption, passUtf8, &m_error))
        return false;

    fz_try(m_ctx)
    {
        pdf_save_document(m_ctx, m_doc, pathUtf8.constData(), &opts);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::redactAs(const QString &path, const QVector<RedactionArea> &areas,
                         Encryption encryption, const QString &password)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (areas.isEmpty()) {
        m_error = "There are no redaction areas to apply.";
        return false;
    }

    int pageCount = 0;
    fz_try(m_ctx)
    {
        pageCount = pdf_count_pages(m_ctx, m_doc);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }

    QHash<int, QVector<QRectF>> areasByPage;
    for (const RedactionArea &area : areas) {
        const QRectF &bounds = area.bounds;
        if (area.page < 0 || area.page >= pageCount
            || !std::isfinite(bounds.x()) || !std::isfinite(bounds.y())
            || !std::isfinite(bounds.width()) || !std::isfinite(bounds.height())
            || qFuzzyIsNull(bounds.width()) || qFuzzyIsNull(bounds.height())) {
            m_error = "A redaction area is invalid or refers to a page that does not exist.";
            return false;
        }
        areasByPage[area.page].append(bounds.normalized());
    }

    clearSelectionTextCache();
    for (auto it = areasByPage.cbegin(); it != areasByPage.cend(); ++it) {
        pdf_page *page = nullptr;
        pdf_annot *annot = nullptr;
        fz_var(page);
        fz_var(annot);
        fz_try(m_ctx)
        {
            page = pdf_load_page(m_ctx, m_doc, it.key());
            const fz_rect pageBounds = fz_bound_page(m_ctx, &page->super);
            for (const QRectF &bounds : it.value()) {
                fz_rect redactBounds = fz_make_rect(
                    float(bounds.left()), float(bounds.top()),
                    float(bounds.right()), float(bounds.bottom()));
                redactBounds = fz_intersect_rect(redactBounds, pageBounds);
                if (fz_is_empty_rect(redactBounds))
                    fz_throw(m_ctx, FZ_ERROR_GENERIC,
                             "A redaction area is outside page %d.", it.key() + 1);

                annot = pdf_create_annot(m_ctx, page, PDF_ANNOT_REDACT);
                pdf_set_annot_rect(m_ctx, annot, redactBounds);
                pdf_update_annot(m_ctx, annot);
                pdf_drop_annot(m_ctx, annot);
                annot = nullptr;
            }

            pdf_redact_options options = {};
            options.black_boxes = 1;
            options.image_method = PDF_REDACT_IMAGE_REMOVE;
            options.line_art = PDF_REDACT_LINE_ART_REMOVE_IF_TOUCHED;
            options.text = PDF_REDACT_TEXT_REMOVE;
            pdf_redact_page(m_ctx, m_doc, page, &options);
        }
        fz_always(m_ctx)
        {
            if (annot)
                pdf_drop_annot(m_ctx, annot);
            if (page)
                fz_drop_page(m_ctx, &page->super);
        }
        fz_catch(m_ctx)
        {
            m_error = QString::fromUtf8(fz_caught_message(m_ctx));
            return false;
        }
    }

    const QByteArray pathUtf8 = path.toUtf8();
    const QByteArray passUtf8 = password.toUtf8();
    pdf_write_options options = pdf_default_write_options;
    options.do_garbage = 3;
    options.do_compress = 1;
    options.do_compress_images = 1;
    options.do_compress_fonts = 1;

    if (!applyEncryption(options, encryption, passUtf8, &m_error))
        return false;

    fz_try(m_ctx)
    {
        pdf_save_document(m_ctx, m_doc, pathUtf8.constData(), &options);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::exportPages(const QStringList &outputPaths, const QString &format,
                            int firstPage, int resolution)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (format != QLatin1String("png") && format != QLatin1String("svg")) {
        m_error = "The requested export format is not supported.";
        return false;
    }
    const int totalPages = pageCount();
    if (totalPages < 0)
        return false;
    if (outputPaths.isEmpty() || firstPage < 0 || firstPage >= totalPages
        || outputPaths.size() > totalPages - firstPage
        || (format == QLatin1String("png") && resolution <= 0)) {
        m_error = "The requested page range or export settings are invalid.";
        return false;
    }
    for (const QString &path : outputPaths) {
        if (path.trimmed().isEmpty()) {
            m_error = "An export output path is empty.";
            return false;
        }
    }

    const QByteArray formatUtf8 = format.toUtf8();
    for (int i = 0; i < outputPaths.size(); ++i) {
        const QByteArray outputPath = outputPaths.at(i).toUtf8();
        const QByteArray options = format == QLatin1String("png")
            ? QStringLiteral("resolution=%1").arg(resolution).toUtf8()
            : QByteArray();
        fz_page *page = nullptr;
        fz_document_writer *writer = nullptr;
        fz_device *device = nullptr;
        fz_var(page);
        fz_var(writer);
        fz_var(device);

        fz_try(m_ctx)
        {
            page = fz_load_page(m_ctx, &m_doc->super, firstPage + i);
            const fz_rect bounds = fz_bound_page(m_ctx, page);
            writer = fz_new_document_writer(m_ctx, outputPath.constData(),
                                            formatUtf8.constData(),
                                            options.isEmpty() ? nullptr : options.constData());
            device = fz_begin_page(m_ctx, writer, bounds);
            fz_run_page(m_ctx, page, device, fz_identity, nullptr);
            fz_end_page(m_ctx, writer);
            device = nullptr;
            fz_close_document_writer(m_ctx, writer);
        }
        fz_always(m_ctx)
        {
            if (writer)
                fz_drop_document_writer(m_ctx, writer);
            if (page)
                fz_drop_page(m_ctx, page);
        }
        fz_catch(m_ctx)
        {
            m_error = QStringLiteral("Could not export page %1 to %2: %3")
                          .arg(firstPage + i + 1)
                          .arg(outputPaths.at(i),
                               QString::fromUtf8(fz_caught_message(m_ctx)));
            return false;
        }
    }
    return true;
}

bool PdfEditor::keepOnlyPages(int firstIndex, int lastIndex)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    int count = 0;
    fz_var(count);
    fz_try(m_ctx)
    {
        count = pdf_count_pages(m_ctx, m_doc);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }

    if (firstIndex < 0 || lastIndex >= count || firstIndex > lastIndex) {
        m_error = "That page range is not valid.";
        return false;
    }

    clearSelectionTextCache();
    std::vector<int> keep;
    for (int i = firstIndex; i <= lastIndex; ++i)
        keep.push_back(i);
    const int *pages = keep.data();
    const int keepCount = int(keep.size());

    fz_try(m_ctx)
    {
        pdf_rearrange_pages(m_ctx, m_doc, keepCount, pages, PDF_CLEAN_STRUCTURE_DROP);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::insertPagesFrom(const QString &sourcePath, int insertAt)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    const QByteArray pathUtf8 = sourcePath.toUtf8();
    const char *cPath = pathUtf8.constData();

    clearSelectionTextCache();
    pdf_document *src = nullptr;
    pdf_graft_map *map = nullptr;
    fz_var(src);
    fz_var(map);

    fz_try(m_ctx)
    {
        src = pdf_open_document(m_ctx, cPath);
        if (fz_needs_password(m_ctx, &src->super))
            fz_throw(m_ctx, FZ_ERROR_GENERIC,
                     "The PDF to insert is password-protected, which is not supported yet.");

        const int destCount = pdf_count_pages(m_ctx, m_doc);
        const int srcCount = pdf_count_pages(m_ctx, src);
        if (insertAt < 0 || insertAt > destCount)
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "That position is not valid.");

        map = pdf_new_graft_map(m_ctx, m_doc);
        for (int i = 0; i < srcCount; ++i)
            pdf_graft_mapped_page(m_ctx, map, insertAt + i, src, i);
    }
    fz_always(m_ctx)
    {
        if (map)
            pdf_drop_graft_map(m_ctx, map);
        if (src)
            pdf_drop_document(m_ctx, src);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::highlightText(const QString &text, QList<int> *changedPages,
                              const std::function<bool(int, int)> &progress)
{
    if (changedPages)
        changedPages->clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (text.trimmed().isEmpty()) {
        m_error = "Nothing to search for.";
        return false;
    }

    const QByteArray needleUtf8 = text.toUtf8();
    const char *needle = needleUtf8.constData();

    int count = 0;
    fz_var(count);
    fz_try(m_ctx)
    {
        count = pdf_count_pages(m_ctx, m_doc);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }

    constexpr int kMaxHitsPerPage = 65536;
    constexpr int kSearchCapacity = kMaxHitsPerPage + 1;
    std::vector<fz_quad> quads(kSearchCapacity);
    std::vector<int> marks(kSearchCapacity);
    clearSelectionTextCache();
    for (int pageIndex = 0; pageIndex < count; ++pageIndex) {
        if (progress && !progress(pageIndex, count)) {
            m_error = "Highlighting was cancelled.";
            return false;
        }

        pdf_page *page = nullptr;
        pdf_annot *annot = nullptr;
        int hits = 0;
        fz_var(page);
        fz_var(annot);
        fz_var(hits);

        fz_try(m_ctx)
        {
            page = pdf_load_page(m_ctx, m_doc, pageIndex);
            hits = fz_search_page(m_ctx, &page->super, needle,
                                  marks.data(), quads.data(), kSearchCapacity);
            if (hits > kMaxHitsPerPage) {
                fz_throw(m_ctx, FZ_ERROR_GENERIC,
                         "Page %d has more than %d matches; highlighting was stopped.",
                         pageIndex + 1, kMaxHitsPerPage);
            }
            if (hits > 0) {
                annot = pdf_create_annot(m_ctx, page, PDF_ANNOT_HIGHLIGHT);
                const float yellow[3] = { 1.0f, 0.92f, 0.0f };
                pdf_set_annot_color(m_ctx, annot, 3, yellow);
                pdf_set_annot_quad_points(m_ctx, annot, hits, quads.data());
                pdf_update_annot(m_ctx, annot);
            }
        }
        fz_always(m_ctx)
        {
            if (annot)
                pdf_drop_annot(m_ctx, annot);
            if (page)
                fz_drop_page(m_ctx, &page->super);
        }
        fz_catch(m_ctx)
        {
            m_error = QString::fromUtf8(fz_caught_message(m_ctx));
            return false;
        }

        if (hits > 0 && changedPages)
            changedPages->append(pageIndex);
    }

    return true;
}

bool PdfEditor::addTextBox(int pageIndex, const QRectF &box, const TextBoxContent &content)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    const TextBoxRun lead = content.leadingRun();
    const QByteArray textUtf8 = content.plainText().toUtf8();
    const QByteArray fontUtf8 =
        AnnotationFonts::pdfName(lead.family, lead.bold, lead.italic).toUtf8();
    const QByteArray annotationName =
        QString::fromLatin1(kTextAnnotPrefix)
        .append(QUuid::createUuid().toString(QUuid::WithoutBraces)).toUtf8();
    const char *cText = textUtf8.constData();
    const char *cFont = fontUtf8.constData();
    const bool rich = needsRichText(content, lead);
    const int quadding = quaddingFor(content.alignment);
    const QByteArray richUtf8 = rich ? richTextFor(content) : QByteArray();
    const float fontSize = float(lead.sizePoints);
    const float color[3] = { float(lead.color.redF()), float(lead.color.greenF()),
                             float(lead.color.blueF()) };
    const fz_rect rect = fz_make_rect(float(box.left()), float(box.top()),
                                      float(box.right()), float(box.bottom()));

    clearSelectionTextCache();
    pdf_page *page = nullptr;
    pdf_annot *annot = nullptr;
    fz_var(page);
    fz_var(annot);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);

        annot = pdf_create_annot(m_ctx, page, PDF_ANNOT_FREE_TEXT);
        pdf_dict_puts_drop(m_ctx, pdf_annot_obj(m_ctx, annot), "NM",
                           pdf_new_text_string(m_ctx, annotationName.constData()));
        pdf_set_annot_rect(m_ctx, annot, rect);
        // No border: its width would otherwise inset the text from the box.
        pdf_set_annot_border(m_ctx, annot, 0.0f);
        pdf_set_annot_default_appearance(m_ctx, annot, cFont, fontSize, 3, color);
        pdf_set_annot_contents(m_ctx, annot, cText);
        pdf_dict_puts_drop(m_ctx, pdf_annot_obj(m_ctx, annot), "Q",
                           pdf_new_int(m_ctx, quadding));
        if (rich)
            pdf_dict_puts_drop(m_ctx, pdf_annot_obj(m_ctx, annot), "RC",
                               pdf_new_text_string(m_ctx, richUtf8.constData()));
        pdf_update_annot(m_ctx, annot);
    }
    fz_always(m_ctx)
    {
        if (annot)
            pdf_drop_annot(m_ctx, annot);
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::textAnnotationAt(int pageIndex, const QPointF &point,
                                 int *annotationId, QRectF *bounds, TextBoxContent *content)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (!annotationId || !bounds || !content) {
        m_error = "No text annotation result was provided.";
        return false;
    }

    bool mayHaveAppAnnot = true;
    fz_var(mayHaveAppAnnot);
    fz_try(m_ctx)
    {
        mayHaveAppAnnot = pageHasAppAnnot(m_ctx, m_doc, pageIndex, kTextAnnotPrefix);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!mayHaveAppAnnot)
        return false;

    pdf_page *page = nullptr;
    bool found = false;
    int foundId = 0;
    int quadding = 0;
    double fontSize = 12.0;
    QRectF foundBounds;
    QString contentsText;
    QString fontName;
    QString richString;
    QColor color(Qt::black);
    fz_var(page);
    fz_var(found);
    fz_var(foundId);
    fz_var(quadding);
    fz_var(fontSize);
    fz_var(foundBounds);
    fz_var(contentsText);
    fz_var(fontName);
    fz_var(richString);
    fz_var(color);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (pdf_annot *annot = pdf_first_annot(m_ctx, page); annot;
             annot = pdf_next_annot(m_ctx, annot)) {
            if (pdf_annot_type(m_ctx, annot) != PDF_ANNOT_FREE_TEXT
                || !isAppTextAnnotation(m_ctx, annot))
                continue;

            const fz_rect rect = pdf_annot_rect(m_ctx, annot);
            if (point.x() < rect.x0 || point.x() > rect.x1
                || point.y() < rect.y0 || point.y() > rect.y1)
                continue;

            foundBounds.setCoords(rect.x0, rect.y0, rect.x1, rect.y1);
            foundId = pdf_to_num(m_ctx, pdf_annot_obj(m_ctx, annot));
            const char *contents = pdf_annot_contents(m_ctx, annot);
            contentsText = QString::fromUtf8(contents ? contents : "");

            const char *appearanceFont = nullptr;
            float appearanceSize = 12.0f;
            float appearanceColor[4] = { 0, 0, 0, 1 };
            int colorComponents = 0;
            pdf_annot_default_appearance(m_ctx, annot, &appearanceFont,
                                         &appearanceSize, &colorComponents,
                                         appearanceColor);
            fontName = QString::fromLatin1(appearanceFont ? appearanceFont : "Helv");
            fontSize = appearanceSize;

            pdf_obj *rich = pdf_dict_gets(m_ctx, pdf_annot_obj(m_ctx, annot), "RC");
            if (rich && pdf_is_string(m_ctx, rich))
                richString = QString::fromUtf8(pdf_to_text_string(m_ctx, rich));
            quadding = pdf_to_int(
                m_ctx, pdf_dict_gets(m_ctx, pdf_annot_obj(m_ctx, annot), "Q"));

            if (colorComponents == 1) {
                const int gray = qRound(appearanceColor[0] * 255.0f);
                color = QColor(gray, gray, gray);
            } else if (colorComponents >= 3) {
                color = QColor(qRound(appearanceColor[0] * 255.0f),
                               qRound(appearanceColor[1] * 255.0f),
                               qRound(appearanceColor[2] * 255.0f));
            } else {
                color = Qt::black;
            }
            found = true;
            break;
        }
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found)
        return false;

    TextBoxRun base;
    base.family = AnnotationFonts::family(fontName);
    base.bold = AnnotationFonts::isBold(fontName);
    base.italic = AnnotationFonts::isItalic(fontName);
    base.sizePoints = fontSize;
    base.color = color;

    int alignment = quadding;
    if (richString.contains(QLatin1String("text-align:justify")))
        alignment = 3;

    TextBoxContent result;
    result.alignment = alignment >= 1 && alignment <= 3 ? alignment : 0;

    QVector<TextBoxRun> runs;
    QVector<ListFormat::Item> lists;
    if (!richString.isEmpty() && parseRichText(richString, base, &runs, &lists)) {
        result.runs = runs;
        result.lists = lists;
        result.normalize();
        if (result.plainText() != contentsText) {
            result.runs.clear();
            result.lists.clear();
        }
    }
    if (result.runs.isEmpty()) {
        base.underline = richString.contains(QLatin1String("underline"));
        base.text = contentsText;
        result.runs.append(base);
    }

    *annotationId = foundId;
    *bounds = foundBounds;
    *content = result;
    return true;
}

namespace {

bool sameTextAnnotation(fz_context *ctx, pdf_annot *annot, int annotationId,
                        const QString &text)
{
    if (pdf_annot_type(ctx, annot) != PDF_ANNOT_FREE_TEXT
        || !isAppTextAnnotation(ctx, annot)
        || pdf_to_num(ctx, pdf_annot_obj(ctx, annot)) != annotationId)
        return false;
    const char *contents = pdf_annot_contents(ctx, annot);
    return QString::fromUtf8(contents ? contents : "") == text;
}

}

bool PdfEditor::updateTextAnnotation(int pageIndex, int annotationId,
                                     const QString &oldText, const TextBoxContent &content)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    const QString newText = content.plainText();
    if (content.bodyText().trimmed().isEmpty()) {
        m_error = "Text cannot be empty.";
        return false;
    }

    const TextBoxRun lead = content.leadingRun();
    const QByteArray newTextUtf8 = newText.toUtf8();
    const bool rich = needsRichText(content, lead);
    const int quadding = quaddingFor(content.alignment);
    const QByteArray richUtf8 = rich ? richTextFor(content) : QByteArray();
    const QByteArray fontUtf8 =
        AnnotationFonts::pdfName(lead.family, lead.bold, lead.italic).toUtf8();
    const float fontSize = float(lead.sizePoints);
    const float color[3] = { float(lead.color.redF()), float(lead.color.greenF()),
                             float(lead.color.blueF()) };
    clearSelectionTextCache();
    pdf_page *page = nullptr;
    bool found = false;
    fz_var(page);
    fz_var(found);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (pdf_annot *annot = pdf_first_annot(m_ctx, page); annot;
             annot = pdf_next_annot(m_ctx, annot)) {
            if (!sameTextAnnotation(m_ctx, annot, annotationId, oldText))
                continue;
            pdf_set_annot_default_appearance(m_ctx, annot, fontUtf8.constData(),
                                             fontSize, 3, color);
            pdf_set_annot_contents(m_ctx, annot, newTextUtf8.constData());
            pdf_dict_puts_drop(m_ctx, pdf_annot_obj(m_ctx, annot), "Q",
                               pdf_new_int(m_ctx, quadding));
            if (rich)
                pdf_dict_puts_drop(m_ctx, pdf_annot_obj(m_ctx, annot), "RC",
                                   pdf_new_text_string(m_ctx, richUtf8.constData()));
            else
                pdf_dict_dels(m_ctx, pdf_annot_obj(m_ctx, annot), "RC");
            pdf_update_annot(m_ctx, annot);
            found = true;
            break;
        }
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found)
        m_error = "The selected text annotation could not be found.";
    return found;
}

bool PdfEditor::setTextAnnotationBounds(int pageIndex, int annotationId,
                                        const QString &text, const QRectF &bounds)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (bounds.width() <= 0 || bounds.height() <= 0) {
        m_error = "The text box dimensions must be positive.";
        return false;
    }

    const fz_rect rect = fz_make_rect(float(bounds.left()), float(bounds.top()),
                                      float(bounds.right()), float(bounds.bottom()));
    clearSelectionTextCache();
    pdf_page *page = nullptr;
    bool found = false;
    fz_var(page);
    fz_var(found);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (pdf_annot *annot = pdf_first_annot(m_ctx, page); annot;
             annot = pdf_next_annot(m_ctx, annot)) {
            if (!sameTextAnnotation(m_ctx, annot, annotationId, text))
                continue;
            pdf_set_annot_rect(m_ctx, annot, rect);
            pdf_update_annot(m_ctx, annot);
            found = true;
            break;
        }
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found)
        m_error = "The selected text annotation could not be found.";
    return found;
}

bool PdfEditor::deleteTextAnnotation(int pageIndex, int annotationId, const QString &text)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    clearSelectionTextCache();
    pdf_page *page = nullptr;
    bool found = false;
    fz_var(page);
    fz_var(found);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (pdf_annot *annot = pdf_first_annot(m_ctx, page); annot;
             annot = pdf_next_annot(m_ctx, annot)) {
            if (!sameTextAnnotation(m_ctx, annot, annotationId, text))
                continue;
            pdf_delete_annot(m_ctx, page, annot);
            found = true;
            break;
        }
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found)
        m_error = "The selected text annotation could not be found.";
    return found;
}

bool PdfEditor::addInkStroke(int pageIndex, const QVector<QPointF> &points,
                             float red, float green, float blue, double width, double opacity)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (points.size() < 2) {
        m_error = "The stroke is too short.";
        return false;
    }

    std::vector<fz_point> stroke;
    stroke.reserve(points.size());
    for (const QPointF &p : points)
        stroke.push_back(fz_make_point(float(p.x()), float(p.y())));
    const int count = int(stroke.size());
    const float color[3] = { red, green, blue };

    clearSelectionTextCache();
    pdf_page *page = nullptr;
    pdf_annot *annot = nullptr;
    fz_var(page);
    fz_var(annot);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);

        annot = pdf_create_annot(m_ctx, page, PDF_ANNOT_INK);
        pdf_set_annot_color(m_ctx, annot, 3, color);
        pdf_set_annot_border(m_ctx, annot, float(width));
        pdf_set_annot_opacity(m_ctx, annot, float(opacity));
        pdf_add_annot_ink_list(m_ctx, annot, count, stroke.data());
        pdf_update_annot(m_ctx, annot);
    }
    fz_always(m_ctx)
    {
        if (annot)
            pdf_drop_annot(m_ctx, annot);
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::inkStrokesOnPage(int pageIndex, QVector<InkStroke> *strokes)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (!strokes) {
        m_error = "No ink stroke result was provided.";
        return false;
    }

    QVector<InkStroke> result;
    InkStroke stroke;
    pdf_page *page = nullptr;
    fz_var(result);
    fz_var(stroke);
    fz_var(page);
    fz_try(m_ctx)
    {
        const int count = pdf_count_pages(m_ctx, m_doc);
        if (pageIndex < 0 || pageIndex >= count)
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "That page does not exist.");

        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (pdf_annot *annot = pdf_first_annot(m_ctx, page); annot;
             annot = pdf_next_annot(m_ctx, annot)) {
            if (pdf_annot_type(m_ctx, annot) != PDF_ANNOT_INK)
                continue;

            const double width = qMax(0.0, double(pdf_annot_border_width(m_ctx, annot)));
            const int strokeCount = pdf_annot_ink_list_count(m_ctx, annot);
            for (int strokeIndex = 0; strokeIndex < strokeCount; ++strokeIndex) {
                stroke = InkStroke();
                stroke.widthPoints = width;
                const int vertexCount = pdf_annot_ink_list_stroke_count(
                    m_ctx, annot, strokeIndex);
                stroke.points.reserve(vertexCount);
                for (int vertex = 0; vertex < vertexCount; ++vertex) {
                    const fz_point point = pdf_annot_ink_list_stroke_vertex(
                        m_ctx, annot, strokeIndex, vertex);
                    stroke.points.append(QPointF(point.x, point.y));
                }
                if (!stroke.points.isEmpty())
                    result.append(std::move(stroke));
            }
        }
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }

    *strokes = std::move(result);
    return true;
}

bool PdfEditor::eraseInk(int pageIndex, const QVector<QPointF> &path, double radius,
                         int *annotationsRemoved)
{
    if (annotationsRemoved)
        *annotationsRemoved = 0;
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (path.isEmpty() || radius <= 0.0) {
        m_error = "The eraser path or size is invalid.";
        return false;
    }

    QVector<LineSegment> pathSegments;
    if (path.size() == 1) {
        pathSegments.append({ path.first(), path.first(),
                              segmentBounds(path.first(), path.first()) });
    } else {
        pathSegments.reserve(path.size() - 1);
        for (int point = 1; point < path.size(); ++point) {
            const QPointF start = path.at(point - 1);
            const QPointF end = path.at(point);
            pathSegments.append({ start, end, segmentBounds(start, end) });
        }
    }
    ErasePathIndex erasePath(std::move(pathSegments));

    pdf_page *page = nullptr;
    pdf_annot *annot = nullptr;
    pdf_annot *next = nullptr;
    int count = 0;
    int removed = 0;
    std::vector<fz_point> vertices;
    std::vector<int> keptStrokeCounts;
    std::vector<fz_point> keptVertices;
    clearSelectionTextCache();
    fz_var(page);
    fz_var(annot);
    fz_var(next);
    fz_var(count);
    fz_var(removed);
    fz_var(vertices);
    fz_var(keptStrokeCounts);
    fz_var(keptVertices);

    fz_try(m_ctx)
    {
        count = pdf_count_pages(m_ctx, m_doc);
        if (pageIndex < 0 || pageIndex >= count)
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "That page does not exist.");

        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (annot = pdf_first_annot(m_ctx, page); annot; annot = next) {
            next = pdf_next_annot(m_ctx, annot);
            if (pdf_annot_type(m_ctx, annot) != PDF_ANNOT_INK)
                continue;

            keptStrokeCounts.clear();
            keptVertices.clear();
            int removedFromAnnotation = 0;

            const double hitRadius =
                radius + qMax(0.0, double(pdf_annot_border_width(m_ctx, annot))) / 2.0;

            const int strokeCount = pdf_annot_ink_list_count(m_ctx, annot);
            for (int stroke = 0; stroke < strokeCount; ++stroke) {
                readInkStroke(m_ctx, annot, stroke, vertices);
                if (strokeHitsPath(vertices, erasePath, hitRadius)) {
                    ++removedFromAnnotation;
                    continue;
                }
                if (vertices.empty())
                    continue;

                keptStrokeCounts.push_back(int(vertices.size()));
                keptVertices.insert(keptVertices.end(), vertices.begin(), vertices.end());
            }

            if (removedFromAnnotation == 0)
                continue;
            if (keptStrokeCounts.empty()) {
                pdf_delete_annot(m_ctx, page, annot);
            } else {
                pdf_set_annot_ink_list(m_ctx, annot, int(keptStrokeCounts.size()),
                                       keptStrokeCounts.data(), keptVertices.data());
                pdf_update_annot(m_ctx, annot);
            }
            removed += removedFromAnnotation;
        }
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        if (annotationsRemoved)
            *annotationsRemoved = removed;
        return false;
    }

    if (annotationsRemoved)
        *annotationsRemoved = removed;
    return true;
}

bool PdfEditor::addImageStamp(int pageIndex, const QRectF &box, const QByteArray &imageData)
{
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (imageData.isEmpty()) {
        m_error = "There is no image to add.";
        return false;
    }

    const unsigned char *data = reinterpret_cast<const unsigned char *>(imageData.constData());
    const size_t size = size_t(imageData.size());
    const fz_rect rect = fz_make_rect(float(box.left()), float(box.top()),
                                      float(box.right()), float(box.bottom()));
    const QByteArray annotationName =
        QString::fromLatin1(kImageAnnotPrefix)
            .append(QUuid::createUuid().toString(QUuid::WithoutBraces)).toUtf8();

    clearSelectionTextCache();
    pdf_page *page = nullptr;
    pdf_annot *annot = nullptr;
    fz_buffer *buffer = nullptr;
    fz_image *image = nullptr;
    fz_var(page);
    fz_var(annot);
    fz_var(buffer);
    fz_var(image);

    fz_try(m_ctx)
    {
        buffer = fz_new_buffer_from_copied_data(m_ctx, data, size);
        image = fz_new_image_from_buffer(m_ctx, buffer);
        page = pdf_load_page(m_ctx, m_doc, pageIndex);

        annot = pdf_create_annot(m_ctx, page, PDF_ANNOT_STAMP);
        pdf_dict_puts_drop(m_ctx, pdf_annot_obj(m_ctx, annot), "NM",
                           pdf_new_text_string(m_ctx, annotationName.constData()));
        pdf_set_annot_rect(m_ctx, annot, rect);
        pdf_set_annot_stamp_image(m_ctx, annot, image);
        pdf_set_annot_rect(m_ctx, annot, rect);
        pdf_update_annot(m_ctx, annot);
    }
    fz_always(m_ctx)
    {
        if (annot)
            pdf_drop_annot(m_ctx, annot);
        if (image)
            fz_drop_image(m_ctx, image);
        if (buffer)
            fz_drop_buffer(m_ctx, buffer);
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::imageStampAt(int pageIndex, const QPointF &point, ImageStamp *stamp)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (!stamp) {
        m_error = "No image stamp result was provided.";
        return false;
    }

    bool mayHaveAppAnnot = true;
    fz_var(mayHaveAppAnnot);
    fz_try(m_ctx)
    {
        mayHaveAppAnnot = pageHasAppAnnot(m_ctx, m_doc, pageIndex, kImageAnnotPrefix);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!mayHaveAppAnnot)
        return false;

    pdf_page *page = nullptr;
    pdf_annot *annot = nullptr;
    pdf_obj *imageObject = nullptr;
    fz_image *image = nullptr;
    fz_pixmap *previewPixmap = nullptr;
    fz_device *device = nullptr;
    bool found = false;
    QString id;
    QRectF bounds;
    QImage decoded;
    fz_var(page);
    fz_var(annot);
    fz_var(imageObject);
    fz_var(image);
    fz_var(previewPixmap);
    fz_var(device);
    fz_var(found);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (annot = pdf_first_annot(m_ctx, page); annot;
             annot = pdf_next_annot(m_ctx, annot)) {
            if (pdf_annot_type(m_ctx, annot) != PDF_ANNOT_STAMP
                || !isAppImageAnnotation(m_ctx, annot))
                continue;
            const fz_rect rect = pdf_annot_rect(m_ctx, annot);
            if (point.x() < rect.x0 || point.x() > rect.x1
                || point.y() < rect.y0 || point.y() > rect.y1)
                continue;

            const char *name = pdf_to_text_string(
                m_ctx, pdf_dict_gets(m_ctx, pdf_annot_obj(m_ctx, annot), "NM"));
            imageObject = pdf_annot_stamp_image_obj(m_ctx, annot);
            if (!imageObject) {
                m_error = "The selected image annotation has no embedded image.";
                break;
            }
            image = pdf_load_image(m_ctx, m_doc, imageObject);
            const int width = image->w;
            const int height = image->h;
            if (width <= 0 || height <= 0 || rect.x1 <= rect.x0 || rect.y1 <= rect.y0) {
                m_error = "The selected image could not be decoded.";
                break;
            }
            previewPixmap = fz_new_pixmap(m_ctx, fz_device_rgb(m_ctx), width, height,
                                          nullptr, 1);
            fz_clear_pixmap(m_ctx, previewPixmap);
            device = fz_new_draw_device(m_ctx, fz_identity, previewPixmap);
            fz_matrix transform = fz_translate(-rect.x0, -rect.y0);
            transform = fz_post_scale(transform, width / (rect.x1 - rect.x0),
                                      height / (rect.y1 - rect.y0));
            pdf_run_annot(m_ctx, annot, device, transform, nullptr);
            fz_close_device(m_ctx, device);
            QImage wrapper(fz_pixmap_samples(m_ctx, previewPixmap), width, height,
                           int(fz_pixmap_stride(m_ctx, previewPixmap)),
                           QImage::Format_RGBA8888_Premultiplied);
            decoded = wrapper.copy();
            if (decoded.isNull()) {
                m_error = "The selected image could not be decoded.";
                break;
            }
            id = QString::fromUtf8(name);
            bounds = QRectF(rect.x0, rect.y0, rect.x1 - rect.x0, rect.y1 - rect.y0);
            found = true;
            break;
        }
    }
    fz_always(m_ctx)
    {
        if (device)
            fz_drop_device(m_ctx, device);
        if (previewPixmap)
            fz_drop_pixmap(m_ctx, previewPixmap);
        if (image)
            fz_drop_image(m_ctx, image);
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }

    if (!m_error.isEmpty())
        return false;
    if (!found)
        return false;
    stamp->id = id;
    stamp->bounds = bounds;
    stamp->image = decoded;
    return true;
}

bool PdfEditor::setImageStampBounds(int pageIndex, const QString &id,
                                    const QRectF &bounds)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (bounds.width() <= 0.0 || bounds.height() <= 0.0) {
        m_error = "The image bounds must have positive dimensions.";
        return false;
    }

    const QByteArray expectedId = id.toUtf8();
    const fz_rect rect = fz_make_rect(float(bounds.left()), float(bounds.top()),
                                      float(bounds.right()), float(bounds.bottom()));
    pdf_page *page = nullptr;
    pdf_annot *annot = nullptr;
    bool found = false;
    fz_var(page);
    fz_var(annot);
    fz_var(found);
    clearSelectionTextCache();
    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (annot = pdf_first_annot(m_ctx, page); annot;
             annot = pdf_next_annot(m_ctx, annot)) {
            const char *name = pdf_to_text_string(
                m_ctx, pdf_dict_gets(m_ctx, pdf_annot_obj(m_ctx, annot), "NM"));
            if (pdf_annot_type(m_ctx, annot) == PDF_ANNOT_STAMP
                && isAppImageAnnotation(m_ctx, annot)
                && name && expectedId == name) {
                pdf_set_annot_rect(m_ctx, annot, rect);
                pdf_update_annot(m_ctx, annot);
                found = true;
                break;
            }
        }
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found)
        m_error = "The selected image annotation could not be found.";
    return found;
}

bool PdfEditor::deleteImageStamp(int pageIndex, const QString &id)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }

    const QByteArray expectedId = id.toUtf8();
    pdf_page *page = nullptr;
    pdf_annot *annot = nullptr;
    bool found = false;
    fz_var(page);
    fz_var(annot);
    fz_var(found);
    clearSelectionTextCache();
    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        for (annot = pdf_first_annot(m_ctx, page); annot;
             annot = pdf_next_annot(m_ctx, annot)) {
            const char *name = pdf_to_text_string(
                m_ctx, pdf_dict_gets(m_ctx, pdf_annot_obj(m_ctx, annot), "NM"));
            if (pdf_annot_type(m_ctx, annot) == PDF_ANNOT_STAMP
                && isAppImageAnnotation(m_ctx, annot)
                && name && expectedId == name) {
                pdf_delete_annot(m_ctx, page, annot);
                found = true;
                break;
            }
        }
    }
    fz_always(m_ctx)
    {
        if (page)
            fz_drop_page(m_ctx, &page->super);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found)
        m_error = "The selected image annotation could not be found.";
    return found;
}

static float formFieldFontSize(fz_context *ctx, pdf_document *doc, pdf_obj *field)
{
    pdf_obj *appearance = pdf_dict_get_inheritable(ctx, field, PDF_NAME(DA));
    if (!appearance)
        appearance = pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/AcroForm/DA");
    if (!appearance)
        return 12.0f;
    const char *font = nullptr;
    float size = 12.0f;
    int colorComponents = 0;
    float color[4] = {};
    pdf_parse_default_appearance(ctx, pdf_to_str_buf(ctx, appearance), &font, &size,
                                 &colorComponents, color);
    return size;
}

static void readFormFieldStyle(fz_context *ctx, pdf_document *doc, pdf_obj *object,
                               PdfEditor::FormField *field)
{
    pdf_obj *appearance = pdf_dict_get_inheritable(ctx, object, PDF_NAME(DA));
    if (!appearance)
        appearance = pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/AcroForm/DA");
    if (appearance) {
        char font[128] = {};
        float size = 0;
        int n = 0;
        float color[4] = {};
        pdf_parse_default_appearance_unmapped(ctx, pdf_to_str_buf(ctx, appearance),
                                               font, sizeof(font), &size, &n, color);
        const QString name = QString::fromLatin1(font);
        field->fontFamily = AnnotationFonts::family(name);
        if (n == 1)
            field->color = QColor::fromRgbF(qBound(0.0f, color[0], 1.0f), qBound(0.0f, color[0], 1.0f), qBound(0.0f, color[0], 1.0f));
        else if (n == 3)
            field->color = QColor::fromRgbF(qBound(0.0f, color[0], 1.0f), qBound(0.0f, color[1], 1.0f), qBound(0.0f, color[2], 1.0f));
        else if (n == 4)
            field->color = QColor::fromCmykF(qBound(0.0f, color[0], 1.0f), qBound(0.0f, color[1], 1.0f), qBound(0.0f, color[2], 1.0f), qBound(0.0f, color[3], 1.0f));
    }
    const char *caption = pdf_to_text_string(ctx, pdf_dict_getp(ctx, object, "MK/CA"));
    if (caption && std::strcmp(caption, "8") == 0)
        field->checkMark = PdfEditor::CheckMark::Cross;
    else if (caption && std::strcmp(caption, "n") == 0)
        field->checkMark = PdfEditor::CheckMark::Shade;
}

static pdf_obj *editableRadioParent(fz_context *ctx, pdf_obj *object)
{
    pdf_obj *parent = pdf_dict_get(ctx, object, PDF_NAME(Parent));
    if (!parent || !pdf_to_bool(ctx, pdf_dict_gets(ctx, parent, "PDFatHomeRadioGroup"))
        || pdf_dict_get(ctx, parent, PDF_NAME(Parent)))
        return nullptr;
    return parent;
}

static void readRadioGroup(fz_context *ctx, pdf_obj *object, PdfEditor::FormField *field)
{
    pdf_obj *parent = editableRadioParent(ctx, object);
    if (!parent)
        return;
    field->editableRadioGroup = true;
    field->radioOption = QString::fromUtf8(pdf_dict_get_text_string(ctx, object, PDF_NAME(TU)));
    field->radioValue = QString::fromUtf8(pdf_to_name(ctx, pdf_button_field_on_state(ctx, object)));
    pdf_obj *kids = pdf_dict_get(ctx, parent, PDF_NAME(Kids));
    for (int i = 0; i < pdf_array_len(ctx, kids); ++i) {
        pdf_obj *kid = pdf_array_get(ctx, kids, i);
        field->options.append(QString::fromUtf8(pdf_dict_get_text_string(ctx, kid, PDF_NAME(TU))));
        field->optionValues.append(QString::fromUtf8(pdf_to_name(ctx, pdf_button_field_on_state(ctx, kid))));
    }
    pdf_obj *dv = pdf_dict_get(ctx, parent, PDF_NAME(DV));
    field->hasDefaultValue = pdf_is_name(ctx, dv) && !pdf_name_eq(ctx, dv, PDF_NAME(Off));
    if (field->hasDefaultValue)
        field->defaultValue = QString::fromUtf8(pdf_to_name(ctx, dv));
}

static void readListBox(fz_context *ctx, pdf_obj *object, PdfEditor::FormField *field)
{
    field->editableListBox = pdf_to_bool(ctx, pdf_dict_gets(ctx, object, "PDFatHomeListBox"));
    field->multiSelect = (pdf_field_flags(ctx, object) & PDF_CH_FIELD_IS_MULTI_SELECT) != 0;
    field->listTopIndex = qMax(0, pdf_dict_get_int(ctx, object, PDF_NAME(TI)));
    pdf_obj *value = pdf_dict_get_inheritable(ctx, object, PDF_NAME(V));
    if (pdf_is_string(ctx, value)) {
        field->selectedValues.append(QString::fromUtf8(pdf_to_text_string(ctx, value)));
    } else if (pdf_is_array(ctx, value)) {
        for (int i = 0; i < pdf_array_len(ctx, value); ++i)
            field->selectedValues.append(QString::fromUtf8(
                pdf_to_text_string(ctx, pdf_array_get(ctx, value, i))));
    }
}

static bool fillableSignatureField(fz_context *ctx, pdf_obj *object)
{
    pdf_obj *value = pdf_dict_get_inheritable(ctx, object, PDF_NAME(V));
    return (!value || pdf_is_null(ctx, value))
           && !pdf_dict_get(ctx, object, PDF_NAME(Parent))
           && !pdf_dict_get(ctx, object, PDF_NAME(Kids))
           && !pdf_dict_get(ctx, object, PDF_NAME(A))
           && !pdf_dict_get(ctx, object, PDF_NAME(AA))
           && !pdf_dict_get(ctx, object, PDF_NAME(Lock));
}

static bool editableSignatureField(fz_context *ctx, pdf_obj *object)
{
    return pdf_to_bool(ctx, pdf_dict_gets(ctx, object, "PDFatHomeSignatureField"))
           && fillableSignatureField(ctx, object);
}

static void updateSignatureAppearance(fz_context *ctx, pdf_document *doc, pdf_annot *widget)
{
    pdf_obj *object = pdf_annot_obj(ctx, widget);
    pdf_obj *imageObject = pdf_dict_gets(ctx, object, "PDFatHomeSignatureImage");
    if (!imageObject)
        return;
    fz_image *image = nullptr;
    pdf_obj *resources = nullptr;
    pdf_obj *appearance = nullptr;
    fz_buffer *buffer = nullptr;
    fz_var(image);
    fz_var(resources);
    fz_var(appearance);
    fz_var(buffer);
    fz_try(ctx)
    {
        image = pdf_load_image(ctx, doc, imageObject);
        const fz_rect rect = pdf_annot_rect(ctx, widget);
        const float width = std::abs(rect.x1 - rect.x0);
        const float height = std::abs(rect.y1 - rect.y0);
        if (width <= 0 || height <= 0 || image->w <= 0 || image->h <= 0)
            fz_throw(ctx, FZ_ERROR_FORMAT, "Invalid signature image or field bounds");
        const float scale = qMin(width / image->w, height / image->h);
        const float imageWidth = image->w * scale;
        const float imageHeight = image->h * scale;
        const fz_rect box = fz_make_rect(0, 0, width, height);
        const int rotation = pdf_dict_get_int(ctx, pdf_dict_get(ctx, object, PDF_NAME(MK)),
                                              PDF_NAME(R));
        resources = pdf_new_dict(ctx, doc, 1);
        pdf_dict_puts(ctx, pdf_dict_put_dict(ctx, resources, PDF_NAME(XObject), 1),
                      "Signature", imageObject);
        buffer = fz_new_buffer(ctx, 128);
        fz_append_printf(ctx, buffer, "q %g 0 0 %g %g %g cm /Signature Do Q\n",
                         imageWidth, imageHeight, (width - imageWidth) / 2,
                         (height - imageHeight) / 2);
        appearance = pdf_new_xobject(ctx, doc, box, fz_rotate(float(rotation)),
                                     resources, buffer);
        pdf_dict_putp(ctx, object, "AP/N", appearance);
    }
    fz_always(ctx)
    {
        fz_drop_image(ctx, image);
        pdf_drop_obj(ctx, resources);
        pdf_drop_obj(ctx, appearance);
        fz_drop_buffer(ctx, buffer);
    }
    fz_catch(ctx)
        fz_rethrow(ctx);
}

static pdf_annot *signatureStamp(fz_context *ctx, pdf_page *page, pdf_obj *field)
{
    pdf_obj *reference = pdf_dict_gets(ctx, field, "PDFatHomeVisualStamp");
    if (!reference) {
        if (pdf_to_bool(ctx, pdf_dict_gets(ctx, field, "PDFatHomeVisualSignature")))
            fz_throw(ctx, FZ_ERROR_FORMAT, "The visual signature annotation is missing");
        return nullptr;
    }
    for (pdf_annot *stamp = pdf_first_annot(ctx, page); stamp;
         stamp = pdf_next_annot(ctx, stamp)) {
        pdf_obj *stampObject = pdf_annot_obj(ctx, stamp);
        if (pdf_objcmp(ctx, stampObject, reference) == 0
            && pdf_annot_type(ctx, stamp) == PDF_ANNOT_STAMP
            && pdf_objcmp(ctx, pdf_dict_gets(ctx, stampObject, "PDFatHomeSignatureOwner"),
                          field) == 0
            && !(pdf_annot_flags(ctx, stamp) & PDF_ANNOT_IS_LOCKED))
            return stamp;
    }
    fz_throw(ctx, FZ_ERROR_FORMAT, "The visual signature annotation is missing");
}

static void positionSignatureStamp(fz_context *ctx, pdf_document *doc, pdf_page *page,
                                   pdf_annot *widget)
{
    pdf_obj *object = pdf_annot_obj(ctx, widget);
    pdf_annot *stamp = signatureStamp(ctx, page, object);
    if (!stamp)
        return;
    fz_image *image = nullptr;
    fz_var(image);
    fz_try(ctx)
    {
        image = pdf_load_image(ctx, doc, pdf_dict_gets(ctx, object, "PDFatHomeSignatureImage"));
        const fz_rect rect = pdf_annot_rect(ctx, widget);
        const float width = rect.x1 - rect.x0, height = rect.y1 - rect.y0;
        if (width <= 0 || height <= 0 || image->w <= 0 || image->h <= 0)
            fz_throw(ctx, FZ_ERROR_FORMAT, "Invalid signature image or field bounds");
        const float scale = qMin(width / image->w, height / image->h);
        const float w = image->w * scale, h = image->h * scale;
        pdf_set_annot_rect(ctx, stamp, fz_make_rect(
            rect.x0 + (width - w) / 2, rect.y0 + (height - h) / 2,
            rect.x0 + (width + w) / 2, rect.y0 + (height + h) / 2));
        updateSignatureAppearance(ctx, doc, stamp);
    }
    fz_always(ctx)
        fz_drop_image(ctx, image);
    fz_catch(ctx)
        fz_rethrow(ctx);
}

bool PdfEditor::setSignatureFieldImage(int pageIndex, int widgetIndex, const QByteArray &imageData)
{
    m_error.clear();
    if (!m_doc || pageIndex < 0 || widgetIndex < 0 || imageData.isEmpty()
        || m_hasDigitalSignatures) {
        m_error = "Invalid signature field, image, or document state.";
        return false;
    }
    pdf_page *page = nullptr;
    fz_buffer *buffer = nullptr;
    fz_image *image = nullptr;
    pdf_obj *imageObject = nullptr;
    pdf_annot *stamp = nullptr;
    int found = 0;
    fz_var(page);
    fz_var(buffer);
    fz_var(image);
    fz_var(imageObject);
    fz_var(stamp);
    fz_var(found);
    fz_try(m_ctx)
    {
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA"))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing fields in XFA forms is not supported");
        if (pdf_array_len(m_ctx, pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc),
                                               "Root/AcroForm/CO")) > 0)
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing calculated forms is not supported");
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;
            found = 1;
            pdf_obj *object = pdf_annot_obj(m_ctx, widget);
            if (pdf_widget_type(m_ctx, widget) != PDF_WIDGET_TYPE_SIGNATURE
                || !fillableSignatureField(m_ctx, object))
                fz_throw(m_ctx, FZ_ERROR_GENERIC,
                         "Only standalone unsigned signature fields without actions or locks are supported");
            if (pdf_widget_is_readonly(m_ctx, widget)
                || (pdf_annot_flags(m_ctx, widget) & PDF_ANNOT_IS_LOCKED))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is locked or read-only");
            pdf_annot *oldStamp = signatureStamp(m_ctx, page, object);
            buffer = fz_new_buffer_from_copied_data(
                m_ctx, reinterpret_cast<const unsigned char *>(imageData.constData()),
                size_t(imageData.size()));
            image = fz_new_image_from_buffer(m_ctx, buffer);
            imageObject = pdf_add_image(m_ctx, m_doc, image);
            pdf_dict_puts(m_ctx, object, "PDFatHomeSignatureImage", imageObject);
            pdf_dict_puts(m_ctx, object, "PDFatHomeVisualSignature", PDF_TRUE);
            const int pageRotation = pdf_dict_get_inheritable_int(
                m_ctx, pdf_lookup_page_obj(m_ctx, m_doc, pageIndex), PDF_NAME(Rotate));
            const int normalizedRotation = ((pageRotation % 360) + 360) % 360;
            const int rotation = (90 * ((normalizedRotation + 45) / 90)) % 360;
            pdf_obj *widgetMk = pdf_dict_get(m_ctx, object, PDF_NAME(MK));
            if (!widgetMk)
                widgetMk = pdf_dict_put_dict(m_ctx, object, PDF_NAME(MK), 1);
            pdf_dict_put_int(m_ctx, widgetMk, PDF_NAME(R), rotation);
            updateSignatureAppearance(m_ctx, m_doc, widget);
            if (oldStamp) {
                pdf_delete_annot(m_ctx, page, oldStamp);
            } else {
                pdf_dict_puts_drop(m_ctx, object, "PDFatHomeOriginalFlags",
                                   pdf_new_int(m_ctx, pdf_annot_flags(m_ctx, widget)));
            }
            stamp = pdf_create_annot(m_ctx, page, PDF_ANNOT_STAMP);
            const fz_rect rect = pdf_annot_rect(m_ctx, widget);
            pdf_set_annot_rect(m_ctx, stamp, rect);
            pdf_set_annot_stamp_image(m_ctx, stamp, image);
            pdf_set_annot_rect(m_ctx, stamp, rect);
            pdf_update_annot(m_ctx, stamp);
            pdf_obj *stampObject = pdf_annot_obj(m_ctx, stamp);
            pdf_dict_puts(m_ctx, stampObject, "PDFatHomeSignatureImage", imageObject);
            pdf_dict_puts(m_ctx, stampObject, "PDFatHomeSignatureOwner", object);
            if (rotation)
                pdf_dict_put_int(m_ctx, pdf_dict_put_dict(m_ctx, stampObject, PDF_NAME(MK), 1),
                                 PDF_NAME(R), rotation);
            pdf_dict_puts(m_ctx, object, "PDFatHomeVisualStamp", pdf_annot_obj(m_ctx, stamp));
            positionSignatureStamp(m_ctx, m_doc, page, widget);
            // MuPDF replaces unsigned signature appearances with its own placeholder.
            const int flags = pdf_annot_flags(m_ctx, widget);
            pdf_set_annot_flags(m_ctx, widget, (flags | PDF_ANNOT_IS_NO_VIEW) & ~PDF_ANNOT_IS_PRINT);
            break;
        }
    }
    fz_always(m_ctx)
    {
        pdf_drop_obj(m_ctx, imageObject);
        pdf_drop_annot(m_ctx, stamp);
        fz_drop_image(m_ctx, image);
        fz_drop_buffer(m_ctx, buffer);
        pdf_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found) {
        m_error = "That signature field could not be found.";
        return false;
    }
    clearSelectionTextCache();
    return true;
}

bool PdfEditor::formFieldsOnPage(int pageIndex, QVector<FormField> *fields)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (!fields) {
        m_error = "No form field list was provided.";
        return false;
    }
    fields->clear();
    
    bool hasWidgets = true;
    fz_var(hasWidgets);
    fz_try(m_ctx)
    {
        hasWidgets = pageHasWidgetAnnots(m_ctx, m_doc, pageIndex);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!hasWidgets)
        return true;

    pdf_page *page = nullptr;
    char *fieldName = nullptr;
    int succeeded = 1;
    FormField field;
    fz_var(page);
    fz_var(fieldName);
    fz_var(succeeded);
    fz_var(field);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int widgetIndex = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++widgetIndex) {
            field = FormField();
            const enum pdf_widget_type widgetType = pdf_widget_type(m_ctx, widget);
            switch (widgetType) {
            case PDF_WIDGET_TYPE_TEXT:        field.type = FormFieldType::Text; break;
            case PDF_WIDGET_TYPE_CHECKBOX:    field.type = FormFieldType::CheckBox; break;
            case PDF_WIDGET_TYPE_RADIOBUTTON: field.type = FormFieldType::RadioButton; break;
            case PDF_WIDGET_TYPE_COMBOBOX:    field.type = FormFieldType::ComboBox; break;
            case PDF_WIDGET_TYPE_LISTBOX:     field.type = FormFieldType::ListBox; break;
            case PDF_WIDGET_TYPE_SIGNATURE:   field.type = FormFieldType::Signature; break;
            default: continue;
            }

            const fz_rect bounds = pdf_bound_widget(m_ctx, widget);
            field.bounds = QRectF(QPointF(bounds.x0, bounds.y0),
                                  QPointF(bounds.x1, bounds.y1)).normalized();
            const fz_rect editBounds = pdf_annot_rect(m_ctx, widget);
            field.editBounds = QRectF(QPointF(editBounds.x0, editBounds.y0),
                                      QPointF(editBounds.x1, editBounds.y1)).normalized();
            field.widgetIndex = widgetIndex;
            pdf_obj *fieldObject = pdf_annot_obj(m_ctx, widget);
            readFormFieldStyle(m_ctx, m_doc, fieldObject, &field);
            if (field.type == FormFieldType::Text)
                field.fontSize = formFieldFontSize(m_ctx, m_doc, fieldObject);
            fieldName = pdf_load_field_name(m_ctx, fieldObject);
            field.name = fieldName ? QString::fromUtf8(fieldName) : QString();
            if (fieldName) {
                fz_free(m_ctx, fieldName);
                fieldName = nullptr;
            }
            const char *label = pdf_field_label(m_ctx, fieldObject);
            const char *value = pdf_field_value(m_ctx, fieldObject);
            field.label = label ? QString::fromUtf8(label) : QString();
            field.value = value ? QString::fromUtf8(value) : QString();
            const int flags = pdf_field_flags(m_ctx, fieldObject);
            field.readOnly = pdf_widget_is_readonly(m_ctx, widget) != 0;
            field.multiline = (flags & PDF_TX_FIELD_IS_MULTILINE) != 0;
            field.password = (flags & PDF_TX_FIELD_IS_PASSWORD) != 0;
            field.editableChoice = field.type == FormFieldType::ComboBox
                                   && (flags & PDF_CH_FIELD_IS_EDIT) != 0;
            if (field.type == FormFieldType::Signature) {
                field.editableSignature = editableSignatureField(m_ctx, fieldObject);
                field.fillableSignature = fillableSignatureField(m_ctx, fieldObject);
                field.visualSignature = pdf_to_bool(
                    m_ctx, pdf_dict_gets(m_ctx, fieldObject, "PDFatHomeVisualSignature"));
            }

            if (field.type == FormFieldType::CheckBox
                || field.type == FormFieldType::RadioButton) {
                pdf_obj *onState = pdf_button_field_on_state(m_ctx, fieldObject);
                const char *onValue = pdf_to_name(m_ctx, onState);
                field.checked = value && onValue && std::strcmp(value, onValue) == 0;
                if (field.type == FormFieldType::RadioButton)
                    readRadioGroup(m_ctx, fieldObject, &field);
            } else if (field.type == FormFieldType::ComboBox
                       || field.type == FormFieldType::ListBox) {
                if (field.type == FormFieldType::ListBox)
                    readListBox(m_ctx, fieldObject, &field);
                pdf_obj *defaultValue = pdf_dict_get_inheritable(m_ctx, fieldObject, PDF_NAME(DV));
                field.hasDefaultValue = defaultValue && pdf_is_string(m_ctx, defaultValue);
                if (field.hasDefaultValue)
                    field.defaultValue = QString::fromUtf8(pdf_to_text_string(m_ctx, defaultValue));
                const int optionCount = pdf_choice_field_option_count(m_ctx, fieldObject);
                for (int i = 0; i < optionCount; ++i) {
                    const char *labelValue = pdf_choice_field_option(m_ctx, fieldObject, 0, i);
                    const char *exportValue = pdf_choice_field_option(m_ctx, fieldObject, 1, i);
                    field.options.append(labelValue ? QString::fromUtf8(labelValue) : QString());
                    field.optionValues.append(
                        exportValue ? QString::fromUtf8(exportValue) : QString());
                }
            }
            fields->append(field);
        }
        pdf_drop_page(m_ctx, page);
        page = nullptr;
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        succeeded = 0;
    }
    if (fieldName)
        fz_free(m_ctx, fieldName);
    if (page)
        pdf_drop_page(m_ctx, page);
    return succeeded != 0;
}

bool PdfEditor::radioGroupNames(QStringList *names)
{
    m_error.clear();
    if (!m_doc || !names) {
        m_error = "No document or group list was provided.";
        return false;
    }
    names->clear();
    fz_try(m_ctx)
    {
        pdf_obj *fields = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/Fields");
        for (int i = 0; i < pdf_array_len(m_ctx, fields); ++i) {
            pdf_obj *group = pdf_array_get(m_ctx, fields, i);
            if (pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, group, "PDFatHomeRadioGroup")))
                names->append(QString::fromUtf8(pdf_dict_get_text_string(m_ctx, group, PDF_NAME(T))));
        }
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    return true;
}

bool PdfEditor::addRadioButton(int pageIndex, const QRectF &bounds, const QString &group,
                               const QString &option, QString *optionValue,
                               bool *documentMayHaveChanged)
{
    m_error.clear();
    if (documentMayHaveChanged)
        *documentMayHaveChanged = false;
    if (!m_doc || !optionValue || pageIndex < 0 || !bounds.isValid()
        || bounds.width() < 6 || bounds.height() < 6 || group.trimmed().isEmpty()
        || group.contains(QLatin1Char('.')) || group.contains(QChar::Null)
        || option.trimmed().isEmpty() || option.contains(QChar::Null)) {
        m_error = "Enter a group name without periods, a nonempty option, and a valid area.";
        return false;
    }
    const QByteArray groupName = group.toUtf8();
    const QByteArray optionName = option.toUtf8();
    pdf_page *page = nullptr;
    pdf_annot *widget = nullptr;
    pdf_obj *newGroup = nullptr;
    char state[64] = {};
    fz_var(page);
    fz_var(widget);
    fz_var(newGroup);
    fz_try(m_ctx)
    {
        pdf_obj *root = pdf_dict_get(m_ctx, pdf_trailer(m_ctx, m_doc), PDF_NAME(Root));
        pdf_obj *form = pdf_dict_get(m_ctx, root, PDF_NAME(AcroForm));
        if (form && (!pdf_is_dict(m_ctx, form) || pdf_dict_get(m_ctx, form, PDF_NAME(XFA))))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Adding fields to this form is not supported");
        pdf_obj *fields = form ? pdf_dict_get(m_ctx, form, PDF_NAME(Fields)) : nullptr;
        if (fields && !pdf_is_array(m_ctx, fields))
            fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid AcroForm fields array");
        pdf_obj *parent = fields ? pdf_lookup_field(m_ctx, fields, groupName.constData()) : nullptr;
        if (parent && !pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, parent, "PDFatHomeRadioGroup")))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "That field name is already in use");
        pdf_obj *kids = parent ? pdf_dict_get(m_ctx, parent, PDF_NAME(Kids)) : nullptr;
        if (parent && !pdf_is_array(m_ctx, kids))
            fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid radio group");
        pdf_obj *order = pdf_dict_get(m_ctx, form, PDF_NAME(CO));
        if (parent && pdf_array_find(m_ctx, order, parent) >= 0)
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing calculated radio groups is not supported");
        int next = 1;
        for (int i = 0; i < pdf_array_len(m_ctx, kids); ++i) {
            pdf_obj *kid = pdf_array_get(m_ctx, kids, i);
            if (pdf_dict_get_int(m_ctx, kid, PDF_NAME(F)) & PDF_ANNOT_IS_LOCKED)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "A button in this group is locked");
            if (option == QString::fromUtf8(pdf_dict_get_text_string(m_ctx, kid, PDF_NAME(TU))))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "That option already exists in this group");
        }
        do {
            fz_snprintf(state, sizeof(state), "Option%d", next++);
            int i = 0;
            for (; i < pdf_array_len(m_ctx, kids); ++i) {
                if (std::strcmp(pdf_to_name(m_ctx, pdf_button_field_on_state(
                                    m_ctx, pdf_array_get(m_ctx, kids, i))), state) == 0)
                    break;
            }
            if (i == pdf_array_len(m_ctx, kids))
                break;
        } while (true);
        if (documentMayHaveChanged)
            *documentMayHaveChanged = true;
        if (!form) form = pdf_dict_put_dict(m_ctx, root, PDF_NAME(AcroForm), 1);
        if (!fields) fields = pdf_dict_put_array(m_ctx, form, PDF_NAME(Fields), 1);
        if (!parent) {
            newGroup = pdf_add_object_drop(m_ctx, m_doc, pdf_new_dict(m_ctx, m_doc, 5));
            parent = newGroup;
            pdf_dict_put(m_ctx, parent, PDF_NAME(FT), PDF_NAME(Btn));
            pdf_dict_put_int(m_ctx, parent, PDF_NAME(Ff),
                             PDF_BTN_FIELD_IS_RADIO | PDF_BTN_FIELD_IS_NO_TOGGLE_TO_OFF);
            pdf_dict_put_text_string(m_ctx, parent, PDF_NAME(T), groupName.constData());
            pdf_dict_puts(m_ctx, parent, "PDFatHomeRadioGroup", PDF_TRUE);
            pdf_dict_put(m_ctx, parent, PDF_NAME(V), PDF_NAME(Off));
            kids = pdf_dict_put_array(m_ctx, parent, PDF_NAME(Kids), 1);
            pdf_array_push(m_ctx, fields, parent);
        }
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        widget = pdf_create_annot_raw(m_ctx, page, PDF_ANNOT_WIDGET);
        pdf_obj *object = pdf_annot_obj(m_ctx, widget);
        pdf_dict_put(m_ctx, object, PDF_NAME(Parent), parent);
        pdf_dict_put_text_string(m_ctx, object, PDF_NAME(TU), optionName.constData());
        pdf_dict_put_int(m_ctx, object, PDF_NAME(F), PDF_ANNOT_IS_PRINT);
        pdf_set_annot_rect(m_ctx, widget, fz_make_rect(float(bounds.left()), float(bounds.top()),
                                                       float(bounds.right()), float(bounds.bottom())));
        pdf_set_annot_border_width(m_ctx, widget, 1);
        pdf_obj *mk = pdf_dict_put_dict(m_ctx, object, PDF_NAME(MK), 2);
        const int rotation = pdf_dict_get_inheritable_int(
            m_ctx, pdf_lookup_page_obj(m_ctx, m_doc, pageIndex), PDF_NAME(Rotate));
        const int normalized = ((rotation % 360) + 360) % 360;
        const int widgetRotation = (90 * ((normalized + 45) / 90)) % 360;
        if (widgetRotation)
            pdf_dict_put_int(m_ctx, mk, PDF_NAME(R), widgetRotation);
        pdf_array_push_real(m_ctx, pdf_dict_put_array(m_ctx, mk, PDF_NAME(BC), 1), 0);
        pdf_dict_put_name(m_ctx, object, PDF_NAME(AS), state);
        pdf_array_push(m_ctx, kids, object);
        pdf_update_annot(m_ctx, widget);
        pdf_dict_put(m_ctx, object, PDF_NAME(AS), PDF_NAME(Off));
    }
    fz_always(m_ctx)
    {
        pdf_drop_obj(m_ctx, newGroup);
        pdf_drop_annot(m_ctx, widget);
        pdf_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    *optionValue = QString::fromLatin1(state);
    clearSelectionTextCache();
    return true;
}

bool PdfEditor::setRadioButtonProperties(int pageIndex, int widgetIndex, const QString &group,
                                        const QString &option, const QString &defaultValue)
{
    m_error.clear();
    if (!m_doc || pageIndex < 0 || widgetIndex < 0 || group.trimmed().isEmpty()
        || group.contains(QLatin1Char('.')) || group.contains(QChar::Null)
        || option.trimmed().isEmpty() || option.contains(QChar::Null)
        || defaultValue.contains(QChar::Null)) {
        m_error = "Enter a group name without periods and a nonempty option.";
        return false;
    }
    const QByteArray groupName = group.toUtf8();
    const QByteArray optionName = option.toUtf8();
    const QByteArray defaultName = defaultValue.toUtf8();
    pdf_page *page = nullptr;
    int found = 0;
    fz_var(page);
    fz_var(found);
    fz_try(m_ctx)
    {
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA"))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing fields in XFA forms is not supported");
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;
            found = 1;
            pdf_obj *object = pdf_annot_obj(m_ctx, widget);
            pdf_obj *parent = editableRadioParent(m_ctx, object);
            if (pdf_widget_type(m_ctx, widget) != PDF_WIDGET_TYPE_RADIOBUTTON || !parent)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Only radio groups created by PDF@home can be edited");
            pdf_obj *order = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/CO");
            if (pdf_array_find(m_ctx, order, parent) >= 0)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing calculated radio groups is not supported");
            pdf_obj *fields = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/Fields");
            pdf_obj *existing = pdf_lookup_field(m_ctx, fields, groupName.constData());
            if (existing && pdf_objcmp(m_ctx, existing, parent) != 0)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "That field name is already in use");
            pdf_obj *kids = pdf_dict_get(m_ctx, parent, PDF_NAME(Kids));
            bool validDefault = defaultValue.isEmpty();
            for (int i = 0; i < pdf_array_len(m_ctx, kids); ++i) {
                pdf_obj *kid = pdf_array_get(m_ctx, kids, i);
                if (pdf_dict_get_int(m_ctx, kid, PDF_NAME(F)) & PDF_ANNOT_IS_LOCKED)
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "A button in this group is locked");
                if (pdf_objcmp(m_ctx, kid, object) != 0
                    && option == QString::fromUtf8(pdf_dict_get_text_string(m_ctx, kid, PDF_NAME(TU))))
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "That option already exists in this group");
                if (defaultValue == QString::fromUtf8(pdf_to_name(m_ctx, pdf_button_field_on_state(m_ctx, kid))))
                    validDefault = true;
            }
            if (!validDefault)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "The default option does not exist in this group");
            const QString oldDefault = QString::fromUtf8(
                pdf_to_name(m_ctx, pdf_dict_get(m_ctx, parent, PDF_NAME(DV))));
            pdf_dict_put_text_string(m_ctx, parent, PDF_NAME(T), groupName.constData());
            pdf_dict_put_text_string(m_ctx, object, PDF_NAME(TU), optionName.constData());
            if (defaultValue.isEmpty()) {
                pdf_dict_del(m_ctx, parent, PDF_NAME(DV));
            } else {
                pdf_dict_put_name(m_ctx, parent, PDF_NAME(DV), defaultName.constData());
                if (oldDefault != defaultValue
                    && pdf_name_eq(m_ctx, pdf_dict_get(m_ctx, parent, PDF_NAME(V)), PDF_NAME(Off))) {
                    pdf_dict_put_name(m_ctx, parent, PDF_NAME(V), defaultName.constData());
                    for (int i = 0; i < pdf_array_len(m_ctx, kids); ++i) {
                        pdf_obj *kid = pdf_array_get(m_ctx, kids, i);
                        pdf_dict_put(m_ctx, kid, PDF_NAME(AS),
                                     std::strcmp(pdf_to_name(m_ctx, pdf_button_field_on_state(m_ctx, kid)),
                                                 defaultName.constData()) == 0
                                         ? pdf_button_field_on_state(m_ctx, kid) : PDF_NAME(Off));
                    }
                }
            }
            break;
        }
    }
    fz_always(m_ctx)
        pdf_drop_page(m_ctx, page);
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found) {
        m_error = "That form field could not be found.";
        return false;
    }
    return true;
}

static void updateComboAppearance(fz_context *ctx, pdf_document *doc, pdf_annot *widget)
{
    pdf_obj *object = pdf_annot_obj(ctx, widget);
    pdf_obj *originalValue = pdf_keep_obj(ctx, pdf_dict_get(ctx, object, PDF_NAME(V)));
    pdf_obj *resources = nullptr;
    pdf_obj *appearance = nullptr;
    fz_buffer *buffer = nullptr;
    fz_var(originalValue);
    fz_var(resources);
    fz_var(appearance);
    fz_var(buffer);
    fz_try(ctx)
    {
        const char *value = pdf_to_text_string(ctx, originalValue);
        const int count = pdf_choice_field_option_count(ctx, object);
        for (int i = 0; originalValue && i < count; ++i) {
            const char *exportValue = pdf_choice_field_option(ctx, object, 1, i);
            if (exportValue && std::strcmp(value, exportValue) == 0) {
                const char *label = pdf_choice_field_option(ctx, object, 0, i);
                pdf_dict_put_text_string(ctx, object, PDF_NAME(V), label ? label : "");
                break;
            }
        }
        pdf_annot_request_resynthesis(ctx, widget);
        pdf_update_annot(ctx, widget);
        if (originalValue)
            pdf_dict_put(ctx, object, PDF_NAME(V), originalValue);
        else
            pdf_dict_del(ctx, object, PDF_NAME(V));

        pdf_obj *base = pdf_dict_getp(ctx, object, "AP/N");
        if (!base || !pdf_is_stream(ctx, base))
            fz_throw(ctx, FZ_ERROR_FORMAT, "Could not generate dropdown appearance");
        const fz_rect box = pdf_dict_get_rect(ctx, base, PDF_NAME(BBox));
        const fz_matrix matrix = pdf_to_matrix(ctx, pdf_dict_get(ctx, base, PDF_NAME(Matrix)));
        const float width = box.x1 - box.x0, height = box.y1 - box.y0;
        if (width <= 0 || height <= 0
            || std::abs(matrix.a * matrix.d - matrix.b * matrix.c) < 0.000001f)
            fz_throw(ctx, FZ_ERROR_FORMAT, "Invalid dropdown appearance bounds");
        const fz_matrix inverse = fz_invert_matrix(matrix);
        const float arrowWidth = qMin(width * .3f, qMin(height * .85f, 18.0f));
        const float left = box.x1 - arrowWidth;
        const float cx = (left + box.x1) / 2;
        const float cy = (box.y0 + box.y1) / 2;
        const float arrow = qMin(arrowWidth * .25f, height * .16f);
        resources = pdf_new_dict(ctx, doc, 1);
        pdf_obj *xobjects = pdf_dict_put_dict(ctx, resources, PDF_NAME(XObject), 1);
        pdf_dict_puts(ctx, xobjects, "Base", base);
        buffer = fz_new_buffer(ctx, 256);
        fz_append_printf(ctx, buffer,
                         "q %g %g %g %g %g %g cm /Base Do Q\n"
                         "q 0.94 g %g %g %g %g re f 0.5 G 0.5 w "
                         "%g %g m %g %g l S 0 g %g %g m %g %g l %g %g l h f Q\n",
                         inverse.a, inverse.b, inverse.c, inverse.d, inverse.e, inverse.f,
                         left, box.y0 + 1, arrowWidth - 1, qMax(0.0f, height - 2),
                         left, box.y0 + 1, left, box.y1 - 1,
                         cx - arrow, cy + arrow * .5f, cx + arrow, cy + arrow * .5f,
                         cx, cy - arrow * .6f);
        appearance = pdf_new_xobject(ctx, doc, box, matrix, resources, buffer);
        pdf_dict_put(ctx, pdf_dict_get(ctx, object, PDF_NAME(AP)), PDF_NAME(N), appearance);
    }
    fz_always(ctx)
    {
        if (originalValue)
            pdf_dict_put(ctx, object, PDF_NAME(V), originalValue);
        else
            pdf_dict_del(ctx, object, PDF_NAME(V));
        pdf_drop_obj(ctx, originalValue);
        pdf_drop_obj(ctx, appearance);
        pdf_drop_obj(ctx, resources);
        fz_drop_buffer(ctx, buffer);
    }
    fz_catch(ctx)
        fz_rethrow(ctx);
}

static void setListBoxSelection(fz_context *ctx, pdf_obj *object,
                                const QStringList &options, const QStringList &selected,
                                bool multiSelect)
{
    pdf_dict_del(ctx, object, PDF_NAME(V));
    pdf_dict_del(ctx, object, PDF_NAME(I));
    if (selected.isEmpty())
        return;
    if (multiSelect) {
        pdf_obj *values = pdf_dict_put_array(ctx, object, PDF_NAME(V), selected.size());
        pdf_obj *indices = pdf_dict_put_array(ctx, object, PDF_NAME(I), selected.size());
        for (int i = 0; i < options.size(); ++i) {
            if (selected.contains(options[i])) {
                const QByteArray value = options[i].toUtf8();
                pdf_array_push_text_string(ctx, values, value.constData());
                pdf_array_push_int(ctx, indices, i);
            }
        }
    } else {
        const QByteArray value = selected.first().toUtf8();
        pdf_dict_put_text_string(ctx, object, PDF_NAME(V), value.constData());
    }
}

static void updateListBoxAppearance(fz_context *ctx, pdf_document *doc, pdf_annot *widget)
{
    pdf_obj *object = pdf_annot_obj(ctx, widget);
    pdf_obj *originalOptions = pdf_keep_obj(ctx, pdf_dict_get(ctx, object, PDF_NAME(Opt)));
    pdf_obj *mk = pdf_dict_get(ctx, object, PDF_NAME(MK));
    pdf_obj *background = pdf_keep_obj(ctx, pdf_dict_get(ctx, mk, PDF_NAME(BG)));
    pdf_obj *resources = nullptr;
    pdf_obj *appearance = nullptr;
    fz_buffer *buffer = nullptr;
    fz_var(originalOptions);
    fz_var(background);
    fz_var(resources);
    fz_var(appearance);
    fz_var(buffer);
    fz_buffer *baseContent = nullptr;
    fz_var(baseContent);
    fz_try(ctx)
    {
        const fz_rect rect = pdf_annot_rect(ctx, widget);
        QFont font(QStringLiteral("Helvetica"));
        font.setPixelSize(12);
        const QFontMetricsF metrics(font);
        const int textWidth = qMax(0, int(std::abs(rect.x1 - rect.x0) - 8));
        const int backgroundComponents = pdf_array_len(ctx, background);
        if (background && backgroundComponents != 1 && backgroundComponents != 3
            && backgroundComponents != 4)
            fz_throw(ctx, FZ_ERROR_FORMAT, "Invalid list box background color");
        pdf_obj *temporaryOptions = pdf_dict_put_array(ctx, object, PDF_NAME(Opt),
                                                       pdf_array_len(ctx, originalOptions));
        for (int i = 0; i < pdf_array_len(ctx, originalOptions); ++i) {
            pdf_obj *entry = pdf_array_get(ctx, originalOptions, i);
            pdf_obj *label = pdf_is_array(ctx, entry) ? pdf_array_get(ctx, entry, 1) : entry;
            QString display = QString::fromUtf8(pdf_to_text_string(ctx, label));
            display.replace(QLatin1Char('\n'), QLatin1Char(' '));
            display.replace(QLatin1Char('\r'), QLatin1Char(' '));
            const QByteArray shortened = metrics.elidedText(display, Qt::ElideRight, textWidth).toUtf8();
            pdf_array_push_text_string(ctx, temporaryOptions, shortened.constData());
        }
        pdf_dict_del(ctx, mk, PDF_NAME(BG));
        pdf_annot_request_resynthesis(ctx, widget);
        pdf_update_annot(ctx, widget);
        pdf_dict_put(ctx, object, PDF_NAME(Opt), originalOptions);
        if (background)
            pdf_dict_put(ctx, mk, PDF_NAME(BG), background);

        pdf_obj *base = pdf_dict_getp(ctx, object, "AP/N");
        if (!base || !pdf_is_stream(ctx, base))
            fz_throw(ctx, FZ_ERROR_FORMAT, "Could not generate list box appearance");
        const fz_rect box = pdf_dict_get_rect(ctx, base, PDF_NAME(BBox));
        const fz_matrix matrix = pdf_to_matrix(ctx, pdf_dict_get(ctx, base, PDF_NAME(Matrix)));
        const float width = box.x1 - box.x0, height = box.y1 - box.y0;
        if (width <= 0 || height <= 0
            || std::abs(matrix.a * matrix.d - matrix.b * matrix.c) < 0.000001f)
            fz_throw(ctx, FZ_ERROR_FORMAT, "Invalid list box appearance bounds");
        // Inline the generated content instead of nesting it as a form XObject:
        // Acrobat does not draw the nested text until the field is clicked.
        resources = pdf_keep_obj(ctx, pdf_dict_get(ctx, base, PDF_NAME(Resources)));
        if (!resources)
            resources = pdf_new_dict(ctx, doc, 1);
        baseContent = pdf_load_stream(ctx, base);
        buffer = fz_new_buffer(ctx, 256);
        if (background) {
            fz_append_string(ctx, buffer, "q ");
            for (int i = 0; i < backgroundComponents; ++i)
                fz_append_printf(ctx, buffer, "%g ", pdf_array_get_real(ctx, background, i));
            fz_append_printf(ctx, buffer, "%s %g %g %g %g re f Q\n",
                             backgroundComponents == 1 ? "g" : backgroundComponents == 3 ? "rg" : "k",
                             box.x0, box.y0, width, height);
        }
        fz_append_printf(ctx, buffer, "q 0.65 0.80 1 rg %g %g %g %g re W n\n",
                         box.x0 + 1, box.y0 + 1, qMax(0.0f, width - 2), qMax(0.0f, height - 2));
        pdf_obj *value = pdf_dict_get(ctx, object, PDF_NAME(V));
        const int top = qMax(0, pdf_dict_get_int(ctx, object, PDF_NAME(TI)));
        constexpr float rowHeight = 12.0f * 1.116f;
        for (int i = top; i < pdf_array_len(ctx, originalOptions); ++i) {
            pdf_obj *entry = pdf_array_get(ctx, originalOptions, i);
            pdf_obj *exportValue = pdf_is_array(ctx, entry) ? pdf_array_get(ctx, entry, 0) : entry;
            bool selected = pdf_objcmp(ctx, value, exportValue) == 0;
            for (int j = 0; !selected && j < pdf_array_len(ctx, value); ++j)
                selected = pdf_objcmp(ctx, pdf_array_get(ctx, value, j), exportValue) == 0;
            const float y = box.y1 - 2 - (i - top + 1) * rowHeight;
            if (y + rowHeight < box.y0)
                break;
            if (selected)
                fz_append_printf(ctx, buffer, "%g %g %g %g re f\n",
                                 box.x0 + 1, y, qMax(0.0f, width - 2), rowHeight);
        }
        fz_append_string(ctx, buffer, "Q\n");
        fz_append_buffer(ctx, buffer, baseContent);
        appearance = pdf_new_xobject(ctx, doc, box, matrix, resources, buffer);
        pdf_dict_putp(ctx, object, "AP/N", appearance);
    }
    fz_always(ctx)
    {
        if (originalOptions)
            pdf_dict_put(ctx, object, PDF_NAME(Opt), originalOptions);
        if (background)
            pdf_dict_put(ctx, mk, PDF_NAME(BG), background);
        pdf_drop_obj(ctx, originalOptions);
        pdf_drop_obj(ctx, background);
        pdf_drop_obj(ctx, appearance);
        pdf_drop_obj(ctx, resources);
        fz_drop_buffer(ctx, baseContent);
        fz_drop_buffer(ctx, buffer);
    }
    fz_catch(ctx)
        fz_rethrow(ctx);
}

bool PdfEditor::setFormFieldOptions(int pageIndex, int widgetIndex, const QStringList &labels,
                                    const QStringList &values, int defaultIndex, bool multiSelect)
{
    m_error.clear();
    if (!m_doc || pageIndex < 0 || widgetIndex < 0 || labels.size() != values.size()
        || defaultIndex < -1 || defaultIndex >= labels.size()) {
        m_error = "Invalid form field options.";
        return false;
    }
    QSet<QString> uniqueValues;
    for (int i = 0; i < labels.size(); ++i) {
        if (labels[i].trimmed().isEmpty() || values[i].isEmpty()
            || labels[i].contains(QChar::Null) || values[i].contains(QChar::Null)
            || uniqueValues.contains(values[i])) {
            m_error = "Options must have nonempty labels and unique, nonempty values.";
            return false;
        }
        uniqueValues.insert(values[i]);
    }
    pdf_page *page = nullptr;
    int found = 0;
    fz_var(page);
    fz_var(found);
    fz_try(m_ctx)
    {
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA"))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing fields in XFA forms is not supported");
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;
            found = 1;
            pdf_obj *object = pdf_annot_obj(m_ctx, widget);
            const int flags = pdf_field_flags(m_ctx, object);
            const auto type = pdf_widget_type(m_ctx, widget);
            const bool list = type == PDF_WIDGET_TYPE_LISTBOX
                && pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, object, "PDFatHomeListBox"));
            if ((!list && type != PDF_WIDGET_TYPE_COMBOBOX)
                || (flags & (PDF_CH_FIELD_IS_EDIT | PDF_CH_FIELD_IS_SORT))
                || (!list && (flags & PDF_CH_FIELD_IS_MULTI_SELECT)))
                fz_throw(m_ctx, FZ_ERROR_GENERIC,
                         "Only non-editable, unsorted dropdowns and PDF@home list boxes can be edited");
            if (pdf_annot_flags(m_ctx, widget) & PDF_ANNOT_IS_LOCKED)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is locked");
            if (pdf_dict_get(m_ctx, object, PDF_NAME(Parent))
                || pdf_dict_get(m_ctx, object, PDF_NAME(Kids)))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing linked choice fields is not supported");
            pdf_obj *order = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/CO");
            if (pdf_array_find(m_ctx, order, object) >= 0
                || (list && (pdf_array_len(m_ctx, order) > 0
                             || pdf_dict_get(m_ctx, object, PDF_NAME(AA))
                             || pdf_dict_get(m_ctx, object, PDF_NAME(A)))))
                fz_throw(m_ctx, FZ_ERROR_GENERIC,
                         "Editing choice fields with actions or calculations is not supported");

            const char *current = pdf_field_value(m_ctx, object);
            const QString currentValue = current ? QString::fromUtf8(current) : QString();
            FormField currentField;
            if (list)
                readListBox(m_ctx, object, &currentField);
            const bool hadValue = list ? !currentField.selectedValues.isEmpty()
                                       : !currentValue.isEmpty();
            pdf_obj *options = pdf_dict_put_array(m_ctx, object, PDF_NAME(Opt), labels.size());
            for (int i = 0; i < labels.size(); ++i) {
                const QByteArray label = labels[i].toUtf8();
                const QByteArray value = values[i].toUtf8();
                if (label == value) {
                    pdf_array_push_text_string(m_ctx, options, label.constData());
                } else {
                    pdf_obj *pair = pdf_array_push_array(m_ctx, options, 2);
                    pdf_array_push_text_string(m_ctx, pair, value.constData());
                    pdf_array_push_text_string(m_ctx, pair, label.constData());
                }
            }
            if (defaultIndex >= 0) {
                const QByteArray value = values[defaultIndex].toUtf8();
                pdf_dict_put_text_string(m_ctx, object, PDF_NAME(DV), value.constData());
            } else {
                pdf_dict_del(m_ctx, object, PDF_NAME(DV));
            }
            if (list) {
                QStringList retained;
                for (const QString &value : values) {
                    if (currentField.selectedValues.contains(value)) {
                        retained.append(value);
                        if (!multiSelect)
                            break;
                    }
                }
                if (!hadValue && defaultIndex >= 0)
                    retained.append(values[defaultIndex]);
                pdf_dict_put_int(m_ctx, object, PDF_NAME(Ff),
                                 multiSelect ? flags | PDF_CH_FIELD_IS_MULTI_SELECT
                                             : flags & ~PDF_CH_FIELD_IS_MULTI_SELECT);
                setListBoxSelection(m_ctx, object, values, retained, multiSelect);
                pdf_dict_del(m_ctx, object, PDF_NAME(TI));
                updateListBoxAppearance(m_ctx, m_doc, widget);
            } else if (hadValue && !uniqueValues.contains(currentValue)) {
                pdf_dict_del(m_ctx, object, PDF_NAME(V));
            } else if (!hadValue && defaultIndex >= 0) {
                const QByteArray value = values[defaultIndex].toUtf8();
                pdf_dict_put_text_string(m_ctx, object, PDF_NAME(V), value.constData());
            }
            if (!list) {
                pdf_dict_del(m_ctx, object, PDF_NAME(I));
                pdf_dict_puts(m_ctx, object, "PDFatHomeDropdown", PDF_TRUE);
                updateComboAppearance(m_ctx, m_doc, widget);
            }
            break;
        }
    }
    fz_always(m_ctx)
        pdf_drop_page(m_ctx, page);
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found) {
        m_error = "That form field could not be found.";
        return false;
    }
    clearSelectionTextCache();
    return true;
}

bool PdfEditor::setListBoxValues(int pageIndex, int widgetIndex, const QStringList &values,
                                 bool *pageLocal)
{
    m_error.clear();
    if (pageLocal)
        *pageLocal = false;
    if (!m_doc || pageIndex < 0 || widgetIndex < 0) {
        m_error = "Invalid list box.";
        return false;
    }
    pdf_page *page = nullptr;
    int found = 0;
    int local = 0;
    fz_var(page);
    fz_var(found);
    fz_var(local);
    fz_try(m_ctx)
    {
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA"))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing fields in XFA forms is not supported");
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;
            found = 1;
            pdf_obj *object = pdf_annot_obj(m_ctx, widget);
            if (pdf_widget_type(m_ctx, widget) != PDF_WIDGET_TYPE_LISTBOX
                || !pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, object, "PDFatHomeListBox")))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Only PDF@home list boxes support this selection");
            if (pdf_widget_is_readonly(m_ctx, widget))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is read-only");
            pdf_obj *order = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/CO");
            if (pdf_array_len(m_ctx, order) > 0 || pdf_dict_get(m_ctx, object, PDF_NAME(AA))
                || pdf_dict_get(m_ctx, object, PDF_NAME(A))
                || pdf_dict_get(m_ctx, object, PDF_NAME(Parent))
                || pdf_dict_get(m_ctx, object, PDF_NAME(Kids)))
                fz_throw(m_ctx, FZ_ERROR_GENERIC,
                         "List boxes with actions, calculations, or linked fields are not supported");
            const bool multi = (pdf_field_flags(m_ctx, object) & PDF_CH_FIELD_IS_MULTI_SELECT) != 0;
            if (!multi && values.size() > 1)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This list box allows only one selection");
            QStringList options;
            for (int i = 0; i < pdf_choice_field_option_count(m_ctx, object); ++i)
                options.append(QString::fromUtf8(pdf_choice_field_option(m_ctx, object, 1, i)));
            QSet<QString> seen;
            for (const QString &value : values) {
                if (!options.contains(value) || seen.contains(value))
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "Invalid list box selection");
                seen.insert(value);
            }
            setListBoxSelection(m_ctx, object, options, values, multi);
            if (!values.isEmpty()) {
                int last = -1;
                for (const QString &value : values)
                    last = qMax(last, options.indexOf(value));
                const fz_rect rect = pdf_annot_rect(m_ctx, widget);
                const int rows = qMax(1, int((std::abs(rect.y1 - rect.y0) - 4) / (12.0 * 1.116)));
                const int top = qMax(0, pdf_dict_get_int(m_ctx, object, PDF_NAME(TI)));
                if (last < top || last >= top + rows)
                    pdf_dict_put_int(m_ctx, object, PDF_NAME(TI), qMax(0, last - rows + 1));
            }
            updateListBoxAppearance(m_ctx, m_doc, widget);
            local = pdf_dict_get(m_ctx, object, PDF_NAME(T)) != nullptr;
            break;
        }
    }
    fz_always(m_ctx)
        pdf_drop_page(m_ctx, page);
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found) {
        m_error = "That list box could not be found.";
        return false;
    }
    if (pageLocal)
        *pageLocal = local != 0;
    clearSelectionTextCache();
    return true;
}

bool PdfEditor::resetFormFields(int *resetCount, int *skippedCount)
{
    m_error.clear();
    if (resetCount)
        *resetCount = 0;
    if (skippedCount)
        *skippedCount = 0;
    if (!m_doc || m_hasDigitalSignatures) {
        m_error = "The document is not editable or contains a digital signature.";
        return false;
    }

    pdf_page *page = nullptr;
    int reset = 0;
    int skipped = 0;
    QSet<int> radioGroups;
    QSet<int> updatedWidgets;
    fz_var(page);
    fz_var(reset);
    fz_var(skipped);
    fz_try(m_ctx)
    {
        if (!pdf_has_permission(m_ctx, m_doc, FZ_PERMISSION_FORM))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "This PDF does not permit filling form fields");
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA")
            || pdf_array_len(m_ctx, pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc),
                                                  "Root/AcroForm/CO")) > 0)
            fz_throw(m_ctx, FZ_ERROR_GENERIC,
                     "Resetting XFA or calculated forms is not supported");
        const int pageCount = pdf_count_pages(m_ctx, m_doc);
        for (int pageIndex = 0; pageIndex < pageCount; ++pageIndex) {
            page = pdf_load_page(m_ctx, m_doc, pageIndex);
            updatedWidgets.clear();
            int widgetIndex = 0;
            for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
                 widget = pdf_next_widget(m_ctx, widget), ++widgetIndex) {
                pdf_obj *object = pdf_annot_obj(m_ctx, widget);
                const auto type = pdf_widget_type(m_ctx, widget);
                if (type == PDF_WIDGET_TYPE_BUTTON)
                    continue;
                if (type == PDF_WIDGET_TYPE_SIGNATURE
                    && !pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, object,
                                                       "PDFatHomeVisualSignature")))
                    continue;
                pdf_obj *radio = type == PDF_WIDGET_TYPE_RADIOBUTTON
                                     ? editableRadioParent(m_ctx, object) : nullptr;
                if (radio) {
                    const int number = pdf_to_num(m_ctx, radio);
                    if (!number) {
                        ++skipped;
                        continue;
                    }
                    if (radioGroups.contains(number))
                        continue;
                    radioGroups.insert(number);
                }
                bool restricted = pdf_widget_is_readonly(m_ctx, widget)
                    || (pdf_annot_flags(m_ctx, widget)
                        & (PDF_ANNOT_IS_LOCKED | PDF_ANNOT_IS_READ_ONLY
                           | PDF_ANNOT_IS_LOCKED_CONTENTS));
                if (type == PDF_WIDGET_TYPE_SIGNATURE) {
                    pdf_obj *stamp = pdf_dict_gets(m_ctx, object, "PDFatHomeVisualStamp");
                    restricted = restricted || (pdf_dict_get_int(m_ctx, stamp, PDF_NAME(F))
                        & (PDF_ANNOT_IS_LOCKED | PDF_ANNOT_IS_READ_ONLY
                           | PDF_ANNOT_IS_LOCKED_CONTENTS));
                }
                if (radio) {
                    pdf_obj *kids = pdf_dict_get(m_ctx, radio, PDF_NAME(Kids));
                    restricted = restricted || pdf_dict_get(m_ctx, radio, PDF_NAME(A))
                        || pdf_dict_get(m_ctx, radio, PDF_NAME(AA));
                    for (int i = 0; i < pdf_array_len(m_ctx, kids); ++i) {
                        pdf_obj *kid = pdf_array_get(m_ctx, kids, i);
                        const int flags = pdf_dict_get_int(m_ctx, kid, PDF_NAME(F));
                        if ((pdf_field_flags(m_ctx, kid) & PDF_FIELD_IS_READ_ONLY)
                            || (flags & (PDF_ANNOT_IS_LOCKED | PDF_ANNOT_IS_READ_ONLY
                                         | PDF_ANNOT_IS_LOCKED_CONTENTS))
                            || pdf_dict_get(m_ctx, kid, PDF_NAME(A))
                            || pdf_dict_get(m_ctx, kid, PDF_NAME(AA)))
                            restricted = true;
                    }
                } else {
                    restricted = restricted || pdf_dict_get(m_ctx, object, PDF_NAME(Parent))
                        || pdf_dict_get(m_ctx, object, PDF_NAME(Kids))
                        || !pdf_dict_get(m_ctx, object, PDF_NAME(T))
                        || pdf_dict_get(m_ctx, object, PDF_NAME(A))
                        || pdf_dict_get(m_ctx, object, PDF_NAME(AA))
                        || type == PDF_WIDGET_TYPE_RADIOBUTTON
                        || (type == PDF_WIDGET_TYPE_LISTBOX
                            && !pdf_to_bool(m_ctx, pdf_dict_gets(
                                m_ctx, object, "PDFatHomeListBox")))
                        || (type == PDF_WIDGET_TYPE_SIGNATURE
                            && !fillableSignatureField(m_ctx, object));
                }
                if (restricted) {
                    ++skipped;
                    continue;
                }
                if (type == PDF_WIDGET_TYPE_SIGNATURE) {
                    pdf_annot *stamp = signatureStamp(m_ctx, page, object);
                    pdf_obj *originalFlags = pdf_dict_gets(m_ctx, object,
                                                           "PDFatHomeOriginalFlags");
                    if (!stamp || !originalFlags)
                        fz_throw(m_ctx, FZ_ERROR_FORMAT, "The visual signature is incomplete");
                    pdf_set_annot_flags(m_ctx, widget, pdf_to_int(m_ctx, originalFlags));
                    pdf_delete_annot(m_ctx, page, stamp);
                    pdf_dict_dels(m_ctx, object, "PDFatHomeVisualSignature");
                    pdf_dict_dels(m_ctx, object, "PDFatHomeSignatureImage");
                    pdf_dict_dels(m_ctx, object, "PDFatHomeVisualStamp");
                    pdf_dict_dels(m_ctx, object, "PDFatHomeOriginalFlags");
                    pdf_dict_del(m_ctx, object, PDF_NAME(AP));
                } else if (type == PDF_WIDGET_TYPE_LISTBOX) {
                    QStringList options;
                    for (int i = 0; i < pdf_choice_field_option_count(m_ctx, object); ++i)
                        options.append(QString::fromUtf8(
                            pdf_choice_field_option(m_ctx, object, 1, i)));
                    QStringList defaults;
                    pdf_obj *dv = pdf_dict_get_inheritable(m_ctx, object, PDF_NAME(DV));
                    if (pdf_is_string(m_ctx, dv))
                        defaults.append(QString::fromUtf8(pdf_to_text_string(m_ctx, dv)));
                    else if (dv && !pdf_is_null(m_ctx, dv))
                        fz_throw(m_ctx, FZ_ERROR_FORMAT, "Unsupported list box default value");
                    if (!defaults.isEmpty() && !options.contains(defaults.first()))
                        fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid list box default value");
                    setListBoxSelection(m_ctx, object, options, defaults,
                                        (pdf_field_flags(m_ctx, object)
                                         & PDF_CH_FIELD_IS_MULTI_SELECT) != 0);
                } else if (type == PDF_WIDGET_TYPE_CHECKBOX || radio) {
                    // Keep the existing button appearances; MuPDF's reset regenerates them.
                    pdf_obj *field = radio ? radio : object;
                    pdf_obj *dv = pdf_dict_get(m_ctx, field, PDF_NAME(DV));
                    if (dv)
                        pdf_dict_put(m_ctx, field, PDF_NAME(V), dv);
                    else
                        pdf_dict_del(m_ctx, field, PDF_NAME(V));
                    pdf_obj *kids = radio ? pdf_dict_get(m_ctx, radio, PDF_NAME(Kids)) : nullptr;
                    const int count = radio ? pdf_array_len(m_ctx, kids) : 1;
                    for (int i = 0; i < count; ++i) {
                        pdf_obj *button = radio ? pdf_array_get(m_ctx, kids, i) : object;
                        if (radio) {
                            pdf_obj *buttonDefault = pdf_dict_get(m_ctx, button, PDF_NAME(DV));
                            if (buttonDefault)
                                pdf_dict_put(m_ctx, button, PDF_NAME(V), buttonDefault);
                            else
                                pdf_dict_del(m_ctx, button, PDF_NAME(V));
                        }
                        pdf_obj *value = pdf_dict_get_inheritable(m_ctx, button, PDF_NAME(V));
                        pdf_obj *appearances = pdf_dict_getp(m_ctx, button, "AP/N");
                        if (!pdf_is_name(m_ctx, value)
                            || !pdf_dict_get(m_ctx, appearances, value))
                            value = PDF_NAME(Off);
                        pdf_dict_put(m_ctx, button, PDF_NAME(AS), value);
                    }
                } else {
                    pdf_field_reset(m_ctx, m_doc, object);
                    if (type == PDF_WIDGET_TYPE_COMBOBOX)
                        pdf_dict_del(m_ctx, object, PDF_NAME(I));
                }
                ++reset;
                updatedWidgets.insert(widgetIndex);
            }
            if (reset > 0)
                pdf_update_page(m_ctx, page);
            widgetIndex = 0;
            for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
                 widget = pdf_next_widget(m_ctx, widget), ++widgetIndex) {
                if (!updatedWidgets.contains(widgetIndex))
                    continue;
                pdf_obj *object = pdf_annot_obj(m_ctx, widget);
                if (pdf_widget_type(m_ctx, widget) == PDF_WIDGET_TYPE_COMBOBOX
                    && pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, object, "PDFatHomeDropdown")))
                    updateComboAppearance(m_ctx, m_doc, widget);
                else if (pdf_widget_type(m_ctx, widget) == PDF_WIDGET_TYPE_LISTBOX
                         && pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, object, "PDFatHomeListBox")))
                    updateListBoxAppearance(m_ctx, m_doc, widget);
            }
            pdf_drop_page(m_ctx, page);
            page = nullptr;
        }
    }
    fz_always(m_ctx)
        pdf_drop_page(m_ctx, page);
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (resetCount)
        *resetCount = reset;
    if (skippedCount)
        *skippedCount = skipped;
    clearSelectionTextCache();
    return true;
}

bool PdfEditor::setFormFieldStyle(int pageIndex, int widgetIndex, const QString &fontFamily,
                                  const QColor &color, CheckMark mark, bool preserveFont,
                                  bool preserveColor, bool preserveMark)
{
    m_error.clear();
    if (!m_doc || pageIndex < 0 || widgetIndex < 0 || !color.isValid()
        || !AnnotationFonts::families().contains(fontFamily)
        || (mark != CheckMark::Check && mark != CheckMark::Cross && mark != CheckMark::Shade)) {
        m_error = "Invalid form field style.";
        return false;
    }
    pdf_page *page = nullptr;
    fz_font *font = nullptr;
    fz_buffer *buffer = nullptr;
    pdf_obj *resources = nullptr;
    pdf_obj *newAppearance = nullptr;
    int found = 0;
    fz_var(page);
    fz_var(font);
    fz_var(buffer);
    fz_var(resources);
    fz_var(newAppearance);
    fz_var(found);
    const QByteArray fontName = AnnotationFonts::pdfName(fontFamily).toLatin1();
    const QByteArray baseFont = (fontFamily == QLatin1String("Times")
                                    ? QStringLiteral("Times-Roman") : fontFamily).toLatin1();
    const float rgb[] = { float(color.redF()), float(color.greenF()), float(color.blueF()) };
    fz_try(m_ctx)
    {
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA"))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing fields in XFA forms is not supported");
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;
            found = 1;
            const auto type = pdf_widget_type(m_ctx, widget);
            if (type != PDF_WIDGET_TYPE_TEXT && type != PDF_WIDGET_TYPE_CHECKBOX)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Only text fields and checkboxes can be styled");
            if (pdf_annot_flags(m_ctx, widget) & PDF_ANNOT_IS_LOCKED)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is locked");
            pdf_obj *object = pdf_annot_obj(m_ctx, widget);
            if (pdf_dict_get(m_ctx, object, PDF_NAME(Parent))
                || pdf_dict_get(m_ctx, object, PDF_NAME(Kids)))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Styling linked fields is not supported");
            if (type == PDF_WIDGET_TYPE_TEXT) {
                if (!preserveFont) {
                    pdf_obj *form = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm");
                    pdf_obj *dr = pdf_dict_get(m_ctx, form, PDF_NAME(DR));
                    if (!dr) dr = pdf_dict_put_dict(m_ctx, form, PDF_NAME(DR), 1);
                    if (!pdf_is_dict(m_ctx, dr))
                        fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid AcroForm resources");
                    pdf_obj *fonts = pdf_dict_get(m_ctx, dr, PDF_NAME(Font));
                    if (!fonts) fonts = pdf_dict_put_dict(m_ctx, dr, PDF_NAME(Font), 1);
                    if (!pdf_is_dict(m_ctx, fonts))
                        fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid AcroForm fonts");
                    pdf_obj *existingFont = pdf_dict_gets(m_ctx, fonts, fontName.constData());
                    if (existingFont) {
                        const char *existingBase = pdf_to_name(
                            m_ctx, pdf_dict_get(m_ctx, existingFont, PDF_NAME(BaseFont)));
                        if (!existingBase || std::strcmp(existingBase, baseFont.constData()) != 0)
                            fz_throw(m_ctx, FZ_ERROR_GENERIC,
                                     "This form uses the selected font name for a different font");
                    } else {
                        font = fz_new_base14_font(m_ctx, baseFont.constData());
                        pdf_dict_puts_drop(m_ctx, fonts, fontName.constData(),
                                           pdf_add_simple_font(m_ctx, m_doc, font,
                                                               PDF_SIMPLE_ENCODING_LATIN));
                    }
                }
                pdf_obj *appearance = pdf_dict_get_inheritable(m_ctx, object, PDF_NAME(DA));
                if (!appearance)
                    appearance = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/DA");
                char oldFont[128] = {};
                float size = 12;
                int oldColorCount = 0;
                float oldColor[4] = {};
                if (appearance)
                    pdf_parse_default_appearance_unmapped(m_ctx, pdf_to_str_buf(m_ctx, appearance),
                                                         oldFont, sizeof(oldFont), &size,
                                                         &oldColorCount, oldColor);
                if (preserveFont && !oldFont[0])
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "Cannot preserve this field's font");
                pdf_set_annot_default_appearance(m_ctx, widget,
                                                 preserveFont ? oldFont : fontName.constData(),
                                                 size, preserveColor ? oldColorCount : 3,
                                                 preserveColor ? oldColor : rgb);
                pdf_update_annot(m_ctx, widget);
            } else {
                if (preserveMark) {
                    const char *caption = pdf_to_text_string(
                        m_ctx, pdf_dict_getp(m_ctx, object, "MK/CA"));
                    if (!caption || (std::strcmp(caption, "4") != 0
                                     && std::strcmp(caption, "8") != 0
                                     && std::strcmp(caption, "n") != 0))
                        fz_throw(m_ctx, FZ_ERROR_GENERIC,
                                 "Cannot preserve this checkbox's mark; choose a mark to apply");
                }
                pdf_obj *off = pdf_dict_getp(m_ctx, object, "AP/N/Off");
                pdf_obj *on = pdf_button_field_on_state(m_ctx, object);
                if (!off || !on || !pdf_is_stream(m_ctx, off))
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "Checkbox appearances cannot be styled");
                const fz_rect box = pdf_dict_get_rect(m_ctx, off, PDF_NAME(BBox));
                const fz_matrix matrix = pdf_to_matrix(m_ctx, pdf_dict_get(m_ctx, off, PDF_NAME(Matrix)));
                const float w = box.x1 - box.x0, h = box.y1 - box.y0;
                if (w <= 0 || h <= 0 || std::abs(matrix.a * matrix.d - matrix.b * matrix.c) < 0.000001f)
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "Invalid checkbox appearance bounds");
                const fz_matrix inverse = fz_invert_matrix(matrix);
                resources = pdf_new_dict(m_ctx, m_doc, 1);
                pdf_obj *xobjects = pdf_dict_put_dict(m_ctx, resources, PDF_NAME(XObject), 1);
                pdf_dict_puts(m_ctx, xobjects, "Background", off);
                buffer = fz_new_buffer(m_ctx, 256);
                fz_append_printf(m_ctx, buffer, "q %g %g %g %g %g %g cm /Background Do Q\n"
                                 "q %g %g %g RG %g %g %g rg\n",
                                 inverse.a, inverse.b, inverse.c, inverse.d, inverse.e, inverse.f,
                                 rgb[0], rgb[1], rgb[2], rgb[0], rgb[1], rgb[2]);
                fz_append_printf(m_ctx, buffer, "%g w 1 J 1 j\n", qMin(w, h) * 0.1f);
                if (mark == CheckMark::Check)
                    fz_append_printf(m_ctx, buffer, "%g %g m %g %g l %g %g l S\n",
                                     box.x0+w*.2f, box.y0+h*.5f, box.x0+w*.43f, box.y0+h*.23f,
                                     box.x0+w*.84f, box.y0+h*.8f);
                else if (mark == CheckMark::Cross)
                    fz_append_printf(m_ctx, buffer, "%g %g m %g %g l %g %g m %g %g l S\n",
                                     box.x0+w*.23f, box.y0+h*.23f, box.x0+w*.77f, box.y0+h*.77f,
                                     box.x0+w*.23f, box.y0+h*.77f, box.x0+w*.77f, box.y0+h*.23f);
                else
                    fz_append_printf(m_ctx, buffer, "%g %g %g %g re f\n",
                                     box.x0+w*.2f, box.y0+h*.2f, w*.6f, h*.6f);
                fz_append_string(m_ctx, buffer, "Q\n");
                newAppearance = pdf_new_xobject(m_ctx, m_doc, box, matrix, resources, buffer);
                pdf_dict_put(m_ctx, pdf_dict_getp(m_ctx, object, "AP/N"), on, newAppearance);
                pdf_obj *mk = pdf_dict_get(m_ctx, object, PDF_NAME(MK));
                if (!mk) mk = pdf_dict_put_dict(m_ctx, object, PDF_NAME(MK), 1);
                pdf_dict_put_text_string(m_ctx, mk, PDF_NAME(CA),
                                         mark == CheckMark::Cross ? "8" : mark == CheckMark::Shade ? "n" : "4");
                char da[100];
                pdf_print_default_appearance(m_ctx, da, sizeof(da), "ZaDb", 0, 3, rgb);
                pdf_dict_put_string(m_ctx, object, PDF_NAME(DA), da, std::strlen(da));
            }
            break;
        }
    }
    fz_always(m_ctx)
    {
        pdf_drop_obj(m_ctx, newAppearance);
        pdf_drop_obj(m_ctx, resources);
        fz_drop_buffer(m_ctx, buffer);
        fz_drop_font(m_ctx, font);
        pdf_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found) {
        m_error = "That form field could not be found.";
        return false;
    }
    clearSelectionTextCache();
    return true;
}

bool PdfEditor::nextFormFieldName(FormFieldType type, QString *name)
{
    m_error.clear();
    if (!m_doc || !name) {
        m_error = "No document or field name result was provided.";
        return false;
    }
    if (type != FormFieldType::Text && type != FormFieldType::CheckBox
        && type != FormFieldType::ComboBox && type != FormFieldType::ListBox
        && type != FormFieldType::Signature) {
        m_error = "Unsupported form field type.";
        return false;
    }
    char buffer[128] = {};
    fz_try(m_ctx)
    {
        pdf_create_field_name(m_ctx, m_doc,
                              type == FormFieldType::Text ? "Text"
                              : type == FormFieldType::CheckBox ? "CheckBox"
                              : type == FormFieldType::ComboBox ? "Dropdown"
                              : type == FormFieldType::ListBox ? "ListBox" : "Signature",
                              buffer, sizeof(buffer));
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    *name = QString::fromUtf8(buffer);
    return true;
}

bool PdfEditor::addFormField(int pageIndex, const QRectF &bounds, FormFieldType type,
                             const QString &name, bool *documentMayHaveChanged)
{
    m_error.clear();
    if (documentMayHaveChanged)
        *documentMayHaveChanged = false;
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (pageIndex < 0 || !bounds.isValid() || bounds.width() < 6.0
        || bounds.height() < 6.0) {
        m_error = "Choose a larger area on the page.";
        return false;
    }
    if (type != FormFieldType::Text && type != FormFieldType::CheckBox
        && type != FormFieldType::ComboBox && type != FormFieldType::ListBox
        && type != FormFieldType::Signature) {
        m_error = "Unsupported form field type.";
        return false;
    }
    if (name.isEmpty() || name.contains(QLatin1Char('.'))
        || name.contains(QChar::Null)) {
        m_error = "Enter a unique field name without periods.";
        return false;
    }

    const QByteArray nameUtf8 = name.toUtf8();
    const fz_rect rect = fz_make_rect(float(bounds.left()), float(bounds.top()),
                                      float(bounds.right()), float(bounds.bottom()));
    pdf_page *page = nullptr;
    pdf_annot *widget = nullptr;
    fz_font *font = nullptr;
    fz_var(page);
    fz_var(widget);
    fz_var(font);

    fz_try(m_ctx)
    {
        pdf_obj *root = pdf_dict_get(m_ctx, pdf_trailer(m_ctx, m_doc), PDF_NAME(Root));
        pdf_obj *form = pdf_dict_get(m_ctx, root, PDF_NAME(AcroForm));
        if (form && !pdf_is_dict(m_ctx, form))
            fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid AcroForm dictionary");
        if (form && pdf_dict_get(m_ctx, form, PDF_NAME(XFA)))
            fz_throw(m_ctx, FZ_ERROR_GENERIC,
                     "Adding fields to XFA forms is not supported");
        pdf_obj *fields = form ? pdf_dict_get(m_ctx, form, PDF_NAME(Fields)) : nullptr;
        if (fields && !pdf_is_array(m_ctx, fields))
            fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid AcroForm fields array");
        if (fields && pdf_lookup_field(m_ctx, fields, nameUtf8.constData()))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "A field with that name already exists");

        if (documentMayHaveChanged)
            *documentMayHaveChanged = true;
        if (!form)
            form = pdf_dict_put_dict(m_ctx, root, PDF_NAME(AcroForm), 2);
        if (!fields)
            fields = pdf_dict_put_array(m_ctx, form, PDF_NAME(Fields), 1);
        if (type == FormFieldType::Text || type == FormFieldType::ComboBox
            || type == FormFieldType::ListBox) {
            pdf_obj *resources = pdf_dict_get(m_ctx, form, PDF_NAME(DR));
            if (!resources)
                resources = pdf_dict_put_dict(m_ctx, form, PDF_NAME(DR), 1);
            if (!pdf_is_dict(m_ctx, resources))
                fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid AcroForm resources");
            pdf_obj *fonts = pdf_dict_get(m_ctx, resources, PDF_NAME(Font));
            if (!fonts)
                fonts = pdf_dict_put_dict(m_ctx, resources, PDF_NAME(Font), 1);
            if (!pdf_is_dict(m_ctx, fonts))
                fz_throw(m_ctx, FZ_ERROR_FORMAT, "Invalid AcroForm fonts");
            if (!pdf_dict_gets(m_ctx, fonts, "Helv")) {
                font = fz_new_base14_font(m_ctx, "Helvetica");
                pdf_dict_puts_drop(m_ctx, fonts, "Helv",
                                   pdf_add_simple_font(m_ctx, m_doc, font,
                                                       PDF_SIMPLE_ENCODING_LATIN));
            }
        }

        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        widget = pdf_create_annot_raw(m_ctx, page, PDF_ANNOT_WIDGET);
        pdf_obj *object = pdf_annot_obj(m_ctx, widget);
        pdf_dict_put(m_ctx, object, PDF_NAME(FT),
                     type == FormFieldType::Text ? PDF_NAME(Tx)
                     : type == FormFieldType::CheckBox ? PDF_NAME(Btn)
                     : type == FormFieldType::Signature ? PDF_NAME(Sig) : PDF_NAME(Ch));
        if (type == FormFieldType::Signature)
            pdf_dict_puts(m_ctx, object, "PDFatHomeSignatureField", PDF_TRUE);
        if (type == FormFieldType::ComboBox || type == FormFieldType::ListBox) {
            if (type == FormFieldType::ComboBox)
                pdf_dict_put_int(m_ctx, object, PDF_NAME(Ff), PDF_CH_FIELD_IS_COMBO);
            pdf_dict_put_array(m_ctx, object, PDF_NAME(Opt), 0);
            pdf_dict_puts(m_ctx, object,
                          type == FormFieldType::ComboBox ? "PDFatHomeDropdown" : "PDFatHomeListBox",
                          PDF_TRUE);
        }
        pdf_dict_put_text_string(m_ctx, object, PDF_NAME(T), nameUtf8.constData());
        pdf_dict_put_int(m_ctx, object, PDF_NAME(F), PDF_ANNOT_IS_PRINT);
        pdf_set_annot_rect(m_ctx, widget, rect);
        pdf_set_annot_border_width(m_ctx, widget, 1.0f);
        pdf_obj *mk = pdf_dict_put_dict(m_ctx, object, PDF_NAME(MK), 2);
        const int pageRotation = pdf_dict_get_inheritable_int(
            m_ctx, pdf_lookup_page_obj(m_ctx, m_doc, pageIndex), PDF_NAME(Rotate));
        const int normalizedRotation = ((pageRotation % 360) + 360) % 360;
        const int widgetRotation = (90 * ((normalizedRotation + 45) / 90)) % 360;
        if (widgetRotation)
            pdf_dict_put_int(m_ctx, mk, PDF_NAME(R), widgetRotation);
        pdf_obj *border = pdf_dict_put_array(m_ctx, mk, PDF_NAME(BC), 1);
        pdf_array_push_real(m_ctx, border, 0);
        if (type == FormFieldType::ListBox)
            pdf_array_push_real(m_ctx, pdf_dict_put_array(m_ctx, mk, PDF_NAME(BG), 1), 1);
        if (type == FormFieldType::Text || type == FormFieldType::ComboBox
            || type == FormFieldType::ListBox) {
            const float black[] = { 0 };
            pdf_set_annot_default_appearance(m_ctx, widget, "Helv",
                                             type == FormFieldType::ListBox ? 12 : 0, 1, black);
        } else if (type == FormFieldType::CheckBox) {
            pdf_dict_put(m_ctx, object, PDF_NAME(V), PDF_NAME(Off));
            pdf_dict_put(m_ctx, object, PDF_NAME(AS), PDF_NAME(Off));
        }
        pdf_array_push(m_ctx, fields, object);
        pdf_update_annot(m_ctx, widget);
        if (type == FormFieldType::ComboBox)
            updateComboAppearance(m_ctx, m_doc, widget);
        else if (type == FormFieldType::ListBox)
            updateListBoxAppearance(m_ctx, m_doc, widget);
    }
    fz_always(m_ctx)
    {
        fz_drop_font(m_ctx, font);
        pdf_drop_annot(m_ctx, widget);
        pdf_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    clearSelectionTextCache();
    return true;
}

bool PdfEditor::setFormFieldBounds(int pageIndex, int widgetIndex, const QRectF &bounds)
{
    m_error.clear();
    if (!m_doc || pageIndex < 0 || widgetIndex < 0 || !bounds.isValid()
        || bounds.width() < 6.0 || bounds.height() < 6.0) {
        m_error = "Invalid form field or area.";
        return false;
    }
    pdf_page *page = nullptr;
    int found = 0;
    fz_var(page);
    fz_var(found);
    fz_try(m_ctx)
    {
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA"))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing fields in XFA forms is not supported");
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;
            found = 1;
            const auto type = pdf_widget_type(m_ctx, widget);
            if (type != PDF_WIDGET_TYPE_TEXT && type != PDF_WIDGET_TYPE_CHECKBOX
                && type != PDF_WIDGET_TYPE_COMBOBOX
                && !(type == PDF_WIDGET_TYPE_LISTBOX
                     && pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, pdf_annot_obj(m_ctx, widget),
                                                        "PDFatHomeListBox")))
                && !(type == PDF_WIDGET_TYPE_SIGNATURE
                     && editableSignatureField(m_ctx, pdf_annot_obj(m_ctx, widget)))
                && !(type == PDF_WIDGET_TYPE_RADIOBUTTON
                     && editableRadioParent(m_ctx, pdf_annot_obj(m_ctx, widget))))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field type cannot be resized");
            if (pdf_annot_flags(m_ctx, widget) & PDF_ANNOT_IS_LOCKED)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is locked");
            if (type == PDF_WIDGET_TYPE_SIGNATURE && pdf_widget_is_readonly(m_ctx, widget))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is read-only");
            const fz_rect rect = fz_make_rect(float(bounds.left()), float(bounds.top()),
                                               float(bounds.right()), float(bounds.bottom()));
            pdf_set_annot_rect(m_ctx, widget, rect);
            if (type == PDF_WIDGET_TYPE_LISTBOX)
                updateListBoxAppearance(m_ctx, m_doc, widget);
            else if (type == PDF_WIDGET_TYPE_RADIOBUTTON) {
                pdf_annot_request_resynthesis(m_ctx, widget);
                pdf_update_annot(m_ctx, widget);
            } else if (type == PDF_WIDGET_TYPE_SIGNATURE) {
                updateSignatureAppearance(m_ctx, m_doc, widget);
                positionSignatureStamp(m_ctx, m_doc, page, widget);
            }
            break;
        }
    }
    fz_always(m_ctx)
        pdf_drop_page(m_ctx, page);
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found) {
        m_error = "That form field could not be found.";
        return false;
    }
    return true;
}

bool PdfEditor::renameFormField(int pageIndex, int widgetIndex, const QString &name)
{
    m_error.clear();
    if (!m_doc || pageIndex < 0 || widgetIndex < 0) {
        m_error = "Invalid form field.";
        return false;
    }
    if (name.trimmed().isEmpty() || name.contains(QLatin1Char('.'))
        || name.contains(QChar::Null)) {
        m_error = "Enter a unique field name without periods.";
        return false;
    }
    const QByteArray nameUtf8 = name.toUtf8();
    pdf_page *page = nullptr;
    int found = 0;
    fz_var(page);
    fz_var(found);
    fz_try(m_ctx)
    {
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA"))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing fields in XFA forms is not supported");
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;
            found = 1;
            const auto type = pdf_widget_type(m_ctx, widget);
            if (type != PDF_WIDGET_TYPE_TEXT && type != PDF_WIDGET_TYPE_CHECKBOX
                && type != PDF_WIDGET_TYPE_COMBOBOX
                && !(type == PDF_WIDGET_TYPE_LISTBOX
                     && pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, pdf_annot_obj(m_ctx, widget),
                                                        "PDFatHomeListBox")))
                && !(type == PDF_WIDGET_TYPE_SIGNATURE
                     && editableSignatureField(m_ctx, pdf_annot_obj(m_ctx, widget))))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field type cannot be renamed");
            if (pdf_annot_flags(m_ctx, widget) & PDF_ANNOT_IS_LOCKED)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is locked");
            if (type == PDF_WIDGET_TYPE_SIGNATURE && pdf_widget_is_readonly(m_ctx, widget))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is read-only");
            pdf_obj *object = pdf_annot_obj(m_ctx, widget);
            if (pdf_dict_get(m_ctx, object, PDF_NAME(Parent))
                || pdf_dict_get(m_ctx, object, PDF_NAME(Kids)))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Renaming linked fields is not supported");
            pdf_obj *order = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/CO");
            if (pdf_array_find(m_ctx, order, object) >= 0)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "Renaming calculated fields is not supported");
            pdf_obj *fields = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc),
                                           "Root/AcroForm/Fields");
            pdf_obj *existing = pdf_lookup_field(m_ctx, fields, nameUtf8.constData());
            if (existing && pdf_objcmp(m_ctx, existing, object) != 0)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "A field with that name already exists");
            pdf_dict_put_text_string(m_ctx, object, PDF_NAME(T), nameUtf8.constData());
            break;
        }
    }
    fz_always(m_ctx)
        pdf_drop_page(m_ctx, page);
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found) {
        m_error = "That form field could not be found.";
        return false;
    }
    return true;
}

bool PdfEditor::deleteFormField(int pageIndex, int widgetIndex)
{
    m_error.clear();
    if (!m_doc || pageIndex < 0 || widgetIndex < 0) {
        m_error = "Invalid form field.";
        return false;
    }
    pdf_page *page = nullptr;
    int found = 0;
    fz_var(page);
    fz_var(found);
    fz_try(m_ctx)
    {
        if (pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/XFA"))
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing fields in XFA forms is not supported");
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;
            found = 1;
            const auto type = pdf_widget_type(m_ctx, widget);
            pdf_obj *object = pdf_annot_obj(m_ctx, widget);
            if (type == PDF_WIDGET_TYPE_RADIOBUTTON) {
                pdf_obj *parent = editableRadioParent(m_ctx, object);
                if (!parent)
                    fz_throw(m_ctx, FZ_ERROR_GENERIC,
                             "Only radio groups created by PDF@home can be edited");
                if (pdf_annot_flags(m_ctx, widget) & PDF_ANNOT_IS_LOCKED)
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is locked");
                pdf_obj *order = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/CO");
                if (pdf_array_find(m_ctx, order, parent) >= 0)
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "Editing calculated radio groups is not supported");
                pdf_obj *kids = pdf_dict_get(m_ctx, parent, PDF_NAME(Kids));
                for (int i = 0; i < pdf_array_len(m_ctx, kids); ++i) {
                    if (pdf_dict_get_int(m_ctx, pdf_array_get(m_ctx, kids, i), PDF_NAME(F))
                        & PDF_ANNOT_IS_LOCKED)
                        fz_throw(m_ctx, FZ_ERROR_GENERIC, "A button in this group is locked");
                }
                pdf_obj *state = pdf_button_field_on_state(m_ctx, object);
                if (pdf_name_eq(m_ctx, state, pdf_dict_get(m_ctx, parent, PDF_NAME(V))))
                    pdf_dict_put(m_ctx, parent, PDF_NAME(V), PDF_NAME(Off));
                if (pdf_name_eq(m_ctx, state, pdf_dict_get(m_ctx, parent, PDF_NAME(DV))))
                    pdf_dict_del(m_ctx, parent, PDF_NAME(DV));
                pdf_obj *fields = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/Fields");
                const int parentIndex = pdf_array_find(m_ctx, fields, parent);
                const bool last = pdf_array_len(m_ctx, kids) == 1;
                pdf_delete_annot(m_ctx, page, widget);
                if (last && parentIndex >= 0)
                    pdf_array_delete(m_ctx, fields, parentIndex);
                break;
            }
            if (type != PDF_WIDGET_TYPE_TEXT && type != PDF_WIDGET_TYPE_CHECKBOX
                && type != PDF_WIDGET_TYPE_COMBOBOX
                && !(type == PDF_WIDGET_TYPE_LISTBOX
                     && pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, object, "PDFatHomeListBox")))
                && !(type == PDF_WIDGET_TYPE_SIGNATURE && editableSignatureField(m_ctx, object)))
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field type cannot be deleted");
            if (pdf_annot_flags(m_ctx, widget) & PDF_ANNOT_IS_LOCKED)
                fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is locked");
            if (pdf_dict_get(m_ctx, object, PDF_NAME(Parent))
                || pdf_dict_get(m_ctx, object, PDF_NAME(Kids)))
                fz_throw(m_ctx, FZ_ERROR_GENERIC,
                         "Deleting fields linked to other widgets is not supported");
            pdf_obj *order = pdf_dict_getp(m_ctx, pdf_trailer(m_ctx, m_doc),
                                           "Root/AcroForm/CO");
            if (pdf_array_find(m_ctx, order, object) >= 0)
                fz_throw(m_ctx, FZ_ERROR_GENERIC,
                         "Deleting calculated fields is not supported");
            if (type == PDF_WIDGET_TYPE_SIGNATURE) {
                if (pdf_widget_is_readonly(m_ctx, widget))
                    fz_throw(m_ctx, FZ_ERROR_GENERIC, "This field is read-only");
                pdf_annot *stamp = signatureStamp(m_ctx, page, object);
                if (stamp)
                    pdf_delete_annot(m_ctx, page, stamp);
            }
            pdf_delete_annot(m_ctx, page, widget);
            break;
        }
    }
    fz_always(m_ctx)
        pdf_drop_page(m_ctx, page);
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!found) {
        m_error = "That form field could not be found.";
        return false;
    }
    return true;
}

bool PdfEditor::formFieldAt(int pageIndex, const QPointF &point, FormField *field)
{
    m_error.clear();
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (!field) {
        m_error = "No form field result was provided.";
        return false;
    }

    *field = FormField();

    bool hasWidgets = true;
    fz_var(hasWidgets);
    fz_try(m_ctx)
    {
        hasWidgets = pageHasWidgetAnnots(m_ctx, m_doc, pageIndex);
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        return false;
    }
    if (!hasWidgets)
        return true;

    pdf_page *page = nullptr;
    pdf_annot *matchedWidget = nullptr;
    pdf_obj *fieldObject = nullptr;
    char *fieldName = nullptr;
    const char *fieldLabel = nullptr;
    const char *fieldValue = nullptr;
    const char **labels = nullptr;
    const char **values = nullptr;
    fz_rect bounds = { 0, 0, 0, 0 };
    FormFieldType fieldType = FormFieldType::None;
    int widgetFlags = 0;
    int readOnly = 0;
    int optionCount = 0;
    int succeeded = 1;
    fz_var(page);
    fz_var(matchedWidget);
    fz_var(fieldObject);
    fz_var(fieldName);
    fz_var(fieldLabel);
    fz_var(fieldValue);
    fz_var(labels);
    fz_var(values);
    fz_var(bounds);
    fz_var(fieldType);
    fz_var(widgetFlags);
    fz_var(readOnly);
    fz_var(optionCount);
    fz_var(succeeded);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int widgetIndex = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++widgetIndex) {
            const enum pdf_widget_type type = pdf_widget_type(m_ctx, widget);
            fieldType = FormFieldType::None;
            switch (type) {
            case PDF_WIDGET_TYPE_TEXT:       fieldType = FormFieldType::Text; break;
            case PDF_WIDGET_TYPE_CHECKBOX:   fieldType = FormFieldType::CheckBox; break;
            case PDF_WIDGET_TYPE_RADIOBUTTON: fieldType = FormFieldType::RadioButton; break;
            case PDF_WIDGET_TYPE_COMBOBOX:   fieldType = FormFieldType::ComboBox; break;
            case PDF_WIDGET_TYPE_LISTBOX:    fieldType = FormFieldType::ListBox; break;
            case PDF_WIDGET_TYPE_SIGNATURE:  fieldType = FormFieldType::Signature; break;
            default: break;
            }
            if (fieldType == FormFieldType::None)
                continue;

            bounds = pdf_bound_widget(m_ctx, widget);
            if (point.x() < qMin(bounds.x0, bounds.x1)
                || point.x() > qMax(bounds.x0, bounds.x1)
                || point.y() < qMin(bounds.y0, bounds.y1)
                || point.y() > qMax(bounds.y0, bounds.y1))
                continue;

            matchedWidget = widget;
            fieldObject = pdf_annot_obj(m_ctx, widget);
            readFormFieldStyle(m_ctx, m_doc, fieldObject, field);
            const fz_rect editBounds = pdf_annot_rect(m_ctx, widget);
            field->editBounds = QRectF(QPointF(editBounds.x0, editBounds.y0),
                                       QPointF(editBounds.x1, editBounds.y1)).normalized();
            if (fieldType == FormFieldType::Text)
                field->fontSize = formFieldFontSize(m_ctx, m_doc, fieldObject);
            fieldName = pdf_load_field_name(m_ctx, fieldObject);
            fieldLabel = pdf_field_label(m_ctx, fieldObject);
            fieldValue = pdf_field_value(m_ctx, fieldObject);
            widgetFlags = pdf_field_flags(m_ctx, fieldObject);
            readOnly = pdf_widget_is_readonly(m_ctx, widget);
            if (fieldType == FormFieldType::Signature) {
                field->editableSignature = editableSignatureField(m_ctx, fieldObject);
                field->fillableSignature = fillableSignatureField(m_ctx, fieldObject);
                field->visualSignature = pdf_to_bool(
                    m_ctx, pdf_dict_gets(m_ctx, fieldObject, "PDFatHomeVisualSignature"));
            }

            if (fieldType == FormFieldType::ComboBox
                || fieldType == FormFieldType::ListBox) {
                if (fieldType == FormFieldType::ListBox)
                    readListBox(m_ctx, fieldObject, field);
                optionCount = pdf_choice_widget_options(m_ctx, widget, 0, nullptr);
                if (optionCount > 0) {
                    labels = fz_malloc_array(m_ctx, optionCount, const char *);
                    values = fz_malloc_array(m_ctx, optionCount, const char *);
                    pdf_choice_widget_options(m_ctx, widget, 0, labels);
                    pdf_choice_widget_options(m_ctx, widget, 1, values);
                }
            }

            field->widgetIndex = widgetIndex;
            break;
        }
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
        succeeded = 0;
    }

    if (succeeded && matchedWidget) {
        field->type = fieldType;
        field->bounds = QRectF(QPointF(bounds.x0, bounds.y0),
                               QPointF(bounds.x1, bounds.y1)).normalized();
        field->name = fieldName ? QString::fromUtf8(fieldName) : QString();
        field->label = fieldLabel ? QString::fromUtf8(fieldLabel) : QString();
        field->value = fieldValue ? QString::fromUtf8(fieldValue) : QString();
        if (fieldType == FormFieldType::CheckBox
            || fieldType == FormFieldType::RadioButton) {
            pdf_obj *onState = pdf_button_field_on_state(m_ctx, fieldObject);
            const char *onValue = pdf_to_name(m_ctx, onState);
            field->checked = fieldValue && onValue
                             && std::strcmp(fieldValue, onValue) == 0;
        }
        field->readOnly = readOnly != 0;
        field->multiline = (widgetFlags & PDF_TX_FIELD_IS_MULTILINE) != 0;
        field->password = (widgetFlags & PDF_TX_FIELD_IS_PASSWORD) != 0;
        field->editableChoice = fieldType == FormFieldType::ComboBox
                                && (widgetFlags & PDF_CH_FIELD_IS_EDIT) != 0;
        for (int i = 0; i < optionCount; ++i) {
            field->options.append(labels[i] ? QString::fromUtf8(labels[i]) : QString());
            field->optionValues.append(values[i] ? QString::fromUtf8(values[i]) : QString());
        }
    }

    if (values)
        fz_free(m_ctx, values);
    if (labels)
        fz_free(m_ctx, labels);
    if (fieldName)
        fz_free(m_ctx, fieldName);
    if (page)
        pdf_drop_page(m_ctx, page);

    return succeeded != 0;
}

bool PdfEditor::setFormFieldValue(int pageIndex, int widgetIndex, const QString &value,
                                  bool *pageLocal)
{
    m_error.clear();
    if (pageLocal)
        *pageLocal = false;
    if (!m_doc) {
        m_error = "No document is open.";
        return false;
    }
    if (widgetIndex < 0) {
        m_error = "That form field could not be found.";
        return false;
    }

    const QByteArray valueUtf8 = value.toUtf8();
    clearSelectionTextCache();
    pdf_page *page = nullptr;
    pdf_annot *changedWidget = nullptr;
    int found = 0;
    int accepted = 0;
    int localToPage = 0;
    fz_var(page);
    fz_var(changedWidget);
    fz_var(found);
    fz_var(accepted);
    fz_var(localToPage);

    fz_try(m_ctx)
    {
        page = pdf_load_page(m_ctx, m_doc, pageIndex);
        int index = 0;
        for (pdf_annot *widget = pdf_first_widget(m_ctx, page); widget;
             widget = pdf_next_widget(m_ctx, widget), ++index) {
            if (index != widgetIndex)
                continue;

            found = 1;
            changedWidget = widget;
            if (pdf_widget_is_readonly(m_ctx, widget))
                break;

            pdf_obj *calculationOrder = pdf_dict_getp(
                m_ctx, pdf_trailer(m_ctx, m_doc), "Root/AcroForm/CO");
            localToPage = pdf_widget_type(m_ctx, widget) != PDF_WIDGET_TYPE_RADIOBUTTON
                          && pdf_dict_get(m_ctx, pdf_annot_obj(m_ctx, widget),
                                          PDF_NAME(T)) != nullptr
                          && pdf_array_len(m_ctx, calculationOrder) == 0;
            switch (pdf_widget_type(m_ctx, widget)) {
            case PDF_WIDGET_TYPE_TEXT:
                accepted = pdf_set_text_field_value(
                    m_ctx, widget, valueUtf8.constData());
                break;
            case PDF_WIDGET_TYPE_COMBOBOX:
            case PDF_WIDGET_TYPE_LISTBOX:
                accepted = pdf_set_choice_field_value(
                    m_ctx, widget, valueUtf8.constData());
                break;
            case PDF_WIDGET_TYPE_CHECKBOX:
            case PDF_WIDGET_TYPE_RADIOBUTTON:
                accepted = pdf_toggle_widget(m_ctx, widget);
                break;
            default:
                break;
            }
            break;
        }

        if (accepted) {
            pdf_update_page(m_ctx, page);
            if (pdf_widget_type(m_ctx, changedWidget) == PDF_WIDGET_TYPE_RADIOBUTTON
                && editableRadioParent(m_ctx, pdf_annot_obj(m_ctx, changedWidget))) {
                pdf_annot_request_resynthesis(m_ctx, changedWidget);
                pdf_update_annot(m_ctx, changedWidget);
            }
            if (pdf_widget_type(m_ctx, changedWidget) == PDF_WIDGET_TYPE_COMBOBOX
                && pdf_to_bool(m_ctx, pdf_dict_gets(m_ctx, pdf_annot_obj(m_ctx, changedWidget),
                                                    "PDFatHomeDropdown")))
                updateComboAppearance(m_ctx, m_doc, changedWidget);
        }
    }
    fz_catch(m_ctx)
    {
        m_error = QString::fromUtf8(fz_caught_message(m_ctx));
    }

    if (page)
        pdf_drop_page(m_ctx, page);
    if (!m_error.isEmpty())
        return false;
    if (!found) {
        m_error = "That form field could not be found.";
        return false;
    }
    if (!accepted) {
        m_error = "The PDF rejected that value or the field is read-only.";
        return false;
    }
    if (pageLocal)
        *pageLocal = localToPage != 0;
    return true;
}