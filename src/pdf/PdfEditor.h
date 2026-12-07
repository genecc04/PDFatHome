#pragma once
#include <QColor>
#include <QImage>
#include <QString>
#include <QList>
#include <QRectF>
#include <QPointF>
#include <QVector>
#include <QByteArray>
#include <QPolygonF>
#include <QSizeF>
#include <QStringList>
#include <QUrl>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "reconstruction/ListFormat.h"

struct fz_context;
struct pdf_document;

class PdfEditor
{
public:
    enum class FormFieldType { None, Text, CheckBox, RadioButton, ComboBox, ListBox, Signature };
    enum class CheckMark { Check, Cross, Shade };

    struct Link {
        QRectF bounds;
        QUrl url;
        int page = -1;
        QPointF location;
        bool isValid() const { return page >= 0 || !url.isEmpty(); }
    };

    struct SearchResult {
        int page = -1;
        QPointF location;
        QList<QRectF> rectangles;
        QString contextBefore;
        QString contextAfter;
    };

    struct Bookmark {
        QString title;
        int page = -1;
        QPointF location;
        QVector<Bookmark> children;
    };

    struct TextSelection {
        QString text;
        QList<QPolygonF> bounds;
    };

    struct FormField {
        FormFieldType type = FormFieldType::None;
        QRectF bounds;
        QRectF editBounds;
        double fontSize = 12.0;
        QString fontFamily = QStringLiteral("Helvetica");
        QColor color = Qt::black;
        CheckMark checkMark = CheckMark::Check;
        QString name;
        QString label;
        QString value;
        QStringList options;
        QStringList optionValues;
        QStringList selectedValues;
        QString defaultValue;
        bool hasDefaultValue = false;
        bool checked = false;
        bool readOnly = false;
        bool multiline = false;
        bool password = false;
        bool editableChoice = false;
        bool editableListBox = false;
        bool multiSelect = false;
        bool visualSignature = false;
        bool editableSignature = false;
        bool fillableSignature = false;
        int listTopIndex = 0;
        bool editableRadioGroup = false;
        QString radioOption;
        QString radioValue;
        int widgetIndex = -1;
    };

    struct InkStroke {
        QVector<QPointF> points;
        double widthPoints = 1.0;
    };

    struct ImageStamp {
        QString id;
        QRectF bounds;
        QImage image;
    };

    struct RedactionArea {
        int page = -1;
        QRectF bounds;
    };

    struct DigitalSignatureInfo {
        QString signerName;
        bool cryptographicallyValid = false;
        bool documentChangedSinceSigning = false;
        bool selfSignedCertificate = false;
    };

    struct TextBoxRun {
        QString text;
        QString family = QStringLiteral("Helvetica");
        double sizePoints = 12.0;
        QColor color = QColor(0, 0, 0);
        bool bold = false;
        bool italic = false;
        bool underline = false;

        bool sameFormat(const TextBoxRun &other) const
        {
            return family == other.family && qFuzzyCompare(sizePoints, other.sizePoints)
                   && color == other.color && bold == other.bold
                   && italic == other.italic && underline == other.underline;
        }
    };

    struct TextBoxContent {
        QVector<TextBoxRun> runs;
        int alignment = 0;

        QVector<ListFormat::Item> lists;

        static bool onlyNewlines(const QString &text)
        {
            for (const QChar ch : text) {
                if (ch != QLatin1Char('\n'))
                    return false;
            }
            return true;
        }

        int paragraphCount() const
        {
            int count = 1;
            for (const TextBoxRun &run : runs)
                count += int(run.text.count(QLatin1Char('\n')));
            return count;
        }

        QStringList paragraphTexts() const
        {
            QStringList paragraphs = { QString() };
            for (const TextBoxRun &run : runs) {
                const QStringList parts = run.text.split(QLatin1Char('\n'));
                for (int i = 0; i < int(parts.size()); ++i) {
                    if (i > 0)
                        paragraphs.append(QString());
                    paragraphs.last() += parts.at(i);
                }
            }
            return paragraphs;
        }

        QVector<ListFormat::Item> paragraphLists() const
        {
            QVector<ListFormat::Item> items = lists;
            items.resize(paragraphCount());
            return items;
        }

        // The typed text only, without bullets or numbers.
        QString bodyText() const
        {
            QString text;
            for (const TextBoxRun &run : runs)
                text += run.text;
            return text;
        }

        QString plainText() const
        {
            const QStringList paragraphs = paragraphTexts();
            QVector<ListFormat::Item> items = lists;
            items.resize(paragraphs.size());
            const QStringList markers = ListFormat::computeMarkers(items);

            QStringList lines;
            for (int i = 0; i < int(paragraphs.size()); ++i) {
                lines << (markers.at(i).isEmpty()
                              ? paragraphs.at(i)
                              : markers.at(i) + QStringLiteral(" ") + paragraphs.at(i));
            }
            return lines.join(QLatin1Char('\n'));
        }

        TextBoxRun leadingRun() const
        {
            for (const TextBoxRun &run : runs) {
                if (!run.text.trimmed().isEmpty())
                    return run;
            }
            return runs.isEmpty() ? TextBoxRun() : runs.first();
        }

        bool isUniform() const
        {
            const TextBoxRun *reference = nullptr;
            for (const TextBoxRun &run : runs) {
                if (onlyNewlines(run.text))
                    continue;
                if (!reference)
                    reference = &run;
                else if (!reference->sameFormat(run))
                    return false;
            }
            return true;
        }

        void normalize()
        {
            QVector<TextBoxRun> merged;
            for (const TextBoxRun &run : std::as_const(runs)) {
                if (run.text.isEmpty())
                    continue;
                if (!merged.isEmpty() && merged.last().sameFormat(run))
                    merged.last().text += run.text;
                else
                    merged.append(run);
            }
            runs = merged;
        }

        void trim()
        {
            normalize();

            int removedParagraphs = 0;
            while (!runs.isEmpty()) {
                QString &text = runs.first().text;
                int skip = 0;
                while (skip < text.size() && text.at(skip).isSpace()) {
                    if (text.at(skip) == QLatin1Char('\n'))
                        ++removedParagraphs;
                    ++skip;
                }
                text.remove(0, skip);
                if (!text.isEmpty())
                    break;
                runs.remove(0);
            }
            while (!runs.isEmpty()) {
                QString &text = runs.last().text;
                while (!text.isEmpty() && text.at(text.size() - 1).isSpace())
                    text.chop(1);
                if (!text.isEmpty())
                    break;
                runs.removeLast();
            }

            if (removedParagraphs > 0 && !lists.isEmpty())
                lists.remove(0, qMin(removedParagraphs, int(lists.size())));
            if (lists.size() > paragraphCount())
                lists.resize(paragraphCount());
        }

        bool sameAs(const TextBoxContent &other) const
        {
            TextBoxContent a = *this;
            TextBoxContent b = other;
            a.normalize();
            b.normalize();
            if (a.alignment != b.alignment || a.runs.size() != b.runs.size())
                return false;
            if (a.paragraphLists() != b.paragraphLists())
                return false;
            for (int i = 0; i < int(a.runs.size()); ++i) {
                if (a.runs.at(i).text != b.runs.at(i).text
                    || !a.runs.at(i).sameFormat(b.runs.at(i)))
                    return false;
            }
            return true;
        }
    };

    PdfEditor();
    ~PdfEditor();

    PdfEditor(const PdfEditor &) = delete;
    PdfEditor &operator=(const PdfEditor &) = delete;
    bool addTextBox(int pageIndex, const QRectF &box, const TextBoxContent &content);
    bool textAnnotationAt(int pageIndex, const QPointF &point,
                          int *annotationId, QRectF *bounds, TextBoxContent *content);
    bool updateTextAnnotation(int pageIndex, int annotationId,
                              const QString &oldText, const TextBoxContent &content);
    bool setTextAnnotationBounds(int pageIndex, int annotationId, const QString &text,
                                 const QRectF &bounds);
    bool deleteTextAnnotation(int pageIndex, int annotationId, const QString &text);
    bool imageStampAt(int pageIndex, const QPointF &point, ImageStamp *stamp);
    bool setImageStampBounds(int pageIndex, const QString &id, const QRectF &bounds);
    bool deleteImageStamp(int pageIndex, const QString &id);

    bool open(const QString &path, const QString &password = QString());
    QString filePath() const { return m_path; }
    bool hasDigitalSignatures() const { return m_hasDigitalSignatures; }
    QVector<DigitalSignatureInfo> digitalSignatures();
    int pageCount();
    QVector<QSizeF> pageSizes();
    QVector<Link> linksOnPage(int pageIndex);
    QVector<SearchResult> search(const QString &text,
                                 const std::function<bool()> &isCancelled = {});
    QVector<Bookmark> bookmarks();
    TextSelection selectText(int pageIndex, const QPointF &start,
                             const QPointF &end, bool snapToWords = false);
    TextSelection selectWord(int pageIndex, const QPointF &point);
    enum class Encryption { Keep, Remove, Aes256 };

    bool saveAs(const QString &path, bool removeUnused = false,
                Encryption encryption = Encryption::Keep,
                const QString &password = QString());
    static bool createSelfSignedCertificate(const QString &path,
                                            const QString &commonName,
                                            const QString &password,
                                            QString *error);
    bool signAs(const QString &path, int pageIndex, const QRectF &bounds,
                const QString &pfxPath, const QString &pfxPassword,
                int widgetIndex = -1, const QString &fieldName = QString());
    bool optimizeAs(const QString &path, Encryption encryption = Encryption::Keep,
                    const QString &password = QString());
    bool redactAs(const QString &path, const QVector<RedactionArea> &areas,
                  Encryption encryption = Encryption::Keep,
                  const QString &password = QString());
    bool exportPages(const QStringList &outputPaths, const QString &format,
                     int firstPage, int resolution = 150);
    bool keepOnlyPages(int firstIndex, int lastIndex);
    bool rotatePage(int pageIndex, int deltaDegrees);
    bool movePage(int fromIndex, int toIndex);
    bool insertPagesFrom(const QString &sourcePath, int insertAt);
    bool deletePage(int pageIndex);
    bool highlightText(const QString &text, QList<int> *changedPages = nullptr,
                       const std::function<bool(int, int)> &progress = {});
    bool addInkStroke(int pageIndex, const QVector<QPointF> &points,
                    float red, float green, float blue, double width, double opacity);
    bool inkStrokesOnPage(int pageIndex, QVector<InkStroke> *strokes);
    bool eraseInk(int pageIndex, const QVector<QPointF> &path, double radius,
                  int *annotationsRemoved = nullptr);
    bool addImageStamp(int pageIndex, const QRectF &box, const QByteArray &imageData);

    struct TextSpan {
        QString text;
        QString font;
        double sizePoints = 12.0;
        QColor color = QColor(0, 0, 0);
        bool underlined = false;
        QPointF origin;
        double width = 0.0;

        QByteArray fontFile;
        QString fontKey;

        bool syntheticBold = false;
        bool syntheticItalic = false;
    };

    struct TextReplacement {
        QRectF eraseArea;
        QColor fillColor;
        bool removeOriginalText = false;
        QVector<QRectF> originalUnderlineAreas;
        QVector<TextSpan> spans;
    };

    bool replaceTexts(int pageIndex, const QVector<TextReplacement> &items,
                      int *unsupportedCharacters = nullptr);

    bool replaceText(int pageIndex, const QRectF &eraseArea, const QColor &fillColor,
                     bool removeOriginalText, const QVector<TextSpan> &spans,
                     int *unsupportedCharacters = nullptr);
    bool formFieldsOnPage(int pageIndex, QVector<FormField> *fields);
    bool nextFormFieldName(FormFieldType type, QString *name);
    // On failure, documentMayHaveChanged indicates whether rollback is needed.
    bool addFormField(int pageIndex, const QRectF &bounds, FormFieldType type,
                      const QString &name, bool *documentMayHaveChanged = nullptr);
    bool setFormFieldBounds(int pageIndex, int widgetIndex, const QRectF &bounds);
    bool setFormFieldStyle(int pageIndex, int widgetIndex, const QString &fontFamily,
                           const QColor &color, CheckMark mark, bool preserveFont = false,
                           bool preserveColor = false, bool preserveMark = false);
    bool setFormFieldOptions(int pageIndex, int widgetIndex, const QStringList &labels,
                             const QStringList &values, int defaultIndex, bool multiSelect = false);
    bool setListBoxValues(int pageIndex, int widgetIndex, const QStringList &values,
                          bool *pageLocal = nullptr);
    bool resetFormFields(int *resetCount, int *skippedCount);
    bool setSignatureFieldImage(int pageIndex, int widgetIndex, const QByteArray &imageData);
    bool radioGroupNames(QStringList *names);
    bool addRadioButton(int pageIndex, const QRectF &bounds, const QString &group,
                        const QString &option, QString *optionValue,
                        bool *documentMayHaveChanged = nullptr);
    bool setRadioButtonProperties(int pageIndex, int widgetIndex, const QString &group,
                                  const QString &option, const QString &defaultValue);
    bool renameFormField(int pageIndex, int widgetIndex, const QString &name);
    bool deleteFormField(int pageIndex, int widgetIndex);
    bool formFieldAt(int pageIndex, const QPointF &point, FormField *field);
    bool setFormFieldValue(int pageIndex, int widgetIndex, const QString &value,
                           bool *pageLocal = nullptr);
    void close();

    QString lastError() const { return m_error; }

private:
    struct SelectionTextCache;
    bool cacheSelectionTextPage(int pageIndex);
    void clearSelectionTextCache();

    fz_context *m_ctx = nullptr;
    pdf_document *m_doc = nullptr;
    std::vector<std::unique_ptr<SelectionTextCache>> m_selectionTextCache;
    QString m_error;
    QString m_path;
    bool m_hasDigitalSignatures = false;
};