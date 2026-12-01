#include "BookmarkPane.h"
#include "PdfEditor.h"

#include <QDebug>
#include <QPainter>
#include <QStandardItem>
#include <QStandardItemModel>

namespace {
constexpr int kPageRole = Qt::UserRole + 1;
constexpr int kLocationRole = Qt::UserRole + 2;

void appendBookmarks(QStandardItem *parent,
                     const QVector<PdfEditor::Bookmark> &bookmarks)
{
    for (const PdfEditor::Bookmark &bookmark : bookmarks) {
        auto *item = new QStandardItem(bookmark.title);
        item->setData(bookmark.page, kPageRole);
        item->setData(bookmark.location, kLocationRole);
        if (bookmark.page < 0)
            item->setToolTip("This bookmark has no page destination.");
        parent->appendRow(item);
        appendBookmarks(item, bookmark.children);
    }
}
}

BookmarkPane::BookmarkPane(QWidget *parent)
    : QTreeView(parent)
{
    m_model = new QStandardItemModel(this);
    setModel(m_model);
    setHeaderHidden(true);
    setUniformRowHeights(true);

    connect(this, &QTreeView::clicked, this, [this](const QModelIndex &index) {
        const int page = index.data(kPageRole).toInt();
        if (page < 0)
            return;
        const QPointF location = index.data(kLocationRole).toPointF();
        emit bookmarkSelected(page, location);
    });
}

void BookmarkPane::setDocument(PdfEditor *document)
{
    m_model->clear();
    if (!document) {
        m_emptyMessage = "Open a document to view bookmarks.";
        setAccessibleDescription(m_emptyMessage);
        viewport()->update();
        return;
    }
    const QVector<PdfEditor::Bookmark> bookmarks = document->bookmarks();
    if (!document->lastError().isEmpty()) {
        qWarning().noquote() << "Could not load PDF bookmarks:"
                             << document->lastError();
        m_emptyMessage = "Could not load bookmarks.";
    } else {
        m_emptyMessage = bookmarks.isEmpty() ? QStringLiteral("No bookmarks.") : QString();
    }
    appendBookmarks(m_model->invisibleRootItem(), bookmarks);
    setAccessibleDescription(m_emptyMessage);
    viewport()->update();
}

void BookmarkPane::paintEvent(QPaintEvent *event)
{
    QTreeView::paintEvent(event);
    if (m_emptyMessage.isEmpty())
        return;
    QPainter painter(viewport());
    painter.setPen(palette().color(QPalette::Disabled, QPalette::Text));
    painter.drawText(viewport()->rect().adjusted(12, 12, -12, -12),
                     Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, m_emptyMessage);
}