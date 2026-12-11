#include "MainWindow.h"
#include "AnnotationFonts.h"
#include "BookmarkPane.h"
#include "ColorMenuButton.h"
#include "PdfEditor.h"
#include "ReconstructionOverlay.h"
#include "SearchPane.h"
#include "reconstruction/ListFormat.h"
#include "ThumbnailPane.h"

#include <QAction>
#include <QActionGroup>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QColor>
#include <QComboBox>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QDesktopServices>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QInputDialog>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QFont>
#include <QFontComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QListWidget>
#include <QRadioButton>
#include <QScrollArea>
#include <QShortcut>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QScreen>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStatusBar>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QUrl>

#include <memory>
#include <utility>

namespace
{
constexpr int kToolbarIconSize = 32;
constexpr int kNumericControlWidth = 88;

enum ToolsPage { kToolsPageNone = 0, kToolsPageText, kToolsPageDraw, kToolsPageRedaction,
                 kToolsPageImage, kToolsPageESign, kToolsPageFormField };

QIcon styleIcon(const QString &letter, bool bold, bool italic, bool underline)
{
    const qreal dpr = qApp->devicePixelRatio();
    QPixmap pixmap(QSize(kToolbarIconSize, kToolbarIconSize) * dpr);
    pixmap.setDevicePixelRatio(dpr);
    pixmap.fill(Qt::transparent);

    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::TextAntialiasing);
    QFont font = painter.font();
    font.setPixelSize(int(kToolbarIconSize * 0.62));
    font.setBold(bold);
    font.setItalic(italic);
    font.setUnderline(underline);
    painter.setFont(font);
    painter.setPen(qApp->palette().color(QPalette::ButtonText));
    painter.drawText(QRect(0, 0, kToolbarIconSize, kToolbarIconSize), Qt::AlignCenter, letter);
    painter.end();
    return QIcon(pixmap);
}

QIcon alignIcon(Qt::AlignmentFlag alignment)
{
    const qreal dpr = qApp->devicePixelRatio();
    QPixmap pixmap(QSize(kToolbarIconSize, kToolbarIconSize) * dpr);
    pixmap.setDevicePixelRatio(dpr);
    pixmap.fill(Qt::transparent);

    QPainter painter(&pixmap);
    painter.setPen(QPen(qApp->palette().color(QPalette::ButtonText), 2.0, Qt::SolidLine,
                        Qt::FlatCap));
    const qreal left = kToolbarIconSize * 0.18;
    const qreal fullWidth = kToolbarIconSize * 0.64;
    for (int line = 0; line < 5; ++line) {
        const qreal y = kToolbarIconSize * (0.2 + line * 0.15);
        qreal share = (line % 2 == 0) ? 1.0 : 0.6;
        if (alignment == Qt::AlignJustify)
            share = (line == 4) ? 0.6 : 1.0;
        const qreal width = fullWidth * share;

        qreal x = left;
        if (alignment == Qt::AlignHCenter)
            x = left + (fullWidth - width) / 2.0;
        else if (alignment == Qt::AlignRight)
            x = left + fullWidth - width;
        painter.drawLine(QPointF(x, y), QPointF(x + width, y));
    }
    painter.end();
    return QIcon(pixmap);
}

QToolBar *makeToolbar(QMainWindow *window, const QString &title,
                      const QString &objectName,
                      Qt::ToolButtonStyle buttonStyle = Qt::ToolButtonIconOnly,
                      bool highlightChecked = false)
{
    QToolBar *toolbar = window->addToolBar(title);
    toolbar->setObjectName(objectName);
    toolbar->setMovable(false);
    toolbar->setIconSize(QSize(kToolbarIconSize, kToolbarIconSize));
    toolbar->setToolButtonStyle(buttonStyle);
    if (highlightChecked) {
        toolbar->setStyleSheet(QStringLiteral(
            "QToolButton:checked { border: 2px solid palette(highlight); border-radius: 4px; }"));
    }
    return toolbar;
}

void setDisabledIconColor(QToolBar *toolbar, const QColor &color)
{
    const qreal devicePixelRatio = qApp->devicePixelRatio();
    for (QAction *action : toolbar->actions()) {
        QIcon icon = action->icon();
        if (icon.isNull())
            continue;

        const QPixmap source = icon.pixmap(toolbar->iconSize(), devicePixelRatio,
                                           QIcon::Normal, QIcon::Off);
        if (source.isNull())
            continue;

        QImage image = source.toImage().convertToFormat(QImage::Format_ARGB32);
        for (int y = 0; y < image.height(); ++y) {
            auto *pixels = reinterpret_cast<QRgb *>(image.scanLine(y));
            for (int x = 0; x < image.width(); ++x) {
                const int alpha = qAlpha(pixels[x]);
                if (alpha > 0)
                    pixels[x] = qRgba(color.red(), color.green(), color.blue(), alpha);
            }
        }

        QPixmap disabled = QPixmap::fromImage(image);
        disabled.setDevicePixelRatio(devicePixelRatio);
        icon.addPixmap(disabled, QIcon::Disabled, QIcon::Off);
        icon.addPixmap(disabled, QIcon::Disabled, QIcon::On);
        action->setIcon(icon);
    }
}
}

void MainWindow::setupViewer()
{
    m_view = new PageView(this);
    m_view->setDocument(m_document);
    m_view->setZoomMode(PageView::ZoomMode::FitToWidth);
    setCentralWidget(m_view);

    m_pageCountLabel = new QLabel(this);
    m_pageCountLabel->setMinimumWidth(m_pageCountLabel->fontMetrics().horizontalAdvance(
                                          QStringLiteral("Page 9999 of 9999")) + 12);
    statusBar()->addPermanentWidget(m_pageCountLabel);
    m_pageCountLabel->setVisible(false);

    m_zoomButton = new QToolButton(this);
    m_zoomButton->setAutoRaise(true);
    m_zoomButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_zoomButton->setToolTip(QStringLiteral("Click to adjust zoom"));
    m_zoomButton->setMinimumWidth(
        m_zoomButton->fontMetrics().horizontalAdvance(QStringLiteral("Zoom: 400%")) + 12);
    statusBar()->addPermanentWidget(m_zoomButton);
    m_zoomButton->setVisible(false);

    m_zoomPopup = new QFrame(this, Qt::Tool | Qt::FramelessWindowHint);
    m_zoomPopup->setObjectName(QStringLiteral("zoomPopup"));
    m_zoomPopup->setAttribute(Qt::WA_ShowWithoutActivating);
    m_zoomPopup->setAttribute(Qt::WA_TranslucentBackground);
    m_zoomPopup->setStyleSheet(QStringLiteral(
        "QFrame#zoomPopup { background-color: #2d323a;"
        " border: 1px solid #737b87; border-radius: 8px; }"
        "QFrame#zoomPopup QSlider::groove:horizontal {"
        " height: 4px; background: #77818e; border-radius: 2px; }"
        "QFrame#zoomPopup QSlider::sub-page:horizontal {"
        " background: #438cf5; border-radius: 2px; }"
        "QFrame#zoomPopup QSlider::add-page:horizontal {"
        " background: #525b67; border-radius: 2px; }"
        "QFrame#zoomPopup QSlider::handle:horizontal {"
        " background: #f3f6fb; border: 2px solid #2878e8; width: 12px;"
        " height: 12px; margin: -5px 0; border-radius: 7px; }"));
    auto *zoomPopupLayout = new QHBoxLayout(m_zoomPopup);
    zoomPopupLayout->setContentsMargins(5, 3, 5, 3);

    m_zoomSlider = new QSlider(Qt::Horizontal, m_zoomPopup);
    m_zoomSlider->setRange(10, 400);
    m_zoomSlider->setSingleStep(1);
    m_zoomSlider->setPageStep(10);
    m_zoomSlider->setFixedWidth(145);
    m_zoomSlider->setTracking(true);
    m_zoomSlider->setToolTip(QStringLiteral("Adjust zoom"));
    zoomPopupLayout->addWidget(m_zoomSlider);
    m_zoomPopup->hide();

    m_zoomHideTimer = new QTimer(this);
    m_zoomHideTimer->setSingleShot(true);
    m_zoomHideTimer->setInterval(3000);
    connect(m_zoomHideTimer, &QTimer::timeout, this, [this]() {
        m_zoomPopup->hide();
    });
    connect(m_zoomButton, &QToolButton::clicked, this, [this]() {
        showZoomPopup();
    });
    connect(m_zoomSlider, &QSlider::valueChanged, this, [this](int value) {
        m_view->setZoomFactor(value / 100.0);
        showZoomPopup();
    });
    connect(m_view, &PageView::zoomInteraction, this, &MainWindow::showZoomPopup);
    connect(m_view, &PageView::zoomChanged, this, [this](double factor) {
        if (factor <= 0.0) {
            m_zoomHideTimer->stop();
            m_zoomPopup->hide();
            m_zoomButton->setVisible(false);
            return;
        }

        m_zoomButton->setText(QStringLiteral("Zoom: %1%").arg(qRound(factor * 100.0)));
        m_zoomButton->setVisible(true);
        const QSignalBlocker blocker(m_zoomSlider);
        const int minimumZoom = qRound(m_view->minimumZoomFactor() * 100.0);
        const int maximumZoom = qRound(m_view->maximumZoomFactor() * 100.0);
        m_zoomSlider->setRange(minimumZoom, maximumZoom);
        m_zoomSlider->setToolTip(
            QStringLiteral("Adjust zoom from %1% to %2%")
                .arg(minimumZoom)
                .arg(maximumZoom));
        m_zoomSlider->setValue(qRound(factor * 100.0));
    });

    connect(m_view, &PageView::textPlaced, this, &MainWindow::placeText);
    connect(m_view, &PageView::textAnnotationEditRequested, m_view,
            &PageView::editTextAnnotationInline);
    connect(m_view, &PageView::textAnnotationEdited,
            this, &MainWindow::updateTextAnnotation);
    connect(m_view, &PageView::textAnnotationDeleteRequested,
            this, &MainWindow::deleteTextAnnotation);
    connect(m_view, &PageView::textAnnotationBoundsChanged,
            this, &MainWindow::updateTextAnnotationBounds);
    connect(m_view, &PageView::textAnnotationSelectionChanged, this, [this](bool selected) {
        if (m_deleteTextAction)
            m_deleteTextAction->setEnabled(
                selected && m_editor != nullptr && !m_documentLoadPending);
    });
    connect(m_view, &PageView::imageStampBoundsChanged,
            this, &MainWindow::updateImageStampBounds);
    connect(m_view, &PageView::imageStampDeleteRequested,
            this, &MainWindow::deleteImageStamp);
    connect(m_view, &PageView::imageStampSelectionChanged, this, [this](bool) {
        updateActions();
    });
    connect(m_view, &PageView::textToolFinished, this, [this]() {
        m_addTextAction->setChecked(false);
    });
    connect(m_view, &PageView::strokesPlaced, this, &MainWindow::placeStrokes);
    connect(m_view, &PageView::eraseRequested, this, &MainWindow::eraseInk);
    connect(m_view, &PageView::pendingStrokesChanged, this, [this]() {
        updateActions();
        updateTitle();
    });
    connect(m_view, &PageView::pendingChangesChanged, this, [this]() {
        updateActions();
        updateTitle();
    });
    connect(m_view, &PageView::redactionAreasChanged, this, [this](int count) {
        updateActions();
        if (count > 0) {
            statusBar()->showMessage(
                QString("%1 redaction area(s) marked. Review them, then select Apply "
                        "Redactions to create a copy.")
                    .arg(count),
                8000);
        }
    });
    connect(m_view, &PageView::redactionToolChanged, this, [this](bool active) {
        QSignalBlocker blocker(m_redactAction);
        m_redactAction->setChecked(active);
    });
    connect(m_view, &PageView::signaturePlacementRequested,
            this, [this](int page, const QRectF &bounds) { signDocument(page, bounds); });
    connect(m_view, &PageView::signatureToolChanged, this, [this](bool active) {
        QSignalBlocker blocker(m_signAction);
        m_signAction->setChecked(active);
    });
    connect(m_view, &PageView::formFieldPlacementRequested,
            this, &MainWindow::addFormField);
    connect(m_view, &PageView::formFieldBoundsChanged,
            this, &MainWindow::moveFormField);
    connect(m_view, &PageView::formFieldDeleteRequested,
            this, &MainWindow::deleteFormField);
    connect(m_view, &PageView::formFieldsDeleteRequested,
            this, &MainWindow::deleteSelectedFormFields);
    connect(m_view, &PageView::formFieldRenameRequested,
            this, &MainWindow::renameFormField);
    connect(m_view, &PageView::signatureFieldESignRequested, this,
            [this](int page, int index) { signatureFieldContextAction(page, index, false); });
    connect(m_view, &PageView::signatureFieldDigitalSignRequested, this,
            [this](int page, int index) { signatureFieldContextAction(page, index, true); });
    connect(m_view, &PageView::formFieldToolChanged, this, [this](bool active) {
        QSignalBlocker blocker(m_addFormFieldAction);
        m_addFormFieldAction->setChecked(active);
    });
    connect(m_view, &PageView::imagePlaced, this, &MainWindow::placeImage);
    connect(m_view, &PageView::imageStampReplaced, this, &MainWindow::replaceImageStamp);
    connect(m_view, &PageView::imagePlacementStateChanged, this,
            [this](bool active, bool positioned) {
        m_cancelImageAction->setEnabled(active && !m_documentLoadPending);
        m_cropImageAction->setEnabled(positioned && !m_documentLoadPending);
        if (!positioned) {
            QSignalBlocker blocker(m_cropImageAction);
            m_cropImageAction->setChecked(false);
        }
    });
    connect(m_view, &PageView::imageCropModeChanged, this, [this](bool active) {
        {
            QSignalBlocker blocker(m_cropImageAction);
            m_cropImageAction->setChecked(active);
        }
        if (active) {
            statusBar()->showMessage(
                "Crop mode: drag a corner inward to crop. Select Crop again to finish cropping.",
                12000);
        } else if (m_cancelImageAction->isEnabled()) {
            statusBar()->showMessage(
                "Image placement: drag to move or resize. Select Crop to crop; Enter places; "
                "Esc cancels.",
                12000);
        } else {
            statusBar()->clearMessage();
        }
    });
    m_view->setFormFieldHandler(
        [this](int page, const QPointF &point, PageView::FormField *field) {
            return fillFormField(page, point, field);
        });
    m_view->setFormFieldValueHandler(
        [this](int page, int widgetIndex, const QString &value) {
            return commitFormField(page, widgetIndex, value);
        });
    m_view->setListBoxValueHandler(
        [this](int page, int widgetIndex, const QStringList &values) {
            return commitListBox(page, widgetIndex, values);
        });
    m_view->setTextAnnotationHandler(
        [this](int page, const QPointF &point, int *annotationId, QRectF *bounds,
               PdfEditor::TextBoxContent *content) {
            return m_editor && !m_viewOnly
                   && m_editor->textAnnotationAt(page, point, annotationId, bounds,
                                                 content);
        });
    m_view->setImageStampHandler(
        [this](int page, const QPointF &point, PdfEditor::ImageStamp *stamp) {
            if (!m_editor || m_viewOnly)
                return false;
            const bool found = m_editor->imageStampAt(page, point, stamp);
            if (!found && !m_editor->lastError().isEmpty())
                QMessageBox::warning(this, "Select added image", m_editor->lastError());
            return found;
        });
    m_view->setInkStrokeHandler(
        [this](int page, QVector<PageView::Stroke> *strokes) {
            if (!m_editor)
                return false;

            QVector<PdfEditor::InkStroke> inkStrokes;
            if (!m_editor->inkStrokesOnPage(page, &inkStrokes)) {
                QMessageBox::warning(this, "Erase failed", m_editor->lastError());
                return false;
            }

            strokes->clear();
            strokes->reserve(inkStrokes.size());
            for (PdfEditor::InkStroke &inkStroke : inkStrokes) {
                PageView::Stroke stroke;
                stroke.page = page;
                stroke.points = std::move(inkStroke.points);
                stroke.style.widthPoints = inkStroke.widthPoints;
                strokes->append(std::move(stroke));
            }
            return true;
        });
    connect(m_view, &PageView::openRequested, this, &MainWindow::openFile);
    connect(m_view, &PageView::linkHovered, this, [this](const QUrl &url) {
        if (url.isEmpty())
            statusBar()->clearMessage();
        else
            statusBar()->showMessage(url.toDisplayString());
    });
    connect(m_view, &PageView::externalLinkRequested, this, [this](const QUrl &url) {
        const QString scheme = url.scheme().toLower();
        if (!url.isValid() || url.host().isEmpty()
            || (scheme != QLatin1String("http") && scheme != QLatin1String("https"))) {
            QMessageBox::warning(
                this, "Link not opened",
                "Only valid HTTP and HTTPS website links can be opened.");
            return;
        }

        QMessageBox confirmation(QMessageBox::Question, "Open website",
                                 "Do you want to go to this site?\n\n"
                                     + url.toDisplayString(QUrl::RemovePassword),
                                 QMessageBox::NoButton, this);
        confirmation.setTextFormat(Qt::PlainText);
        QPushButton *proceed = confirmation.addButton(
            "Proceed", QMessageBox::AcceptRole);
        QPushButton *cancel = confirmation.addButton(
            QMessageBox::Cancel);
        confirmation.setDefaultButton(cancel);
        confirmation.setEscapeButton(cancel);
        confirmation.exec();
        if (confirmation.clickedButton() != proceed)
            return;

        if (!QDesktopServices::openUrl(url)) {
            QMessageBox::warning(
                this, "Could not open website",
                "Windows could not open the link in your default browser.");
        }
    });
}

void MainWindow::showZoomPopup()
{
    if (m_zoomButton->isHidden())
        return;

    if (!m_zoomPopup->isVisible()) {
        m_zoomPopup->adjustSize();
        const QPoint buttonPosition = m_zoomButton->mapToGlobal(QPoint(0, 0));
        QPoint popupPosition(
            buttonPosition.x() + (m_zoomButton->width() - m_zoomPopup->width()) / 2,
            buttonPosition.y() - m_zoomPopup->height() - 6);

        QScreen *screen = QGuiApplication::screenAt(
            m_zoomButton->mapToGlobal(m_zoomButton->rect().center()));
        if (!screen)
            screen = QGuiApplication::primaryScreen();
        if (screen) {
            const QRect available = screen->availableGeometry();
            if (popupPosition.y() < available.top())
                popupPosition.setY(buttonPosition.y() + m_zoomButton->height() + 6);
            popupPosition.setX(qBound(
                available.left(), popupPosition.x(),
                available.right() - m_zoomPopup->width() + 1));
            popupPosition.setY(qBound(
                available.top(), popupPosition.y(),
                available.bottom() - m_zoomPopup->height() + 1));
        }

        m_zoomPopup->move(popupPosition);
        m_zoomPopup->show();
        m_zoomPopup->raise();
    }

    m_zoomHideTimer->start();
}

void MainWindow::setupThumbnailPane()
{
    m_thumbnails = new ThumbnailPane(this);
    m_thumbnails->setDocument(m_document);

    m_pagesDock = new QDockWidget("Pages", this);
    m_pagesDock->setObjectName("pagesDock");
    m_pagesDock->setWidget(m_thumbnails);
    m_pagesDock->setFeatures(QDockWidget::DockWidgetClosable |
                             QDockWidget::DockWidgetMovable);
    addDockWidget(Qt::LeftDockWidgetArea, m_pagesDock);

    connect(m_thumbnails, &ThumbnailPane::pageRequested, this, &MainWindow::goToPage);
    connect(m_view, &PageView::currentPageChanged,
            m_thumbnails, &ThumbnailPane::setCurrentPage);
    connect(m_view, &PageView::visiblePageRangeChanged, this,
            [this](int firstPage, int lastPage) {
                refreshFormFieldOverlays(firstPage, lastPage);
            });

    connect(m_thumbnails, &ThumbnailPane::pageMoveRequested, this,
            &MainWindow::movePage, Qt::QueuedConnection);
}

void MainWindow::setupSearchPane()
{
    m_search = new SearchPane(this);
    m_search->setDocument(m_document, m_password);
    m_view->setSearchModel(m_search->searchModel());

    m_searchDock = new QDockWidget("Search", this);
    m_searchDock->setObjectName("searchDock");
    m_searchDock->setWidget(m_search);
    m_searchDock->setFeatures(QDockWidget::DockWidgetClosable |
                              QDockWidget::DockWidgetMovable);
    addDockWidget(Qt::LeftDockWidgetArea, m_searchDock);
    tabifyDockWidget(m_pagesDock, m_searchDock);
    m_pagesDock->raise();

    connect(m_search, &SearchPane::resultSelected, this,
            [this](int index, int page, QPointF location) {
                m_view->jumpToPage(page, location);
                m_view->setCurrentSearchResultIndex(index);
            });
    auto *findNext = new QShortcut(QKeySequence(Qt::Key_F3), this);
    connect(findNext, &QShortcut::activated, m_search, &SearchPane::findNext);
    auto *findPrevious = new QShortcut(QKeySequence(Qt::SHIFT | Qt::Key_F3), this);
    connect(findPrevious, &QShortcut::activated, m_search, &SearchPane::findPrevious);
}

void MainWindow::setupBookmarkPane()
{
    m_bookmarks = new BookmarkPane(this);
    m_bookmarks->setDocument(m_document);

    m_bookmarksDock = new QDockWidget("Bookmarks", this);
    m_bookmarksDock->setObjectName("bookmarksDock");
    m_bookmarksDock->setWidget(m_bookmarks);
    m_bookmarksDock->setFeatures(QDockWidget::DockWidgetClosable |
                                 QDockWidget::DockWidgetMovable);
    addDockWidget(Qt::LeftDockWidgetArea, m_bookmarksDock);
    tabifyDockWidget(m_pagesDock, m_bookmarksDock);
    m_pagesDock->raise();

    connect(m_bookmarks, &BookmarkPane::bookmarkSelected, this,
            [this](int page, QPointF location) {
                m_view->jumpToPage(page, location);
            });
}

void MainWindow::setupMenus()
{
    QMenu *fileMenu = menuBar()->addMenu("&File");
    QAction *openAction = fileMenu->addAction("&Open...");
    openAction->setShortcut(QKeySequence::Open);
    connect(openAction, &QAction::triggered, this, &MainWindow::openFile);

    m_recentMenu = fileMenu->addMenu("Open &Recent");
    updateRecentMenu();

    fileMenu->addSeparator();

    m_printAction = fileMenu->addAction(QIcon(":/icons/print.png"), "&Print...");
    m_printAction->setShortcut(QKeySequence::Print);
    connect(m_printAction, &QAction::triggered, this, &MainWindow::printDocument);

    m_saveAction = fileMenu->addAction("&Save");
    m_saveAction->setIcon(QIcon(":/icons/save.png"));
    m_saveAction->setShortcut(QKeySequence::Save);
    connect(m_saveAction, &QAction::triggered, this, &MainWindow::save);

    m_saveAsAction = fileMenu->addAction("Save &As...");
    m_saveAsAction->setShortcut(QKeySequence::SaveAs);
    connect(m_saveAsAction, &QAction::triggered, this, &MainWindow::saveAs);

    m_optimizeAction = fileMenu->addAction("Optimize PDF (lossless)...");
    connect(m_optimizeAction, &QAction::triggered, this, &MainWindow::optimizePdf);

    m_extractAction = fileMenu->addAction("&Extract pages...");
    connect(m_extractAction, &QAction::triggered, this, &MainWindow::extractPages);

    QMenu *exportMenu = fileMenu->addMenu("Export pages");
    m_exportPngAction = exportMenu->addAction("Export as &PNG images...");
    connect(m_exportPngAction, &QAction::triggered, this,
            [this]() { exportPages(QStringLiteral("png")); });
    m_exportSvgAction = exportMenu->addAction("Export as &SVG files...");
    connect(m_exportSvgAction, &QAction::triggered, this,
            [this]() { exportPages(QStringLiteral("svg")); });

    m_insertAction = fileMenu->addAction("&Insert pages from PDF...");
    connect(m_insertAction, &QAction::triggered, this, &MainWindow::insertPages);

    fileMenu->addSeparator();

    m_setPasswordAction = fileMenu->addAction("Set &password...");
    connect(m_setPasswordAction, &QAction::triggered, this, &MainWindow::setDocumentPassword);

    m_removePasswordAction = fileMenu->addAction("Re&move password");
    connect(m_removePasswordAction, &QAction::triggered, this, &MainWindow::removeDocumentPassword);

    QMenu *editMenu = menuBar()->addMenu("&Edit");
    m_undoAction = editMenu->addAction("&Undo");
    m_undoAction->setShortcut(QKeySequence::Undo);
    connect(m_undoAction, &QAction::triggered, this, &MainWindow::undo);

    m_redoAction = editMenu->addAction("&Redo");
    m_redoAction->setShortcut(QKeySequence::Redo);
    connect(m_redoAction, &QAction::triggered, this, &MainWindow::redo);

    editMenu->addSeparator();

    m_highlightAction = editMenu->addAction("&Highlight text...");
    m_highlightAction->setShortcut(Qt::CTRL | Qt::Key_H);
    connect(m_highlightAction, &QAction::triggered, this, &MainWindow::highlightText);

    m_addTextAction = editMenu->addAction("Add &text");
    m_addTextAction->setCheckable(true);
    m_addTextAction->setShortcut(Qt::CTRL | Qt::Key_T);
        connect(m_addTextAction, &QAction::toggled, this, [this](bool on) {
        if (on)
            m_view->commitPendingEdits();
        m_view->setTextToolActive(on);
        if (on) {
            statusBar()->showMessage(
                "Drag a box on the page and type. Click elsewhere to place it. "
                "Double-click added text to edit; right-click it to edit or delete.",
                10000);
        }
    });

    m_addFormFieldAction = editMenu->addAction("Add fillable form field");
    m_addFormFieldAction->setCheckable(true);
    connect(m_addFormFieldAction, &QAction::toggled, this, [this](bool on) {
        if (on) {
            m_view->commitPendingEdits();
            m_formSelectChoice->setChecked(true);
        }
        m_view->setFormFieldToolActive(on);
        if (on)
            statusBar()->showMessage(
                "Choose a field type in Tools, then click or drag on the page. "
                "Use Select to move, resize or delete fields.",
                10000);
    });

    m_resetFormAction = editMenu->addAction("Reset form...");
    connect(m_resetFormAction, &QAction::triggered, this, &MainWindow::resetFormFields);

    m_drawAction = editMenu->addAction("&Draw");
    m_drawAction->setCheckable(true);
    m_drawAction->setShortcut(Qt::CTRL | Qt::Key_D);
    connect(m_drawAction, &QAction::toggled, this, [this](bool on) {
        if (on)
            m_view->commitPendingEdits();
        m_view->setDrawToolActive(on);
        if (on) {
            statusBar()->showMessage(
                "Draw strokes or erase existing Ink strokes on contact. The eraser does not affect "
                "highlights or images. Ctrl+Z removes your last pending stroke. "
                "Turn Draw off to add everything to the document.", 10000);
        }
    });

    editMenu->addSeparator();
    m_redactAction = editMenu->addAction("&Mark redaction");
    m_redactAction->setCheckable(true);
    m_redactAction->setShortcut(Qt::CTRL | Qt::SHIFT | Qt::Key_R);
    connect(m_redactAction, &QAction::toggled, this, [this](bool on) {
        if (on)
            m_view->commitPendingEdits();
        m_view->setRedactionToolActive(on);
        if (on) {
            statusBar()->showMessage(
                "Drag rectangles over content to redact. Review the marked areas, then select "
                "Apply Redactions to create a copy. The original PDF is not changed.",
                12000);
        } else if (m_view->hasRedactionAreas()) {
            statusBar()->showMessage(
                QString("%1 redaction area(s) marked. Apply them to create a redacted copy, "
                        "or clear the marks.")
                    .arg(m_view->redactionAreas().size()),
                10000);
        }
    });

    m_applyRedactionsAction = editMenu->addAction("Apply &redaction...");
    connect(m_applyRedactionsAction, &QAction::triggered,
            this, &MainWindow::applyRedactions);

    m_clearRedactionsAction = editMenu->addAction("Clear redaction areas");
    connect(m_clearRedactionsAction, &QAction::triggered,
            m_view, &PageView::clearRedactionAreas);

    editMenu->addSeparator();
    m_signAction = editMenu->addAction("Certificate-based digital &signature...");
    m_signAction->setCheckable(true);
    connect(m_signAction, &QAction::toggled, this, [this](bool on) {
        if (on)
            m_view->commitPendingEdits();
        m_view->setSignatureToolActive(on);
        if (on) {
            statusBar()->showMessage(
                "Drag a rectangle where the visible digital signature should appear.",
                10000);
        }
    });

    m_esignAction = editMenu->addAction("E-sign");
    m_esignAction->setCheckable(true);
    connect(m_esignAction, &QAction::toggled, this, [this](bool on) {
        if (on)
            m_view->commitPendingEdits();
    });

    auto *toolGroup = new QActionGroup(this);
    toolGroup->setExclusionPolicy(QActionGroup::ExclusionPolicy::ExclusiveOptional);
    toolGroup->addAction(m_addTextAction);
    toolGroup->addAction(m_addFormFieldAction);
    toolGroup->addAction(m_drawAction);
    toolGroup->addAction(m_redactAction);
    toolGroup->addAction(m_signAction);
    toolGroup->addAction(m_esignAction);
    toolGroup->addAction(m_reconstructAction);
    editMenu->addSeparator();
    editMenu->addAction(m_reconstructAction);
    editMenu->addAction(m_applyReconstructionAction);
    editMenu->addAction(m_discardReconstructionAction);

    m_addImageAction = editMenu->addAction("Add &image...");
    m_addImageAction->setShortcut(Qt::CTRL | Qt::Key_I);
    connect(m_addImageAction, &QAction::triggered, this, &MainWindow::addImage);

    m_viewMenu = menuBar()->addMenu("&View");
    QMenu *viewMenu = m_viewMenu;
    QAction *togglePages = m_pagesDock->toggleViewAction();
    togglePages->setShortcut(Qt::Key_F4);
    viewMenu->addAction(togglePages);
    QAction *toggleBookmarks = m_bookmarksDock->toggleViewAction();
    toggleBookmarks->setShortcut(Qt::CTRL | Qt::Key_B);
    viewMenu->addAction(toggleBookmarks);

    QAction *findAction = viewMenu->addAction("&Find...");
    findAction->setShortcut(QKeySequence::Find);
    connect(findAction, &QAction::triggered, this, [this]() {
        m_searchDock->show();
        m_searchDock->raise();
        m_search->focusSearchBox();
    });

    m_verifySignaturesAction =
        viewMenu->addAction("Verify digital &signatures...");
    connect(m_verifySignaturesAction, &QAction::triggered,
            this, &MainWindow::showDigitalSignatures);

    QMenu *helpMenu = menuBar()->addMenu("&Help");
    connect(helpMenu->addAction("&About"), &QAction::triggered, this, &MainWindow::showAbout);
    connect(helpMenu->addAction("About &Qt"), &QAction::triggered, qApp, &QApplication::aboutQt);
}

void MainWindow::setupToolbar()
{
    QToolBar *toolbar = makeToolbar(this, "Navigation", "navigationToolbar");

    toolbar->addAction(m_saveAction);
    m_saveAction->setToolTip("Save");
    toolbar->addAction(m_printAction);
    m_printAction->setToolTip("Print");
    toolbar->addSeparator();

    // Page navigation
    m_previousPageAction = toolbar->addAction("< Prev");
    m_nextPageAction = toolbar->addAction("Next >");
    m_previousPageAction->setIcon(QIcon(":/icons/previous.png"));
    m_previousPageAction->setToolTip("Previous page");
    m_nextPageAction->setIcon(QIcon(":/icons/next.png"));
    m_nextPageAction->setToolTip("Next page");

    toolbar->addSeparator();

    // Zoom
    m_zoomOutAction = toolbar->addAction("Zoom -");
    m_zoomInAction = toolbar->addAction("Zoom +");
    m_fitWidthAction = toolbar->addAction("Fit width");
    m_fitPageAction = toolbar->addAction("Fit page");
    m_zoomOutAction->setIcon(QIcon(":/icons/zoomout.png"));
    m_zoomInAction->setIcon(QIcon(":/icons/zoomin.png"));
    m_fitWidthAction->setIcon(QIcon(":/icons/fitwidth.png"));
    m_fitPageAction->setIcon(QIcon(":/icons/fitpage.png"));

    toolbar->addSeparator();

    // Editing
    m_rotateLeftAction = toolbar->addAction("Rotate left");
    m_rotateLeftAction->setIcon(QIcon(":/icons/rotateleft.png"));
    m_rotateLeftAction->setShortcut(Qt::CTRL | Qt::Key_L);
    m_rotateRightAction = toolbar->addAction("Rotate right");
    m_rotateRightAction->setIcon(QIcon(":/icons/rotateright.png"));
    m_rotateRightAction->setShortcut(Qt::CTRL | Qt::Key_R);
    connect(m_rotateLeftAction, &QAction::triggered, this, [this]() { rotateSelectedPages(-90); });
    connect(m_rotateRightAction, &QAction::triggered, this, [this]() { rotateSelectedPages(90); });

    m_deletePageAction = toolbar->addAction("Delete pages");
    m_deletePageAction->setIcon(QIcon(":/icons/deletepage.png"));
    connect(m_deletePageAction, &QAction::triggered, this, &MainWindow::deleteSelectedPages);

    // Wiring
    connect(m_previousPageAction, &QAction::triggered, this, [this]() {
        goToPage(m_view->currentPage() - 1);
    });
    connect(m_nextPageAction, &QAction::triggered, this, [this]() {
        goToPage(m_view->currentPage() + 1);
    });
    connect(m_view, &PageView::currentPageChanged, this, [this](int page) {
        m_pageCountLabel->setText(
            QStringLiteral("Page %1 of %2").arg(page + 1).arg(m_pageTotal));
        updateActions();
    });
    connect(m_zoomInAction, &QAction::triggered, this, [this]() {
        m_view->setZoomFactor(m_view->zoomFactor() * 1.25);
        showZoomPopup();
    });
    connect(m_zoomOutAction, &QAction::triggered, this, [this]() {
        m_view->setZoomFactor(m_view->zoomFactor() / 1.25);
        showZoomPopup();
    });
    connect(m_fitWidthAction, &QAction::triggered, this, [this]() {
        m_view->setZoomMode(PageView::ZoomMode::FitToWidth);
        showZoomPopup();
    });
    connect(m_fitPageAction, &QAction::triggered, this, [this]() {
        m_view->setZoomMode(PageView::ZoomMode::FitInView);
        showZoomPopup();
    });

    setDisabledIconColor(toolbar, QColor("#494949"));
}

void MainWindow::setupImageActions()
{
    m_addImageAction->setIcon(QIcon(":/icons/addimage.png"));
    m_addImageAction->setIconText("Add image");

    m_cropImageAction = new QAction(QIcon(":/icons/crop.png"), "Crop image", this);
    m_cropImageAction->setCheckable(true);
    m_cropImageAction->setEnabled(false);
    m_cropImageAction->setToolTip(
        "Crop the image being placed, or an image you added earlier: drag a corner inward");
    connect(m_cropImageAction, &QAction::toggled, this, [this](bool on) {
        if (on && m_view->hasSelectedImageStamp() && !m_view->hasActiveImagePlacement())
            m_view->beginImageStampCrop();
        else
            m_view->setImageCropMode(on);
    });

    m_deleteImageAction = new QAction(QIcon(":/icons/deleteimage.png"),
                                      "Delete selected image", this);
    m_deleteImageAction->setEnabled(false);
    m_deleteImageAction->setToolTip("Delete selected added image");
    connect(m_deleteImageAction, &QAction::triggered,
            m_view, &PageView::deleteSelectedImageStamp);

    m_cancelImageAction = new QAction(QIcon(":/icons/cancelimage.png"),
                                      "Cancel placement", this);
    m_cancelImageAction->setEnabled(false);
    m_cancelImageAction->setToolTip("Stop placing the image (Esc)");
    m_cancelImageAction->setShortcut(QKeySequence(Qt::Key_Escape));
    m_cancelImageAction->setShortcutContext(Qt::WindowShortcut);
    addAction(m_cancelImageAction);
    connect(m_cancelImageAction, &QAction::triggered,
            m_view, &PageView::cancelImagePlacement);
}

void MainWindow::setupToolsToolbar()
{
    QToolBar *toolbar = makeToolbar(this, "Tools", "toolsToolbar",
                                    Qt::ToolButtonTextBesideIcon, true);

    // Text
    toolbar->addAction(m_addTextAction);
    m_addTextAction->setIcon(QIcon(":/icons/addtext.png"));
    m_addTextAction->setToolTip("Add text to the PDF (active when checked)");

    toolbar->addAction(m_addFormFieldAction);
    m_addFormFieldAction->setIcon(QIcon(":/icons/fillableforms.png"));
    m_addFormFieldAction->setIconText("Form field");
    m_addFormFieldAction->setToolTip("Add an interactive form field");

    m_deleteTextAction = new QAction(QIcon(":/icons/deletetext.png"),
                                     "Delete selected text box", this);
    m_deleteTextAction->setEnabled(false);
    m_deleteTextAction->setToolTip("Delete selected text box");
    connect(m_deleteTextAction, &QAction::triggered,
            m_view, &PageView::deleteSelectedTextAnnotation);

    toolbar->addSeparator();

    // Drawing
    toolbar->addAction(m_drawAction);
    m_drawAction->setIcon(QIcon(":/icons/draw.png"));
    m_drawAction->setToolTip("Draw on the PDF (active when checked)");

    toolbar->addSeparator();

    toolbar->addAction(m_addImageAction);

    toolbar->addSeparator();

    m_reconstructAction->setIcon(QIcon(":/icons/reconstruct.png"));
    m_reconstructAction->setIconText("Reconstruct");
    toolbar->addAction(m_reconstructAction);

    toolbar->addSeparator();

    toolbar->addAction(m_redactAction);
    m_redactAction->setIcon(QIcon(":/icons/markredaction.png"));
    m_redactAction->setText("&Mark redaction");
    m_redactAction->setToolTip(
        "Mark rectangular areas for removal from a separate redacted PDF copy");

    toolbar->addSeparator();

    toolbar->addAction(m_esignAction);
    m_esignAction->setIcon(QIcon(":/icons/esign.png"));
    m_esignAction->setToolTip(
        "Add a visible electronic signature mark. This is not a certificate-based "
        "digital signature.");

    m_signAction->setToolTip(
        "Sign a separate PDF copy using a certificate and private key.");

    setDisabledIconColor(toolbar, QColor("#494949"));
}

void MainWindow::setupToolsPane()
{
    ReconstructionOverlay *overlay = m_view->reconstruction();

    const auto leftAligned = [](QWidget *widget) {
        auto *row = new QHBoxLayout;
        row->setContentsMargins(0, 0, 0, 0);
        row->addWidget(widget);
        row->addStretch();
        return row;
    };

    const auto actionButton = [](QAction *action, const QString &text) {
        auto *button = new QPushButton(text);
        button->setToolTip(action->toolTip());
        button->setFocusPolicy(Qt::NoFocus);
        button->setEnabled(action->isEnabled());
        QObject::connect(button, &QPushButton::clicked, action, &QAction::trigger);
        QObject::connect(action, &QAction::changed, button, [button, action]() {
            button->setEnabled(action->isEnabled());
        });
        return button;
    };

    auto *stack = new QStackedWidget;
    stack->setMinimumWidth(230);

    // no tool active
    auto *nonePage = new QWidget;
    auto *noneLayout = new QVBoxLayout(nonePage);
    auto *noneLabel = new QLabel("Select a tool on the toolbar to see its options here.");
    noneLabel->setWordWrap(true);
    noneLabel->setAlignment(Qt::AlignCenter);
    noneLabel->setEnabled(false);
    noneLayout->addWidget(noneLabel);
    stack->addWidget(nonePage);

    // page 1: text
    auto *textPage = new QWidget;
    auto *textPageLayout = new QVBoxLayout(textPage);

    auto *textGroup = new QGroupBox("Text");
    textGroup->setProperty("textEditorStyleControl", true);
    auto *textForm = new QFormLayout(textGroup);

    m_fontBox = new QComboBox;
    m_fontBox->addItems(AnnotationFonts::families());
    m_fontBox->setCurrentText(AnnotationFonts::families().first());
    m_fontBox->setFocusPolicy(Qt::NoFocus);
    m_fontBox->setProperty("textEditorStyleControl", true);
    m_fontBox->setToolTip("Font");

    auto *reconFontBox = new QFontComboBox;
    reconFontBox->setEditable(false);
    reconFontBox->setFontFilters(QFontComboBox::ScalableFonts);
    reconFontBox->setMaxVisibleItems(10);
    reconFontBox->setFocusPolicy(Qt::NoFocus);
    reconFontBox->setProperty("textEditorStyleControl", true);
    reconFontBox->setToolTip("Font of the selected text");

    const QString dropDownStyle = QStringLiteral("QComboBox { combobox-popup: 0; }");
    m_fontBox->setStyleSheet(dropDownStyle);
    reconFontBox->setStyleSheet(dropDownStyle);

    auto *fontRow = new QVBoxLayout;
    fontRow->setContentsMargins(0, 0, 0, 0);
    fontRow->addWidget(m_fontBox);
    fontRow->addWidget(reconFontBox);
    reconFontBox->setVisible(false);
    textForm->addRow("Font:", fontRow);

    m_fontSizeBox = new QSpinBox;
    m_fontSizeBox->setRange(6, 200);
    m_fontSizeBox->setValue(12);
    m_fontSizeBox->setSuffix(" pt");
    m_fontSizeBox->setMinimumWidth(kNumericControlWidth);
    m_fontSizeBox->setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
    m_fontSizeBox->setKeyboardTracking(false);
    m_fontSizeBox->setProperty("textEditorStyleControl", true);
    m_fontSizeBox->setToolTip("Font size");
    textForm->addRow("Size:", leftAligned(m_fontSizeBox));

    m_textColorButton = new ColorMenuButton(QColor(0, 0, 0));
    m_textColorButton->setProperty("textEditorStyleControl", true);
    textForm->addRow("Color:", leftAligned(m_textColorButton));

    m_boldAction = new QAction(styleIcon("B", true, false, false), "Bold", this);
    m_italicAction = new QAction(styleIcon("I", false, true, false), "Italic", this);
    m_underlineAction = new QAction(styleIcon("U", false, false, true), "Underline", this);
    m_boldAction->setToolTip("Bold (Ctrl+B while editing text)");
    m_italicAction->setToolTip("Italic (Ctrl+I while editing text)");
    m_underlineAction->setToolTip("Underline (Ctrl+U while editing text)");

    auto *styleRow = new QHBoxLayout;
    styleRow->setContentsMargins(0, 0, 0, 0);
    for (QAction *action : { m_boldAction, m_italicAction, m_underlineAction }) {
        action->setCheckable(true);
        auto *button = new QToolButton;
        button->setDefaultAction(action);
        button->setToolButtonStyle(Qt::ToolButtonIconOnly);
        button->setIconSize(QSize(26, 26));
        button->setProperty("textEditorStyleControl", true);
        button->setStyleSheet(QStringLiteral(
            "QToolButton:checked { border: 2px solid palette(highlight); border-radius: 4px; }"));
        styleRow->addWidget(button);
    }
    styleRow->addStretch();
    textForm->addRow("Style:", styleRow);

    auto *alignGroup = new QActionGroup(this);
    alignGroup->setExclusive(true);
    auto *alignRow = new QHBoxLayout;
    alignRow->setContentsMargins(0, 0, 0, 0);
    struct AlignChoice { Qt::AlignmentFlag flag; const char *tip; };
    const AlignChoice alignChoices[] = {
        { Qt::AlignLeft,    "Align left" },
        { Qt::AlignHCenter, "Align center" },
        { Qt::AlignRight,   "Align right" },
        { Qt::AlignJustify, "Justify: lines that wrap are spread to the full width of the box. "
                            "In text that was on the page, line breaks that only wrapped are "
                            "re-flowed to the box width." },
    };
    for (const AlignChoice &choice : alignChoices) {
        auto *action = new QAction(alignIcon(choice.flag), QString::fromLatin1(choice.tip), this);
        action->setCheckable(true);
        action->setData(int(choice.flag));
        action->setToolTip(QString::fromLatin1(choice.tip));
        alignGroup->addAction(action);

        auto *button = new QToolButton;
        button->setDefaultAction(action);
        button->setToolButtonStyle(Qt::ToolButtonIconOnly);
        button->setIconSize(QSize(26, 26));
        button->setProperty("textEditorStyleControl", true);
        button->setStyleSheet(QStringLiteral(
            "QToolButton:checked { border: 2px solid palette(highlight); border-radius: 4px; }"));
        alignRow->addWidget(button);
    }
    alignRow->addStretch();
    alignGroup->actions().first()->setChecked(true);
    textForm->addRow("Align:", alignRow);

    auto *listBox = new QComboBox;
    listBox->addItem(QStringLiteral("None"), int(ListFormat::NoList));
    const QVector<int> listStyles = ListFormat::allStyles();
    for (int style : listStyles)
        listBox->addItem(ListFormat::styleLabel(style), style);
    listBox->setMaxVisibleItems(16);
    listBox->setFocusPolicy(Qt::NoFocus);
    listBox->setProperty("textEditorStyleControl", true);
    listBox->setStyleSheet(dropDownStyle);
    listBox->setToolTip(QStringLiteral(
        "Bulleted or numbered list. Enter adds an item, Enter on an empty item ends the "
        "list, Tab and Shift+Tab change the level."));
    textForm->addRow("Bullet/List:", listBox);

    const auto defaultList = std::make_shared<int>(int(ListFormat::NoList));
    const auto showListState = [listBox](int style, int) {
        const QSignalBlocker blocker(listBox);
        const int index = listBox->findData(style);
        listBox->setCurrentIndex(index >= 0 ? index : 0);
    };
    const auto applyListStyle = [this, overlay, defaultList](int style) {
        if (overlay->isEditing()) {
            overlay->setListStyle(style);
        } else if (m_view->isTextEditorOpen()) {
            m_view->setEditorListStyle(style);
        } else {
            *defaultList = style;
            m_view->setDefaultListStyle(style);
            overlay->setNewTextListStyle(style);
        }
    };

    connect(listBox, QOverload<int>::of(&QComboBox::activated), this,
            [listBox, applyListStyle](int index) {
                applyListStyle(listBox->itemData(index).toInt());
            });
    connect(m_view, &PageView::textEditorListChanged, this, showListState);
    connect(overlay, &ReconstructionOverlay::listChanged, this, showListState);
    connect(m_view, &PageView::textEditorClosed, this,
            [showListState, defaultList]() { showListState(*defaultList, 0); });
    connect(overlay, &ReconstructionOverlay::editingChanged, this,
            [showListState, defaultList](bool editing) {
                if (!editing)
                    showListState(*defaultList, 0);
            });

    const auto showAlignment = [alignGroup](Qt::AlignmentFlag alignment) {
        const QList<QAction *> actions = alignGroup->actions();
        for (QAction *action : actions) {
            if (action->data().toInt() == int(alignment)) {
                action->setChecked(true);
                return;
            }
        }
    };
    const auto checkedAlignment = [alignGroup]() {
        const QAction *action = alignGroup->checkedAction();
        return action ? Qt::AlignmentFlag(action->data().toInt()) : Qt::AlignLeft;
    };

    textPageLayout->addWidget(textGroup);

    auto *textBoxSection = new QGroupBox("Added text box");
    auto *textBoxLayout = new QVBoxLayout(textBoxSection);
    auto *textBoxHint = new QLabel(
        "Click a text box you added to select it.");
    textBoxHint->setWordWrap(true);
    textBoxLayout->addWidget(textBoxHint);
    textBoxLayout->addWidget(actionButton(m_deleteTextAction, "Delete selected text box"));
    textPageLayout->addWidget(textBoxSection);

    auto *reconstructSection = new QGroupBox("Reconstruct");
    auto *reconstructLayout = new QVBoxLayout(reconstructSection);
    auto *reconstructHint = new QLabel(
        "Click a text region on the page to edit it.");
    reconstructHint->setWordWrap(true);
    reconstructLayout->addWidget(reconstructHint);

    auto *addNewTextAction = new QAction(QIcon(":/icons/addtext.png"), "Add new text", this);
    addNewTextAction->setCheckable(true);
    addNewTextAction->setToolTip(
        "Drag a box on the page, then type. Once applied, the text is part of the page, "
        "like the rest of the PDF.");
    connect(addNewTextAction, &QAction::toggled, this,
            [overlay](bool on) { overlay->setAddTextMode(on); });
    connect(overlay, &ReconstructionOverlay::addTextModeChanged, this,
            [addNewTextAction](bool on) {
        const QSignalBlocker blocker(addNewTextAction);
        addNewTextAction->setChecked(on);
    });
    auto *addNewTextButton = new QToolButton;
    addNewTextButton->setDefaultAction(addNewTextAction);
    addNewTextButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    addNewTextButton->setIconSize(QSize(24, 24));
    addNewTextButton->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    addNewTextButton->setStyleSheet(QStringLiteral(
        "QToolButton:checked { border: 2px solid palette(highlight); border-radius: 4px; }"));
    reconstructLayout->addWidget(addNewTextButton);

    auto *deleteTextBoxAction = new QAction(QIcon(":/icons/deletetext.png"),
                                            "Delete text box", this);
    deleteTextBoxAction->setEnabled(false);
    deleteTextBoxAction->setToolTip(
        "Delete the text box that is open. A box you added is removed; text that was already "
        "on the page is removed when you apply (Undo takes it back). Also the red tab on the "
        "box, or Alt+Delete while typing.");
    connect(deleteTextBoxAction, &QAction::triggered, this,
            [overlay]() { overlay->deleteEdit(); });
    connect(overlay, &ReconstructionOverlay::editingChanged, this,
            [deleteTextBoxAction](bool editing) { deleteTextBoxAction->setEnabled(editing); });
    reconstructLayout->addWidget(actionButton(deleteTextBoxAction, "Delete text box"));

    auto *pendingLabel = new QLabel("No edits waiting.");
    reconstructLayout->addWidget(pendingLabel);
    reconstructLayout->addWidget(
        actionButton(m_applyReconstructionAction, "Apply reconstruction"));
    reconstructLayout->addWidget(
        actionButton(m_discardReconstructionAction, "Discard edits"));
    textPageLayout->addWidget(reconstructSection);

    textPageLayout->addStretch();
    stack->addWidget(textPage);

    // page 2: drawing
    auto *drawPage = new QWidget;
    auto *drawPageLayout = new QVBoxLayout(drawPage);
    auto *drawGroup = new QGroupBox("Drawing");
    auto *drawForm = new QFormLayout(drawGroup);

    auto *mode = new QComboBox;
    mode->addItem("Pen");
    mode->addItem("Highlighter");
    mode->addItem("White-out");
    mode->addItem("Eraser");
    mode->setFocusPolicy(Qt::NoFocus);
    mode->setStyleSheet(dropDownStyle);
    drawForm->addRow("Tool:", mode);

    auto *size = new QSpinBox;
    size->setRange(1, 60);
    size->setValue(2);
    size->setSuffix(" pt");
    size->setMinimumWidth(kNumericControlWidth);
    size->setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
    size->setKeyboardTracking(false);
    drawForm->addRow("Size:", leftAligned(size));

    auto *opacity = new QSpinBox;
    opacity->setRange(5, 100);
    opacity->setValue(100);
    opacity->setSuffix(" %");
    opacity->setMinimumWidth(kNumericControlWidth);
    opacity->setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
    opacity->setKeyboardTracking(false);
    drawForm->addRow("Opacity:", leftAligned(opacity));

    auto *colorButton = new ColorMenuButton(QColor(0, 0, 0));
    drawForm->addRow("Color:", leftAligned(colorButton));

    drawPageLayout->addWidget(drawGroup);
    drawPageLayout->addStretch();
    stack->addWidget(drawPage);

    // page 3: redaction
    auto *redactionPage = new QWidget;
    auto *redactionPageLayout = new QVBoxLayout(redactionPage);
    auto *redactionGroup = new QGroupBox("Redaction");
    auto *redactionLayout = new QVBoxLayout(redactionGroup);

    auto *redactionHint = new QLabel(
        "Drag over content to mark it for removal. Applying saves a separate redacted "
        "copy; the original is not changed.");
    redactionHint->setWordWrap(true);
    redactionLayout->addWidget(redactionHint);

    auto *redactionList = new QListWidget;
    redactionList->setSelectionMode(QAbstractItemView::SingleSelection);
    redactionList->setToolTip("The marked areas. Select one to jump to it.");
    redactionLayout->addWidget(redactionList, 1);

    auto *deleteAreaButton = new QPushButton("Delete selected");
    auto *clearAreasButton = new QPushButton("Clear all");
    deleteAreaButton->setEnabled(false);
    clearAreasButton->setEnabled(false);
    auto *areaButtons = new QHBoxLayout;
    areaButtons->addWidget(deleteAreaButton);
    areaButtons->addWidget(clearAreasButton);
    redactionLayout->addLayout(areaButtons);

    m_applyRedactionsAction->setIcon(QIcon(":/icons/applyredaction.png"));
    m_applyRedactionsAction->setText("Apply reda&ction...");
    m_applyRedactionsAction->setToolTip(
        "Apply marked redactions and save a separate PDF copy");
    redactionLayout->addWidget(actionButton(m_applyRedactionsAction, "Apply redaction..."));

    redactionPageLayout->addWidget(redactionGroup);
    stack->addWidget(redactionPage);

    // page 4: image
    auto *imagePage = new QWidget;
    auto *imagePageLayout = new QVBoxLayout(imagePage);
    auto *imageGroup = new QGroupBox("Image");
    auto *imageLayout = new QVBoxLayout(imageGroup);

    auto *imageHint = new QLabel(
        "Drag the image to move it, or a corner to resize it.");
    imageHint->setWordWrap(true);
    imageLayout->addWidget(imageHint);

    for (QAction *action : { m_cropImageAction, m_deleteImageAction, m_cancelImageAction }) {
        auto *button = new QToolButton;
        button->setDefaultAction(action);
        button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        button->setIconSize(QSize(24, 24));
        button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        button->setStyleSheet(QStringLiteral(
            "QToolButton:checked { border: 2px solid palette(highlight); border-radius: 4px; }"));
        imageLayout->addWidget(button);
    }

    imagePageLayout->addWidget(imageGroup);
    imagePageLayout->addStretch();
    stack->addWidget(imagePage);

    // page 5: e-sign 
    m_esignTypeAction = new QAction("Type a signature...", this);
    m_esignTypeAction->setToolTip("Type your name as a signature");
    connect(m_esignTypeAction, &QAction::triggered, this, &MainWindow::addTypedESignature);
    m_esignDrawAction = new QAction("Draw a signature...", this);
    m_esignDrawAction->setToolTip("Draw a signature with the mouse");
    connect(m_esignDrawAction, &QAction::triggered, this, &MainWindow::drawESignature);
    m_esignUploadAction = new QAction("Upload an image...", this);
    m_esignUploadAction->setToolTip("Use a picture of your signature");
    connect(m_esignUploadAction, &QAction::triggered, this, &MainWindow::uploadESignature);

    auto *esignPage = new QWidget;
    auto *esignPageLayout = new QVBoxLayout(esignPage);
    auto *esignGroup = new QGroupBox("E-sign");
    auto *esignLayout = new QVBoxLayout(esignGroup);

    auto *esignHint = new QLabel(
        "Click a saved signature to place it on the page. This is a visible mark, not a "
        "certificate-based digital signature.");
    esignHint->setWordWrap(true);
    esignLayout->addWidget(esignHint);
    m_signatureFieldLabel = new QLabel;
    m_signatureFieldLabel->setWordWrap(true);
    m_signatureFieldLabel->hide();
    esignLayout->addWidget(m_signatureFieldLabel);
    m_cancelSignatureFieldButton = new QPushButton("Cancel field selection");
    m_cancelSignatureFieldButton->hide();
    connect(m_cancelSignatureFieldButton, &QPushButton::clicked,
            this, &MainWindow::clearSignatureFieldTarget);
    esignLayout->addWidget(m_cancelSignatureFieldButton);

    esignLayout->addWidget(actionButton(m_esignTypeAction, "Type a signature..."));
    esignLayout->addWidget(actionButton(m_esignDrawAction, "Draw a signature..."));
    esignLayout->addWidget(actionButton(m_esignUploadAction, "Upload an image..."));

    auto *savedLabel = new QLabel("Saved signatures (right-click one to rename or delete it):");
    savedLabel->setWordWrap(true);
    esignLayout->addWidget(savedLabel);

    m_signatureList = new QListWidget;
    m_signatureList->setViewMode(QListView::IconMode);
    m_signatureList->setFlow(QListView::TopToBottom);
    m_signatureList->setWrapping(false);
    m_signatureList->setMovement(QListView::Static);
    m_signatureList->setResizeMode(QListView::Adjust);
    m_signatureList->setIconSize(QSize(200, 68));
    m_signatureList->setSpacing(4);
    m_signatureList->setUniformItemSizes(true);
    m_signatureList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_signatureList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_signatureList->setMinimumHeight(150);
    m_signatureList->setContextMenuPolicy(Qt::CustomContextMenu);
    esignLayout->addWidget(m_signatureList, 1);

    m_signatureEmptyLabel = new QLabel(
        "No saved signatures yet. Make one with the buttons above and it is saved here for "
        "next time.");
    m_signatureEmptyLabel->setWordWrap(true);
    m_signatureEmptyLabel->setEnabled(false);
    esignLayout->addWidget(m_signatureEmptyLabel);

    connect(m_signatureList, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) {
        useSavedESignature(item->data(Qt::UserRole).toString());
    });
    connect(m_signatureList, &QWidget::customContextMenuRequested,
            this, &MainWindow::showESignatureMenu);

    esignPageLayout->addWidget(esignGroup);
    stack->addWidget(esignPage);

    // page 6: form fields
    auto *formPage = new QWidget;
    auto *formPageLayout = new QVBoxLayout(formPage);
    auto *formGroup = new QGroupBox("Form field");
    auto *formLayout = new QVBoxLayout(formGroup);
    auto *formHint = new QLabel(
        "Choose a field type, then click to place it or drag to size it. "
        "Use Select to move, resize, or delete a field.");
    formHint->setWordWrap(true);
    formLayout->addWidget(formHint);

    m_formSelectChoice = new QRadioButton("Select");
    m_formTextChoice = new QRadioButton("Text field");
    m_formCheckBoxChoice = new QRadioButton("Checkbox");
    m_formComboBoxChoice = new QRadioButton("Dropdown");
    m_formListBoxChoice = new QRadioButton("List box");
    m_formRadioChoice = new QRadioButton("Radio button");
    m_formSignatureChoice = new QRadioButton("Signature field");
    m_formSelectChoice->setChecked(true);
    formLayout->addWidget(m_formSelectChoice);
    formLayout->addWidget(m_formTextChoice);
    formLayout->addWidget(m_formCheckBoxChoice);
    formLayout->addWidget(m_formComboBoxChoice);
    formLayout->addWidget(m_formListBoxChoice);
    formLayout->addWidget(m_formRadioChoice);
    formLayout->addWidget(m_formSignatureChoice);
    const QString listCompatibilityText =
        "List boxes may not work correctly in other PDF readers or editors.";
    const QString signatureCompatibilityText =
        "Signature fields may not work in all PDF readers or editors. "
        "A visual E-sign hides the field in other readers, but the mark remains visible.";
    auto *listPlacementHint = new QLabel(listCompatibilityText);
    listPlacementHint->setWordWrap(true);
    listPlacementHint->setVisible(false);
    formLayout->addWidget(listPlacementHint);
    auto *signaturePlacementHint = new QLabel(signatureCompatibilityText);
    signaturePlacementHint->setWordWrap(true);
    signaturePlacementHint->setVisible(false);
    formLayout->addWidget(signaturePlacementHint);
    auto *radioPlacement = new QWidget;
    auto *radioPlacementLayout = new QFormLayout(radioPlacement);
    radioPlacementLayout->setContentsMargins(0, 0, 0, 0);
    m_radioGroupChoice = new QComboBox;
    m_radioGroupChoice->setEditable(true);
    m_radioGroupChoice->setInsertPolicy(QComboBox::NoInsert);
    m_radioGroupChoice->lineEdit()->setPlaceholderText("New or existing group");
    m_radioOptionInput = new QLineEdit;
    m_radioOptionInput->setPlaceholderText("Option name");
    radioPlacementLayout->addRow("Group:", m_radioGroupChoice);
    radioPlacementLayout->addRow("Option:", m_radioOptionInput);
    auto *radioHint = new QLabel("Enter a group and option, then place the button. "
                                 "Use the same group for related options.");
    radioHint->setWordWrap(true);
    radioPlacementLayout->addRow(radioHint);
    radioPlacement->setVisible(false);
    formLayout->addWidget(radioPlacement);
    connect(m_formSelectChoice, &QRadioButton::toggled, this, [this](bool on) {
        if (on)
            m_view->setFormFieldMode(PageView::FormFieldMode::Select);
    });
    connect(m_formTextChoice, &QRadioButton::toggled, this, [this](bool on) {
        if (on)
            m_view->setFormFieldMode(PageView::FormFieldMode::AddText);
    });
    connect(m_formCheckBoxChoice, &QRadioButton::toggled, this, [this](bool on) {
        if (on)
            m_view->setFormFieldMode(PageView::FormFieldMode::AddCheckBox);
    });
    connect(m_formComboBoxChoice, &QRadioButton::toggled, this, [this](bool on) {
        if (on)
            m_view->setFormFieldMode(PageView::FormFieldMode::AddComboBox);
    });
    connect(m_formListBoxChoice, &QRadioButton::toggled, this, [this, listPlacementHint](bool on) {
        listPlacementHint->setVisible(on);
        if (on)
            m_view->setFormFieldMode(PageView::FormFieldMode::AddListBox);
    });
    connect(m_formSignatureChoice, &QRadioButton::toggled, this,
            [this, signaturePlacementHint](bool on) {
        signaturePlacementHint->setVisible(on);
        if (on)
            m_view->setFormFieldMode(PageView::FormFieldMode::AddSignature);
    });
    connect(m_formRadioChoice, &QRadioButton::toggled, this,
            [this, radioPlacement](bool on) {
        radioPlacement->setVisible(on);
        if (!on)
            return;
        QStringList groups;
        if (!m_editor || !m_editor->radioGroupNames(&groups)) {
            if (m_editor)
                QMessageBox::warning(this, "Radio groups", m_editor->lastError());
            m_formSelectChoice->setChecked(true);
            return;
        }
        const QString previous = m_radioGroupChoice->currentText();
        m_radioGroupChoice->clear();
        m_radioGroupChoice->addItems(groups);
        m_radioGroupChoice->setEditText(previous);
        m_view->setFormFieldMode(PageView::FormFieldMode::AddRadioButton);
    });
    connect(m_view, &PageView::formFieldSelectModeRequested, this, [this]() {
        m_formSelectChoice->setChecked(true);
    });
    auto *deleteField = new QPushButton("Delete selected field");
    deleteField->setEnabled(false);
    connect(deleteField, &QPushButton::clicked, m_view, &PageView::deleteSelectedFormField);
    connect(m_view, &PageView::formFieldSelectionChanged, deleteField,
            &QPushButton::setEnabled);
    connect(m_view, &PageView::formFieldSelectionChanged, deleteField, [this, deleteField](bool) {
        deleteField->setText(m_view->selectedFormFields().size() > 1
                                 ? "Delete selected fields" : "Delete selected field");
    });
    formLayout->addWidget(deleteField);
    auto *resetForm = new QPushButton("Reset form...");
    resetForm->setToolTip("Restore editable fields throughout the document to their defaults.");
    connect(resetForm, &QPushButton::clicked, m_resetFormAction, &QAction::trigger);
    connect(m_resetFormAction, &QAction::changed, resetForm, [this, resetForm]() {
        resetForm->setEnabled(m_resetFormAction->isEnabled());
    });
    formLayout->addWidget(resetForm);

    auto *styleGroup = new QGroupBox("Selected field options");
    auto *styleLayout = new QFormLayout(styleGroup);
    auto *fieldName = new QLineEdit;
    auto *nameLabel = new QLabel("Name:");
    auto *radioOption = new QLineEdit;
    auto *radioOptionLabel = new QLabel("Option:");
    auto *fieldWidth = new QDoubleSpinBox;
    auto *fieldHeight = new QDoubleSpinBox;
    for (QDoubleSpinBox *dimension : { fieldWidth, fieldHeight }) {
        dimension->setDecimals(3);
        dimension->setRange(0.001, 10000000);
        dimension->setSuffix(" pt");
        dimension->setKeyboardTracking(false);
    }
    styleLayout->addRow(nameLabel, fieldName);
    styleLayout->addRow(radioOptionLabel, radioOption);
    styleLayout->addRow("Width:", fieldWidth);
    styleLayout->addRow("Height:", fieldHeight);
    auto *fieldFont = new QComboBox;
    fieldFont->addItems(AnnotationFonts::families());
    auto *fieldMark = new QComboBox;
    fieldMark->addItem("Check", int(PdfEditor::CheckMark::Check));
    fieldMark->addItem("Cross", int(PdfEditor::CheckMark::Cross));
    fieldMark->addItem("Shade", int(PdfEditor::CheckMark::Shade));
    auto *fieldColor = new ColorMenuButton(Qt::black);
    auto *fontLabel = new QLabel("Font:");
    auto *markLabel = new QLabel("Mark:");
    auto *colorLabel = new QLabel("Color:");
    styleLayout->addRow(fontLabel, fieldFont);
    styleLayout->addRow(markLabel, fieldMark);
    styleLayout->addRow(colorLabel, fieldColor);
    auto *optionsWidget = new QWidget;
    auto *optionsLayout = new QVBoxLayout(optionsWidget);
    optionsLayout->setContentsMargins(0, 0, 0, 0);
    auto *optionList = new QListWidget;
    optionList->setMinimumHeight(100);
    optionList->setMaximumHeight(150);
    optionsLayout->addWidget(optionList);
    auto *optionButtons = new QHBoxLayout;
    auto *addOption = new QPushButton("Add");
    auto *renameOption = new QPushButton("Rename");
    auto *removeOption = new QPushButton("Remove");
    optionButtons->addWidget(addOption);
    optionButtons->addWidget(renameOption);
    optionButtons->addWidget(removeOption);
    optionsLayout->addLayout(optionButtons);
    auto *orderButtons = new QHBoxLayout;
    auto *optionUp = new QPushButton("Move up");
    auto *optionDown = new QPushButton("Move down");
    orderButtons->addWidget(optionUp);
    orderButtons->addWidget(optionDown);
    optionsLayout->addLayout(orderButtons);
    auto *defaultChoice = new QComboBox;
    auto *optionsLabel = new QLabel("Options:");
    auto *defaultLabel = new QLabel("Default:");
    auto *selectionMode = new QComboBox;
    selectionMode->addItem("Single selection", false);
    selectionMode->addItem("Multiple selection", true);
    auto *selectionModeLabel = new QLabel("Selection:");
    styleLayout->addRow(optionsLabel, optionsWidget);
    styleLayout->addRow(defaultLabel, defaultChoice);
    styleLayout->addRow(selectionModeLabel, selectionMode);
    auto *listCompatibilityHint = new QLabel(listCompatibilityText);
    listCompatibilityHint->setWordWrap(true);
    styleLayout->addRow(listCompatibilityHint);
    auto *signatureCompatibilityHint = new QLabel(signatureCompatibilityText);
    signatureCompatibilityHint->setWordWrap(true);
    styleLayout->addRow(signatureCompatibilityHint);
    const auto updateDefaults = [optionList, defaultChoice]() {
        const QVariant previous = defaultChoice->currentData();
        const QSignalBlocker blocker(defaultChoice);
        defaultChoice->clear();
        defaultChoice->addItem("No default");
        for (int i = 0; i < optionList->count(); ++i) {
            QListWidgetItem *item = optionList->item(i);
            defaultChoice->addItem(item->text(), item->data(Qt::UserRole));
        }
        const int index = previous.isValid() ? defaultChoice->findData(previous) : 0;
        defaultChoice->setCurrentIndex(index < 0 ? 0 : index);
    };
    connect(addOption, &QPushButton::clicked, this, [this, optionList, updateDefaults]() {
        bool accepted = false;
        const QString label = QInputDialog::getText(this, "Add option", "Option:",
                                                     QLineEdit::Normal, QString(), &accepted).trimmed();
        if (!accepted)
            return;
        if (label.isEmpty()) {
            QMessageBox::warning(this, "Form option", "Enter a nonempty option.");
            return;
        }
        for (int i = 0; i < optionList->count(); ++i) {
            if (optionList->item(i)->text() == label
                || optionList->item(i)->data(Qt::UserRole).toString() == label) {
                QMessageBox::warning(this, "Form option", "That option or its value already exists.");
                return;
            }
        }
        auto *item = new QListWidgetItem(label, optionList);
        item->setData(Qt::UserRole, label);
        optionList->setCurrentItem(item);
        updateDefaults();
    });
    connect(renameOption, &QPushButton::clicked, this, [this, optionList, updateDefaults]() {
        QListWidgetItem *item = optionList->currentItem();
        if (!item)
            return;
        bool accepted = false;
        const QString label = QInputDialog::getText(this, "Rename option", "Option:",
                                                     QLineEdit::Normal, item->text(), &accepted).trimmed();
        if (!accepted)
            return;
        if (label.isEmpty()) {
            QMessageBox::warning(this, "Form option", "Enter a nonempty option.");
            return;
        }
        for (int i = 0; i < optionList->count(); ++i) {
            if (optionList->item(i) != item && optionList->item(i)->text() == label) {
                QMessageBox::warning(this, "Form option", "That option already exists.");
                return;
            }
        }
        item->setText(label);
        updateDefaults();
    });
    connect(removeOption, &QPushButton::clicked, this, [optionList, updateDefaults]() {
        delete optionList->takeItem(optionList->currentRow());
        updateDefaults();
    });
    connect(optionUp, &QPushButton::clicked, this, [optionList, updateDefaults]() {
        const int row = optionList->currentRow();
        if (row > 0) {
            QListWidgetItem *item = optionList->takeItem(row);
            optionList->insertItem(row - 1, item);
            optionList->setCurrentItem(item);
            updateDefaults();
        }
    });
    connect(optionDown, &QPushButton::clicked, this, [optionList, updateDefaults]() {
        const int row = optionList->currentRow();
        if (row >= 0 && row + 1 < optionList->count()) {
            QListWidgetItem *item = optionList->takeItem(row);
            optionList->insertItem(row + 1, item);
            optionList->setCurrentItem(item);
            updateDefaults();
        }
    });
    auto *applyStyle = new QPushButton("Apply options");
    styleLayout->addRow(applyStyle);
    styleGroup->setVisible(false);
    formLayout->addWidget(styleGroup);
    auto *bulkGroup = new QGroupBox("Selected fields options");
    auto *bulkLayout = new QFormLayout(bulkGroup);
    auto *bulkHint = new QLabel("Changes apply to all selected fields. Other properties stay unchanged.");
    bulkHint->setWordWrap(true);
    bulkLayout->addRow(bulkHint);
    auto *bulkWidth = new QDoubleSpinBox;
    auto *bulkHeight = new QDoubleSpinBox;
    for (QDoubleSpinBox *dimension : {bulkWidth, bulkHeight}) {
        dimension->setDecimals(3);
        dimension->setRange(0, 10000000);
        dimension->setSpecialValueText("Mixed");
        dimension->setSuffix(" pt");
        dimension->setKeyboardTracking(false);
    }
    bulkLayout->addRow("Width:", bulkWidth);
    bulkLayout->addRow("Height:", bulkHeight);
    auto *bulkFontLabel = new QLabel("Font:");
    auto *bulkFont = new QComboBox;
    bulkFont->addItems(AnnotationFonts::families());
    bulkFont->setPlaceholderText("Mixed");
    bulkLayout->addRow(bulkFontLabel, bulkFont);
    auto *bulkMarkLabel = new QLabel("Mark:");
    auto *bulkMark = new QComboBox;
    bulkMark->addItem("Check", int(PdfEditor::CheckMark::Check));
    bulkMark->addItem("Cross", int(PdfEditor::CheckMark::Cross));
    bulkMark->addItem("Shade", int(PdfEditor::CheckMark::Shade));
    bulkMark->setPlaceholderText("Mixed");
    bulkLayout->addRow(bulkMarkLabel, bulkMark);
    auto *bulkColorLabel = new QLabel("Color:");
    auto *bulkColor = new ColorMenuButton(Qt::black);
    bulkLayout->addRow(bulkColorLabel, bulkColor);
    auto *bulkApply = new QPushButton("Apply to selected fields");
    bulkLayout->addRow(bulkApply);
    bulkGroup->setVisible(false);
    formLayout->addWidget(bulkGroup);
    connect(m_view, &PageView::formFieldSelectionChanged, this,
            [this, bulkGroup, bulkWidth, bulkHeight, bulkFontLabel, bulkFont,
             bulkMarkLabel, bulkMark, bulkColorLabel, bulkColor](bool) {
        const auto selections = m_view->selectedFormFields();
        bool sameType = selections.size() > 1;
        for (const auto &selection : selections)
            sameType = sameType && selection.field.type == selections.first().field.type;
        bulkGroup->setVisible(sameType);
        if (!sameType)
            return;
        const PageView::FormField &field = selections.first().field;
        bool sameWidth = true, sameHeight = true, sameFont = true, sameMark = true, sameColor = true;
        for (const auto &selection : selections) {
            sameWidth &= selection.field.editBounds.width() == field.editBounds.width();
            sameHeight &= selection.field.editBounds.height() == field.editBounds.height();
            sameFont &= selection.field.fontFamily == field.fontFamily;
            sameMark &= selection.field.checkMark == field.checkMark;
            sameColor &= selection.field.color == field.color;
        }
        bulkWidth->setValue(sameWidth ? field.editBounds.width() : 0);
        bulkHeight->setValue(sameHeight ? field.editBounds.height() : 0);
        bulkWidth->setProperty("initialValue", bulkWidth->value());
        bulkHeight->setProperty("initialValue", bulkHeight->value());
        const bool text = field.type == PageView::FormField::Type::Text;
        const bool checkbox = field.type == PageView::FormField::Type::CheckBox;
        bulkFontLabel->setVisible(text);
        bulkFont->setVisible(text);
        bulkMarkLabel->setVisible(checkbox);
        bulkMark->setVisible(checkbox);
        bulkColorLabel->setVisible(text || checkbox);
        bulkColor->setVisible(text || checkbox);
        bulkFont->setCurrentIndex(sameFont ? bulkFont->findText(field.fontFamily) : -1);
        bulkMark->setCurrentIndex(sameMark ? bulkMark->findData(int(field.checkMark)) : -1);
        bulkFont->setProperty("changed", false);
        bulkMark->setProperty("changed", false);
        if (sameColor)
            bulkColor->setColor(field.color);
        else
            bulkColor->setMixed();
        bulkColor->setProperty("changed", false);
    });
    for (QComboBox *choice : {bulkFont, bulkMark}) {
        connect(choice, qOverload<int>(&QComboBox::currentIndexChanged), choice, [choice](int index) {
            choice->setProperty("changed", index >= 0);
        });
        connect(choice, qOverload<int>(&QComboBox::activated), choice, [choice](int index) {
            choice->setProperty("changed", index >= 0);
        });
    }
    connect(bulkColor, &ColorMenuButton::colorChanged, bulkColor, [bulkColor](const QColor &) {
        bulkColor->setProperty("changed", true);
    });
    connect(bulkApply, &QPushButton::clicked, this,
            [this, bulkWidth, bulkHeight, bulkFont, bulkMark, bulkColor]() {
        const auto selections = m_view->selectedFormFields();
        if (!m_editor || selections.size() < 2 || m_viewOnly || m_documentLoadPending
            || m_documentOperationPending || m_editor->hasDigitalSignatures())
            return;
        const auto type = selections.first().field.type;
        for (const auto &selection : selections) {
            if (selection.field.type != type)
                return;
        }
        bulkWidth->interpretText();
        bulkHeight->interpretText();
        const bool width = bulkWidth->value() != bulkWidth->property("initialValue").toDouble();
        const bool height = bulkHeight->value() != bulkHeight->property("initialValue").toDouble();
        const bool font = type == PageView::FormField::Type::Text && bulkFont->property("changed").toBool();
        const bool mark = type == PageView::FormField::Type::CheckBox && bulkMark->property("changed").toBool();
        const bool color = (type == PageView::FormField::Type::Text
                            || type == PageView::FormField::Type::CheckBox)
                           && bulkColor->property("changed").toBool();
        if (!width && !height && !font && !mark && !color)
            return;
        const QVector<QSizeF> pageSizes = m_view->pageSizes();
        for (const auto &selection : selections) {
            QRectF bounds = selection.field.editBounds;
            if (width)
                bounds.setWidth(bulkWidth->value());
            if (height)
                bounds.setHeight(bulkHeight->value());
            if ((width || height)
                && (bounds.width() < 6 || bounds.height() < 6 || selection.page < 0
                    || selection.page >= pageSizes.size()
                    || bounds.right() > pageSizes[selection.page].width()
                    || bounds.bottom() > pageSizes[selection.page].height())) {
                QMessageBox::warning(this, "Edit form fields failed",
                                     "Each field must be at least 6 points wide and high and fit on its page.");
                return;
            }
        }
        EditOperationGuard operation(this);
        QList<int> pages;
        bool modified = false;
        for (const auto &selection : selections) {
            const auto &field = selection.field;
            QRectF bounds = field.editBounds;
            if (width)
                bounds.setWidth(bulkWidth->value());
            if (height)
                bounds.setHeight(bulkHeight->value());
            const QString family = font ? bulkFont->currentText()
                : (type == PageView::FormField::Type::Text ? field.fontFamily : QStringLiteral("Helvetica"));
            const QColor chosenColor = color ? bulkColor->color() : field.color;
            const auto chosenMark = mark ? static_cast<PdfEditor::CheckMark>(bulkMark->currentData().toInt())
                                         : field.checkMark;
            const bool boundsChanged = (width || height) && bounds != field.editBounds;
            const bool styleChanged = font || mark || (color && chosenColor != field.color);
            if ((boundsChanged
                 && !m_editor->setFormFieldBounds(selection.page, field.widgetIndex, bounds))
                || (styleChanged
                    && !m_editor->setFormFieldStyle(selection.page, field.widgetIndex,
                                                    family, chosenColor, chosenMark,
                                                    !font, !color, !mark))) {
                const QString error = m_editor->lastError();
                if (reopenEditor(m_history.current())) {
                    m_addFormFieldAction->setChecked(true);
                    QMessageBox::warning(this, "Edit form fields failed", error);
                } else {
                    QMessageBox::warning(this, "Edit form fields failed",
                                         error + "\nCould not restore the document.");
                }
                updateActions();
                return;
            }
            modified |= boundsChanged || styleChanged;
            if ((boundsChanged || styleChanged) && !pages.contains(selection.page))
                pages.append(selection.page);
        }
        if (modified) {
            m_view->clearSelectedFormField();
            refreshAfterPageEdit(pages, m_view->currentPage());
        }
    });
    connect(m_view, &PageView::formFieldSelectionChanged, this,
            [this, styleGroup, nameLabel, fieldName, radioOptionLabel, radioOption,
             fieldWidth, fieldHeight, fontLabel, fieldFont,
             markLabel, fieldMark, colorLabel, fieldColor, optionsLabel, optionsWidget,
             optionList, defaultLabel, defaultChoice, updateDefaults, addOption, renameOption,
             removeOption, optionUp, optionDown, selectionMode, selectionModeLabel,
             listCompatibilityHint, signatureCompatibilityHint](bool selected) {
        const bool single = selected && m_view->selectedFormFields().size() == 1;
        styleGroup->setVisible(single);
        if (!single)
            return;
        const PageView::FormField field = m_view->selectedFormField();
        fieldName->setText(field.name);
        fieldWidth->setValue(field.editBounds.width());
        fieldHeight->setValue(field.editBounds.height());
        fieldWidth->setProperty("initialValue", fieldWidth->value());
        fieldHeight->setProperty("initialValue", fieldHeight->value());
        const bool text = field.type == PageView::FormField::Type::Text;
        const bool checkbox = field.type == PageView::FormField::Type::CheckBox;
        const bool dropdown = field.type == PageView::FormField::Type::ComboBox;
        const bool list = field.type == PageView::FormField::Type::ListBox;
        const bool radio = field.type == PageView::FormField::Type::RadioButton;
        listCompatibilityHint->setVisible(list);
        signatureCompatibilityHint->setVisible(field.type == PageView::FormField::Type::Signature);
        selectionModeLabel->setVisible(list);
        selectionMode->setVisible(list);
        selectionMode->setCurrentIndex(field.multiSelect ? 1 : 0);
        nameLabel->setText(radio ? "Group name:" : "Name:");
        radioOptionLabel->setVisible(radio);
        radioOption->setVisible(radio);
        radioOption->setText(field.radioOption);
        if (radio)
            m_radioGroupChoice->setEditText(field.name);
        fontLabel->setVisible(text);
        fieldFont->setVisible(text);
        markLabel->setVisible(checkbox);
        fieldMark->setVisible(checkbox);
        colorLabel->setVisible(text || checkbox);
        fieldColor->setVisible(text || checkbox);
        optionsLabel->setVisible(dropdown || radio || list);
        optionsWidget->setVisible(dropdown || radio || list);
        defaultLabel->setVisible(dropdown || radio || list);
        defaultChoice->setVisible(dropdown || radio || list);
        for (QPushButton *button : { addOption, renameOption, removeOption, optionUp, optionDown })
            button->setVisible(dropdown || list);
        fieldFont->setCurrentText(field.fontFamily);
        fieldMark->setCurrentIndex(fieldMark->findData(int(field.checkMark)));
        fieldColor->setColor(field.color);
        optionList->clear();
        defaultChoice->clear();
        for (int i = 0; i < field.options.size(); ++i) {
            auto *item = new QListWidgetItem(field.options[i], optionList);
            item->setData(Qt::UserRole, field.optionValues.value(i, field.options[i]));
        }
        updateDefaults();
        if (field.hasDefaultValue) {
            int index = defaultChoice->findData(field.defaultValue);
            if (index < 0) {
                defaultChoice->addItem("Unavailable default: " + field.defaultValue,
                                       field.defaultValue);
                index = defaultChoice->count() - 1;
            }
            defaultChoice->setCurrentIndex(index);
        }
    });
    connect(applyStyle, &QPushButton::clicked, this,
            [this, fieldName, radioOption, fieldWidth, fieldHeight, fieldFont, fieldMark, fieldColor,
             optionList, defaultChoice, selectionMode]() {
        const int page = m_view->selectedFormPage();
        const PageView::FormField field = m_view->selectedFormField();
        if (!m_editor || page < 0 || m_viewOnly || m_documentLoadPending
            || m_documentOperationPending || m_editor->hasDigitalSignatures())
            return;
        fieldWidth->interpretText();
        fieldHeight->interpretText();
        const QString name = fieldName->text() == field.name ? field.name : fieldName->text().trimmed();
        const bool nameChanged = name != field.name;
        const bool widthChanged = fieldWidth->value() != fieldWidth->property("initialValue").toDouble();
        const bool heightChanged = fieldHeight->value() != fieldHeight->property("initialValue").toDouble();
        QRectF bounds = field.editBounds;
        if (widthChanged)
            bounds.setWidth(fieldWidth->value());
        if (heightChanged)
            bounds.setHeight(fieldHeight->value());
        const auto mark = static_cast<PdfEditor::CheckMark>(fieldMark->currentData().toInt());
        const bool dropdown = field.type == PageView::FormField::Type::ComboBox;
        const bool list = field.type == PageView::FormField::Type::ListBox;
        const bool radio = field.type == PageView::FormField::Type::RadioButton;
        const bool styleChanged = (field.type == PageView::FormField::Type::Text
                                   || field.type == PageView::FormField::Type::CheckBox)
            && (fieldColor->color() != field.color
            || (field.type == PageView::FormField::Type::Text
                ? fieldFont->currentText() != field.fontFamily : mark != field.checkMark));
        QStringList labels, values;
        if (dropdown || radio || list) {
            for (int i = 0; i < optionList->count(); ++i) {
                labels.append(optionList->item(i)->text());
                values.append(optionList->item(i)->data(Qt::UserRole).toString());
            }
        }
        const bool hasDefault = defaultChoice->currentIndex() > 0;
        const QString defaultValue = defaultChoice->currentData().toString();
        const int defaultIndex = hasDefault ? values.indexOf(defaultValue) : -1;
        const bool defaultChanged = (dropdown || radio || list)
            && (field.hasDefaultValue != hasDefault
                || (hasDefault && field.defaultValue != defaultValue));
        const bool multiSelect = list && selectionMode->currentData().toBool();
        const bool optionsChanged = (dropdown || list)
            && (labels != field.options || values != field.optionValues || defaultChanged
                || (list && multiSelect != field.multiSelect));
        const QString option = radioOption->text() == field.radioOption
                                   ? field.radioOption : radioOption->text().trimmed();
        const bool radioChanged = radio
            && (nameChanged || option != field.radioOption || defaultChanged);
        if (!nameChanged && !widthChanged && !heightChanged && !styleChanged && !optionsChanged
            && !radioChanged)
            return;
        if ((optionsChanged || radioChanged) && hasDefault && defaultIndex < 0) {
            QMessageBox::warning(this, radio ? "Radio options" : "Form options",
                                 "Choose an available default option or select No default.");
            return;
        }
        if (optionsChanged && !field.value.isEmpty() && !values.contains(field.value)
            && !list
            && QMessageBox::warning(this, "Remove selected option",
                                    "The current selection will be cleared. Continue?",
                                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                   != QMessageBox::Yes)
            return;
        if (list && optionsChanged) {
            int remaining = 0;
            bool removed = false;
            for (const QString &value : field.selectedValues) {
                if (values.contains(value))
                    ++remaining;
                else
                    removed = true;
            }
            if ((removed || (!multiSelect && remaining > 1))
                && QMessageBox::warning(this, "Change list box selection",
                                        "Some current selections will be cleared. Continue?",
                                        QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                       != QMessageBox::Yes)
                return;
        }
        if (widthChanged || heightChanged) {
            const QVector<QSizeF> pageSizes = m_view->pageSizes();
            if (bounds.width() < 6 || bounds.height() < 6 || page >= pageSizes.size()
                || bounds.right() > pageSizes[page].width()
                || bounds.bottom() > pageSizes[page].height()) {
                QMessageBox::warning(this, "Edit form field failed",
                                     "The field must be at least 6 points wide and high and fit on the page.");
                return;
            }
        }
        EditOperationGuard operation(this);
        if ((radioChanged && !m_editor->setRadioButtonProperties(page, field.widgetIndex, name,
                                                                  option, hasDefault ? defaultValue : QString()))
            || (nameChanged && !radio && !m_editor->renameFormField(page, field.widgetIndex, name))
            || ((widthChanged || heightChanged)
                && !m_editor->setFormFieldBounds(page, field.widgetIndex, bounds))
            || (styleChanged && !m_editor->setFormFieldStyle(page, field.widgetIndex,
                                                              fieldFont->currentText(),
                                                              fieldColor->color(), mark))
            || (optionsChanged && !m_editor->setFormFieldOptions(page, field.widgetIndex,
                                                                   labels, values, defaultIndex,
                                                                   multiSelect))) {
            const QString error = m_editor->lastError();
            if (reopenEditor(m_history.current())) {
                m_addFormFieldAction->setChecked(true);
                QMessageBox::warning(this, "Edit form field failed", error);
            } else {
                QMessageBox::warning(this, "Edit form field failed",
                                     error + "\nCould not restore the document.");
            }
            updateActions();
            return;
        }
        if (radioChanged) {
            if (refreshAfterEdit(page, {}, m_view->pageSizes())) {
                m_addFormFieldAction->setChecked(true);
                m_view->selectFormField(page, name, field.radioValue);
            }
        } else if (refreshAfterPageEdit({ page }, page)) {
            m_view->selectFormField(page, name, field.radioValue);
        }
    });
    formPageLayout->addWidget(formGroup);
    formPageLayout->addStretch();
    stack->addWidget(formPage);

    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setWidget(stack);

    m_toolsDock = new QDockWidget("Tools", this);
    m_toolsDock->setObjectName("toolsDock");
    m_toolsDock->setWidget(scroll);
    m_toolsDock->setMinimumWidth(240);
    m_toolsDock->setFeatures(QDockWidget::DockWidgetClosable |
                             QDockWidget::DockWidgetMovable);
    addDockWidget(Qt::RightDockWidgetArea, m_toolsDock);
    resizeDocks({ m_toolsDock }, { 260 }, Qt::Horizontal);
    m_toolsDock->hide();

    if (m_viewMenu) {
        const QList<QAction *> viewActions = m_viewMenu->actions();
        m_viewMenu->insertAction(viewActions.value(2), m_toolsDock->toggleViewAction());
    }

    // Only a pane opened by selecting a tool closes itself again when no tool is active.
    const auto openedByTool = std::make_shared<bool>(false);
    const auto showForTool = [this, openedByTool]() {
        if (!m_toolsDock->isVisible()) {
            m_toolsDock->show();
            *openedByTool = true;
        }
    };
    connect(m_toolsDock, &QDockWidget::visibilityChanged, this,
            [openedByTool](bool visible) {
                if (!visible)
                    *openedByTool = false;
            });

    const auto updatePane = [this, stack, overlay, textGroup, textBoxSection,
                             reconstructSection, openedByTool, showForTool]() {
        const bool reconstructing = m_reconstructAction->isChecked();

        int page = kToolsPageNone;
        if (reconstructing || m_addTextAction->isChecked() || m_view->isTextEditorOpen()
            || m_view->hasSelectedTextAnnotation())
            page = kToolsPageText;
        else if (m_drawAction->isChecked())
            page = kToolsPageDraw;
        else if (m_view->hasActiveImagePlacement() || m_view->hasSelectedImageStamp())
            page = kToolsPageImage;
        else if (m_esignAction->isChecked())
            page = kToolsPageESign;
        else if (m_addFormFieldAction->isChecked())
            page = kToolsPageFormField;
        else if (m_redactAction->isChecked() || m_view->hasRedactionAreas())
            page = kToolsPageRedaction;

        const int previousPage = stack->currentIndex();
        stack->setCurrentIndex(page);
        if (page != kToolsPageNone && page != previousPage)
            showForTool();
        else if (page == kToolsPageNone && *openedByTool)
            m_toolsDock->hide();
        reconstructSection->setVisible(reconstructing);
        textBoxSection->setVisible(!reconstructing);

        const bool typing = reconstructing
                                ? overlay->isEditing()
                                : (m_addTextAction->isChecked() || m_view->isTextEditorOpen()
                                   || m_view->hasSelectedTextAnnotation());
        textGroup->setEnabled(typing);
    };

    for (QAction *action : { m_addTextAction, m_addFormFieldAction, m_drawAction, m_redactAction,
                             m_reconstructAction, m_esignAction }) {
        connect(action, &QAction::toggled, this, [updatePane, showForTool](bool on) {
            updatePane();
            if (on)
                showForTool();
        });
    }
    connect(m_esignAction, &QAction::toggled, this, [this](bool on) {
        if (on)
            refreshESignatureList();
        else
            clearSignatureFieldTarget();
    });
    connect(m_view, &PageView::redactionToolChanged, this,
            [updatePane](bool) { updatePane(); });
    connect(m_view, &PageView::formFieldToolChanged, this,
            [updatePane](bool) { updatePane(); });
    connect(m_view, &PageView::imagePlacementStateChanged, this,
            [updatePane](bool, bool) { updatePane(); });
    connect(m_view, &PageView::imageStampSelectionChanged, this,
            [updatePane](bool) { updatePane(); });
    connect(m_view, &PageView::textAnnotationSelectionChanged, this,
            [updatePane](bool) { updatePane(); });
    connect(m_view, &PageView::pendingChangesChanged, this, [updatePane]() { updatePane(); });
    connect(overlay, &ReconstructionOverlay::editingChanged, this,
            [updatePane](bool) { updatePane(); });

    const auto styleFromControls = [this, checkedAlignment]() {
        PageView::TextStyle style;
        style.family = m_fontBox->currentText();
        style.sizePoints = m_fontSizeBox->value();
        style.color = m_textColorButton->color();
        style.bold = m_boldAction->isChecked();
        style.italic = m_italicAction->isChecked();
        style.underline = m_underlineAction->isChecked();
        style.alignment = checkedAlignment();
        return style;
    };

    const auto applyTextBoxStyle = [this, styleFromControls](PageView::TextProperty property) {
        const PageView::TextStyle style = styleFromControls();
        if (m_view->applyTextFormatChange(style, property))
            return;
        m_textBoxStyle = style;
        m_view->setTextStyle(m_textBoxStyle);
    };

    auto showTextBoxStyle = [this, showAlignment]() {
        const QSignalBlocker fontBlocker(m_fontBox);
        const QSignalBlocker sizeBlocker(m_fontSizeBox);
        const QSignalBlocker colorBlocker(m_textColorButton);
        const QSignalBlocker boldBlocker(m_boldAction);
        const QSignalBlocker italicBlocker(m_italicAction);
        const QSignalBlocker underlineBlocker(m_underlineAction);
        m_fontBox->setCurrentText(m_textBoxStyle.family);
        m_fontSizeBox->setValue(qRound(m_textBoxStyle.sizePoints));
        m_textColorButton->setColor(m_textBoxStyle.color);
        m_boldAction->setChecked(m_textBoxStyle.bold);
        m_italicAction->setChecked(m_textBoxStyle.italic);
        m_underlineAction->setChecked(m_textBoxStyle.underline);
        showAlignment(m_textBoxStyle.alignment);
    };

    connect(m_fontBox, &QComboBox::currentTextChanged, this,
            [applyTextBoxStyle](const QString &) {
        applyTextBoxStyle(PageView::TextProperty::Family);
    });

    connect(reconFontBox, &QComboBox::textActivated, this,
            [overlay](const QString &family) {
        if (overlay->isEditing())
            overlay->setFontName(family);
    });
    connect(m_fontSizeBox, &QSpinBox::valueChanged, this,
            [overlay, applyTextBoxStyle](int points) {
        if (overlay->isEditing())
            overlay->setFontSize(points);
        else
            applyTextBoxStyle(PageView::TextProperty::Size);
    });
    connect(m_textColorButton, &ColorMenuButton::colorChanged, this,
            [overlay, applyTextBoxStyle](const QColor &color) {
        if (overlay->isEditing())
            overlay->setTextColor(color);
        else
            applyTextBoxStyle(PageView::TextProperty::Color);
    });
    connect(m_boldAction, &QAction::toggled, this, [overlay, applyTextBoxStyle](bool on) {
        if (overlay->isEditing())
            overlay->setBold(on);
        else
            applyTextBoxStyle(PageView::TextProperty::Bold);
    });
    connect(m_italicAction, &QAction::toggled, this, [overlay, applyTextBoxStyle](bool on) {
        if (overlay->isEditing())
            overlay->setItalic(on);
        else
            applyTextBoxStyle(PageView::TextProperty::Italic);
    });
    connect(m_underlineAction, &QAction::toggled, this, [overlay, applyTextBoxStyle](bool on) {
        if (overlay->isEditing())
            overlay->setUnderlined(on);
        else
            applyTextBoxStyle(PageView::TextProperty::Underline);
    });
    connect(alignGroup, &QActionGroup::triggered, this,
            [overlay, applyTextBoxStyle, checkedAlignment](QAction *) {
        if (overlay->isEditing())
            overlay->setAlignment(checkedAlignment());
        else
            applyTextBoxStyle(PageView::TextProperty::Alignment);
    });

    connect(overlay, &ReconstructionOverlay::formatChanged, this,
            [this, reconFontBox, showAlignment](const ReconstructionFormat &format) {
        const QSignalBlocker sizeBlocker(m_fontSizeBox);
        const QSignalBlocker colorBlocker(m_textColorButton);
        const QSignalBlocker boldBlocker(m_boldAction);
        const QSignalBlocker italicBlocker(m_italicAction);
        const QSignalBlocker underlineBlocker(m_underlineAction);
        if (!format.fontFamily.isEmpty())
            reconFontBox->setCurrentFont(QFont(format.fontFamily));
        m_fontSizeBox->setValue(qRound(format.sizePoints));
        m_textColorButton->setColor(format.color);
        m_boldAction->setChecked(format.bold);
        m_italicAction->setChecked(format.italic);
        m_underlineAction->setChecked(format.underlined);
        showAlignment(format.alignment);
    });
    connect(overlay, &ReconstructionOverlay::editingChanged, this,
            [this, reconFontBox, showTextBoxStyle](bool editing) {
        m_fontBox->setVisible(!editing);
        reconFontBox->setVisible(editing);
        if (!editing)
            showTextBoxStyle();
    });
    connect(overlay, &ReconstructionOverlay::pendingChanged, this,
            [pendingLabel](int count) {
        pendingLabel->setText(count > 0
                                  ? QString("%1 edit(s) waiting to be applied.").arg(count)
                                  : QStringLiteral("No edits waiting."));
    });

    const auto showAnnotationStyle = [this, showAlignment](const PageView::TextStyle &style) {
        const QSignalBlocker fontBlocker(m_fontBox);
        const QSignalBlocker sizeBlocker(m_fontSizeBox);
        const QSignalBlocker colorBlocker(m_textColorButton);
        const QSignalBlocker boldBlocker(m_boldAction);
        const QSignalBlocker italicBlocker(m_italicAction);
        const QSignalBlocker underlineBlocker(m_underlineAction);
        m_fontBox->setCurrentText(style.family);
        m_fontSizeBox->setValue(qRound(style.sizePoints));
        m_textColorButton->setColor(style.color);
        m_boldAction->setChecked(style.bold);
        m_italicAction->setChecked(style.italic);
        m_underlineAction->setChecked(style.underline);
        showAlignment(style.alignment);
    };
    connect(m_view, &PageView::textEditorFormatChanged, this, showAnnotationStyle);
    connect(m_view, &PageView::selectedTextAnnotationStyleChanged, this, showAnnotationStyle);
    connect(m_view, &PageView::textAnnotationSelectionChanged, this,
            [this, overlay, showTextBoxStyle](bool selected) {
        if (!selected && !overlay->isEditing() && !m_view->isTextEditorOpen())
            showTextBoxStyle();
    });
    connect(m_view, &PageView::textEditorClosed, this,
            [this, overlay, showTextBoxStyle]() {
        if (!overlay->isEditing() && !m_view->hasSelectedTextAnnotation())
            showTextBoxStyle();
    });

    auto applyDrawStyle = [this, size, opacity, colorButton]() {
        PageView::DrawStyle style;
        style.color = colorButton->color();
        style.widthPoints = size->value();
        style.opacity = opacity->value() / 100.0;
        m_view->setDrawStyle(style);
    };
    connect(size, &QSpinBox::valueChanged, this, applyDrawStyle);
    connect(opacity, &QSpinBox::valueChanged, this, applyDrawStyle);
    connect(colorButton, &ColorMenuButton::colorChanged, this, applyDrawStyle);

    connect(mode, &QComboBox::currentIndexChanged, this,
            [this, size, opacity, colorButton, applyDrawStyle](int index) {
                if (index == 3)
                    m_view->commitPendingEdits();
                if (index == 0) {
                    size->setValue(2);
                    opacity->setValue(100);
                    colorButton->setColor(QColor(0, 0, 0));
                } else if (index == 1) {
                    size->setValue(14);
                    opacity->setValue(35);
                    colorButton->setColor(QColor(255, 220, 0));
                } else if (index == 2) {
                    size->setValue(16);
                    opacity->setValue(100);
                    colorButton->setColor(QColor(255, 255, 255));
                } else {
                    size->setValue(16);
                }
                opacity->setEnabled(index != 3);
                colorButton->setEnabled(index != 3);
                m_view->setEraserActive(index == 3);
                applyDrawStyle();
            });

    const auto refreshRedactionList = [this, redactionList, deleteAreaButton,
                                       clearAreasButton]() {
        const QVector<PdfEditor::RedactionArea> areas = m_view->redactionAreas();
        {
            const QSignalBlocker blocker(redactionList);
            redactionList->clear();
            for (const PdfEditor::RedactionArea &area : areas) {
                redactionList->addItem(QString("Page %1: %2 x %3 pt")
                                           .arg(area.page + 1)
                                           .arg(qRound(area.bounds.width()))
                                           .arg(qRound(area.bounds.height())));
            }
        }
        deleteAreaButton->setEnabled(false);
        clearAreasButton->setEnabled(!areas.isEmpty());
        m_view->setHighlightedRedactionArea(-1);
    };

    connect(m_view, &PageView::redactionAreasChanged, this,
            [refreshRedactionList, updatePane](int) {
        refreshRedactionList();
        updatePane();
    });

    connect(redactionList, &QListWidget::currentRowChanged, this,
            [this, deleteAreaButton](int row) {
        deleteAreaButton->setEnabled(row >= 0);
        m_view->setHighlightedRedactionArea(row);

        const QVector<PdfEditor::RedactionArea> areas = m_view->redactionAreas();
        if (row >= 0 && row < areas.size())
            m_view->jumpToPage(areas.at(row).page, areas.at(row).bounds.center());
    });
    connect(deleteAreaButton, &QPushButton::clicked, this, [this, redactionList]() {
        m_view->removeRedactionArea(redactionList->currentRow());
    });
    connect(clearAreasButton, &QPushButton::clicked,
            m_view, &PageView::clearRedactionAreas);

    m_textBoxStyle = styleFromControls();
    m_view->setTextStyle(m_textBoxStyle);
    applyDrawStyle();
    refreshRedactionList();
    refreshESignatureList();
    updatePane();
}