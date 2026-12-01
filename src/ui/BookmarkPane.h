#pragma once
#include <QPointF>
#include <QTreeView>

class QStandardItemModel;
class QPaintEvent;
class PdfEditor;

class BookmarkPane : public QTreeView
{
    Q_OBJECT
public:
    explicit BookmarkPane(QWidget *parent = nullptr);

    void setDocument(PdfEditor *document);

signals:
    void bookmarkSelected(int page, QPointF location);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QStandardItemModel *m_model = nullptr;
    QString m_emptyMessage;
};