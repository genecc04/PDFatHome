#include "SearchPane.h"
#include "SearchResultModel.h"

#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMessageBox>
#include <QVBoxLayout>

SearchPane::SearchPane(QWidget *parent)
    : QWidget(parent)
{
    m_model = new SearchResultModel(this);

    m_input = new QLineEdit(this);
    m_input->setPlaceholderText("Search in document...");
    m_input->setClearButtonEnabled(true);

    m_results = new QListView(this);
    m_results->setModel(m_model);
    m_results->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    connect(m_model, &SearchResultModel::searchFailed, this,
            [this](const QString &error) {
                QMessageBox::warning(this, "Search failed", error);
            });

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(m_input);
    layout->addWidget(m_status);
    layout->addWidget(m_results);

    connect(m_input, &QLineEdit::returnPressed, this, &SearchPane::findNext);
    connect(m_input, &QLineEdit::textChanged, this, [this](const QString &text) {
        if (text.trimmed().isEmpty())
            m_model->setSearchString(QString());
        updateStatus();
    });
    connect(m_model, &SearchResultModel::stateChanged, this, &SearchPane::updateStatus);

    connect(m_results->selectionModel(), &QItemSelectionModel::currentChanged, this,
            [this](const QModelIndex &current) {
                if (!current.isValid())
                    return;
                const PdfEditor::SearchResult result =
                    m_model->resultAtIndex(current.row());
                emit resultSelected(current.row(), result.page, result.location);
            });
    updateStatus();
}

void SearchPane::setDocument(PdfEditor *document, const QString &password)
{
    m_hasDocument = document != nullptr;
    m_model->setDocument({ document ? document->filePath() : QString(), password });
}

void SearchPane::focusSearchBox()
{
    m_input->setFocus();
    m_input->selectAll();
}

void SearchPane::updateStatus()
{
    if (!m_hasDocument)
        m_status->setText("Open a document to search.");
    else if (m_input->text().trimmed().isEmpty())
        m_status->setText("Enter text to search.");
    else if (m_input->text().trimmed() != m_model->searchString())
        m_status->setText("Press Enter to search.");
    else if (m_model->state() == SearchResultModel::State::Searching)
        m_status->setText("Searching...");
    else if (m_model->state() == SearchResultModel::State::Failed)
        m_status->setText("Search failed.");
    else if (m_model->state() == SearchResultModel::State::Complete) {
        const int count = m_model->rowCount();
        m_status->setText(count == 0 ? QStringLiteral("No matches.")
                          : count == 1 ? QStringLiteral("1 match.")
                                       : QStringLiteral("%1 matches.").arg(count));
    } else {
        m_status->setText("Press Enter to search.");
    }
}

void SearchPane::find(int direction)
{
    const QString query = m_input->text().trimmed();
    if (query != m_model->searchString()
        || m_model->state() == SearchResultModel::State::Idle
        || m_model->state() == SearchResultModel::State::Failed) {
        m_model->setSearchString(query);
        return;
    }
    if (m_model->state() != SearchResultModel::State::Complete)
        return;

    const int count = m_model->rowCount();
    if (count == 0)
        return;
    const int current = m_results->currentIndex().row();
    const int next = current < 0 ? (direction > 0 ? 0 : count - 1)
                                 : (current + direction + count) % count;
    const QModelIndex index = m_model->index(next);
    if (next == current) {
        const PdfEditor::SearchResult result = m_model->resultAtIndex(next);
        emit resultSelected(next, result.page, result.location);
    }
    m_results->setCurrentIndex(index);
    m_results->scrollTo(index);
}

void SearchPane::findNext()
{
    find(1);
}

void SearchPane::findPrevious()
{
    find(-1);
}
