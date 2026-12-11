#pragma once
#include <QHash>
#include <QList>
#include <QMainWindow>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThreadPool>
#include <atomic>
#include <memory>

#include "EditHistory.h"
#include "PageView.h"
#include "PdfEditor.h"

class QAction;
class QCloseEvent;
class QDockWidget;
class QDragEnterEvent;
class QDropEvent;
class QLabel;
class QLineEdit;
class QListWidget;
class QComboBox;
class QMenu;
class QFrame;
class QSlider;
class QSpinBox;
class QRadioButton;
class QPushButton;
class QTimer;
class QToolButton;
class BookmarkPane;
class ColorMenuButton;
class SearchPane;
class ThumbnailPane;
class ReconstructionController;

class MainWindow : public QMainWindow
{
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

    void openPath(const QString &path);

protected:
    void closeEvent(QCloseEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    struct DocumentLoadResult;
    class EditOperationGuard
    {
    public:
        explicit EditOperationGuard(MainWindow *window);
        ~EditOperationGuard();
        EditOperationGuard(const EditOperationGuard &) = delete;
        EditOperationGuard &operator=(const EditOperationGuard &) = delete;

    private:
        MainWindow *m_window;
    };

    // setup
    void setupViewer();
    void showZoomPopup();
    void setupThumbnailPane();
    void setupSearchPane();
    void setupBookmarkPane();
    void setupReconstruction();
    void requestReconstruction();
    void updateReconstructionSource(const DocumentSource &source);
    void applyReconstruction();
    void discardReconstruction();
    bool applyAndLeaveReconstruction();
    void setupMenus();
    void setupToolbar();
    void setupImageActions();
    void setupToolsToolbar();
    void setupToolsPane();

    // file and viewing
    void openFile();
    void loadDocument(const QString &path, const QString &password = QString(),
                      int page = 0);
    void startDocumentLoad(const QString &path, const QString &password,
                           bool firstAttempt, const QString &workingPath, int page);
    void finishDocumentLoad(const QString &path, const QString &password,
                            bool firstAttempt, const QString &workingPath,
                            const std::shared_ptr<DocumentLoadResult> &result, int page);
    bool save();
    bool saveAs();
    void printDocument();
    void optimizePdf();
    void applyRedactions();
    void signDocument(int page, const QRectF &bounds, int widgetIndex = -1,
                      const QString &fieldName = QString(), bool replaceVisual = false);
    void showDigitalSignatures();
    void addTypedESignature();
    void drawESignature();
    void uploadESignature();
    void refreshESignatureList();
    void useSavedESignature(const QString &filePath);
    void showESignatureMenu(const QPoint &position);
    void saveESignature(const QImage &image, const QString &name);
    void beginESignaturePlacement(const QImage &image);
    void selectSignatureField(int page, const PdfEditor::FormField &field);
    void clearSignatureFieldTarget();
    void signatureFieldContextAction(int page, int widgetIndex, bool digital);
    void goToPage(int page);
    bool showFile(const QString &path, int page, bool reportErrors = true,
                  bool preserveRasterPreviews = false, bool forceReload = false,
                  const QVector<int> &newToOldPages = {});
    void clearPageRenderCaches();
    void addRecentFile(const QString &path);
    void setDocumentPassword();
    void removeDocumentPassword();
    bool isDocumentModified() const;
    bool isPasswordProtected() const;
    PdfEditor::Encryption saveEncryption() const;
    bool prepareHistoryForSave(const QString &target, QStringList *paths,
                               QStringList *created);
    void installSavedHistory(const QStringList &paths, int page, bool reopen);
    void updateRecentMenu();
    QString initialDialogDirectory() const;
    void showAbout();

    // editing
    void rotateSelectedPages(int degrees);
    void deleteSelectedPages();
    void movePage(int from, int to);
    void extractPages();
    void insertPages();
    void highlightText();
    void placeText(int page, const QRectF &box, const PdfEditor::TextBoxContent &content);
    void updateTextAnnotation(int page, int annotationId, const QString &oldText,
                              const PdfEditor::TextBoxContent &content);
    void updateTextAnnotationBounds(int page, int annotationId, const QString &text,
                                    const QRectF &oldBounds, const QRectF &newBounds,
                                    const PdfEditor::TextBoxContent &content);
    void deleteTextAnnotation(int page, int annotationId, const QString &text);
    void updateImageStampBounds(int page, const QString &id, const QRectF &oldBounds,
                                const QRectF &newBounds);
    void deleteImageStamp(int page, const QString &id);
    bool refreshAfterEdit(int page, const QList<int> &reselect = {},
                          const QVector<QSizeF> &pageSizes = {},
                          bool preserveRasterPreviews = false,
                          const QVector<int> &newToOldPages = {});
    bool refreshAfterPageEdit(const QList<int> &changedPages, int page);
    QList<int> targetPages() const;
    void placeStrokes(const QVector<PageView::Stroke> &strokes);
    void eraseInk(int page, const QVector<QPointF> &path, double radius);
    void addImage();
    void placeImage(int page, const QRectF &box, const QImage &image);
    void replaceImageStamp(int page, const QString &oldId, const QRectF &box,
                           const QImage &image);
    void exportPages(const QString &format);
    bool fillFormField(int page, const QPointF &point, PageView::FormField *field);
    void addFormField(int page, const QRectF &bounds);
    void moveFormField(int page, int widgetIndex, const QRectF &bounds);
    void deleteFormField(int page, int widgetIndex);
    void renameFormField(int page, int widgetIndex, const QString &name);
    bool commitFormField(int page, int widgetIndex, const QString &value);
    bool commitListBox(int page, int widgetIndex, const QStringList &values);
    void resetFormFields();
    void deleteSelectedFormFields();
    bool refreshFormFieldOverlays(int firstPage = -1, int lastPage = -1);
    void undo();
    void redo();
    void stepHistory(const QString &path, bool undo);

    // document state
    bool confirmDiscard();
    void updateTitle();
    void updateActions();
    void setBusyCursor(bool busy);
    void beginEditOperation();
    void endEditOperation();
    bool reopenEditor(const QString &path);
    void removeSnapshots(const QStringList &paths);
    void removeDeferredSnapshots();
    bool removeTempFile(const QString &path, bool reportFailure = false);
    bool isTempFile(const QString &path) const;

    
    enum class PasswordChange { None, Set, Remove };
    PasswordChange m_passwordChange = PasswordChange::None;

    PdfEditor *m_document = nullptr;
    PageView *m_view = nullptr;
    QLabel *m_pageCountLabel = nullptr;
    int m_pageTotal = 0;
    QToolButton *m_zoomButton = nullptr;
    QSlider *m_zoomSlider = nullptr;
    QFrame *m_zoomPopup = nullptr;
    QTimer *m_zoomHideTimer = nullptr;
    ThumbnailPane *m_thumbnails = nullptr;
    QDockWidget *m_pagesDock = nullptr;
    SearchPane *m_search = nullptr;
    QDockWidget *m_searchDock = nullptr;
    BookmarkPane *m_bookmarks = nullptr;
    QDockWidget *m_bookmarksDock = nullptr;
    QDockWidget *m_toolsDock = nullptr;
    QMenu *m_recentMenu = nullptr;
    QMenu *m_viewMenu = nullptr;

    QAction *m_saveAction = nullptr;
    QAction *m_saveAsAction = nullptr;
    QAction *m_printAction = nullptr;
    QAction *m_previousPageAction = nullptr;
    QAction *m_nextPageAction = nullptr;
    QAction *m_zoomOutAction = nullptr;
    QAction *m_zoomInAction = nullptr;
    QAction *m_fitWidthAction = nullptr;
    QAction *m_fitPageAction = nullptr;
    QAction *m_optimizeAction = nullptr;
    QAction *m_redactAction = nullptr;
    QAction *m_signAction = nullptr;
    QAction *m_verifySignaturesAction = nullptr;
    QAction *m_applyRedactionsAction = nullptr;
    QAction *m_clearRedactionsAction = nullptr;
    QAction *m_extractAction = nullptr;
    QAction *m_exportPngAction = nullptr;
    QAction *m_exportSvgAction = nullptr;
    QAction *m_insertAction = nullptr;
    QAction *m_undoAction = nullptr;
    QAction *m_redoAction = nullptr;
    QAction *m_highlightAction = nullptr;
    QAction *m_addTextAction = nullptr;
    QAction *m_addFormFieldAction = nullptr;
    QAction *m_resetFormAction = nullptr;
    QRadioButton *m_formSelectChoice = nullptr;
    QRadioButton *m_formTextChoice = nullptr;
    QRadioButton *m_formCheckBoxChoice = nullptr;
    QRadioButton *m_formComboBoxChoice = nullptr;
    QRadioButton *m_formListBoxChoice = nullptr;
    QRadioButton *m_formRadioChoice = nullptr;
    QRadioButton *m_formSignatureChoice = nullptr;
    QComboBox *m_radioGroupChoice = nullptr;
    QLineEdit *m_radioOptionInput = nullptr;
    QAction *m_deleteTextAction = nullptr;
    QAction *m_deleteImageAction = nullptr;
    QAction *m_rotateLeftAction = nullptr;
    QAction *m_rotateRightAction = nullptr;
    QAction *m_deletePageAction = nullptr;
    QAction *m_drawAction = nullptr;
    QAction *m_addImageAction = nullptr;
    QAction *m_esignTypeAction = nullptr;
    QAction *m_esignDrawAction = nullptr;
    QAction *m_esignUploadAction = nullptr;
    QAction *m_esignAction = nullptr;
    QListWidget *m_signatureList = nullptr;
    QLabel *m_signatureEmptyLabel = nullptr;
    QLabel *m_signatureFieldLabel = nullptr;
    QPushButton *m_cancelSignatureFieldButton = nullptr;
    int m_signatureFieldPage = -1;
    int m_signatureFieldIndex = -1;
    QString m_signatureFieldName;
    QString m_signatureFieldHistory;
    QAction *m_cropImageAction = nullptr;
    QAction *m_cancelImageAction = nullptr;
    QString m_newPassword;
    QAction *m_setPasswordAction = nullptr;
    QAction *m_removePasswordAction = nullptr;
    QAction *m_reconstructAction = nullptr;
    QAction *m_applyReconstructionAction = nullptr;
    QAction *m_discardReconstructionAction = nullptr;

    QComboBox *m_fontBox = nullptr;
    QSpinBox *m_fontSizeBox = nullptr;
    ColorMenuButton *m_textColorButton = nullptr;
    QAction *m_boldAction = nullptr;
    QAction *m_italicAction = nullptr;
    QAction *m_underlineAction = nullptr;
    PageView::TextStyle m_textBoxStyle;
    ReconstructionController *m_reconstruction = nullptr;

    std::unique_ptr<PdfEditor> m_editor;
    std::atomic_bool m_closing{false};
    QThreadPool m_documentLoadPool;
    bool m_documentLoadPending = false;
    bool m_documentOperationPending = false;
    bool m_viewOnly = false;
    int m_editOperationDepth = 0;
    quint64 m_editOperationGeneration = 0;
    bool m_busyCursorActive = false;
    EditHistory m_history;
    QTemporaryDir m_tempDir;
    QString m_currentPath;
    QString m_displayName;
    QString m_password;
    QStringList m_deferredSnapshotRemovals;
    int m_editCount = 0;
    QSet<int> m_formFieldPagesLoaded;
    QSet<int> m_formFieldPagesFailed;
    QHash<QString, QVector<QSizeF>> m_pageSizeCache;
};