#pragma once
#include <QPointF>
#include <QString>
#include <QWidget>

class QLineEdit;
class QLabel;
class QListView;
class PdfEditor;
class SearchResultModel;

class SearchPane : public QWidget
{
    Q_OBJECT
public:
    explicit SearchPane(QWidget *parent = nullptr);

    void setDocument(PdfEditor *document, const QString &password);
    SearchResultModel *searchModel() const { return m_model; }
    void focusSearchBox();
    void findNext();
    void findPrevious();

signals:
    void resultSelected(int index, int page, QPointF location);

private:
    void updateStatus();
    void find(int direction);

    QLineEdit *m_input = nullptr;
    QLabel *m_status = nullptr;
    QListView *m_results = nullptr;
    SearchResultModel *m_model = nullptr;
    bool m_hasDocument = false;
};