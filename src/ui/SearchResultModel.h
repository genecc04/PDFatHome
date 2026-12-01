#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QThreadPool>
#include <QVector>

#include <atomic>
#include <memory>

#include "DocumentSource.h"
#include "PdfEditor.h"

class SearchResultModel : public QAbstractListModel
{
    Q_OBJECT
public:
    enum class State { Idle, Searching, Complete, Failed };

    explicit SearchResultModel(QObject *parent = nullptr);
    ~SearchResultModel() override;

    void setDocument(const DocumentSource &source);
    void setSearchString(const QString &text);
    QString searchString() const { return m_searchString; }
    State state() const { return m_state; }
    PdfEditor::SearchResult resultAtIndex(int index) const;
    const QVector<PdfEditor::SearchResult> &resultsOnPage(int page) const;

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;

signals:
    void searchFailed(const QString &error);
    void stateChanged();

private:
    QThreadPool m_searchPool;
    std::shared_ptr<std::atomic_bool> m_searchCancellation;
    quint64 m_searchGeneration = 0;
    DocumentSource m_source;
    QString m_searchString;
    State m_state = State::Idle;
    QVector<PdfEditor::SearchResult> m_results;
    QHash<int, QVector<PdfEditor::SearchResult>> m_resultsByPage;
};
