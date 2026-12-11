#include "MainWindow.h"

#include "MuPdfPageProvider.h"

#include <QAbstractPrintDialog>
#include <QMessageBox>
#include <QPageLayout>
#include <QPainter>
#include <QPrintDialog>
#include <QPrinter>
#include <QStatusBar>

void MainWindow::printDocument()
{
    if (!m_editor || m_documentLoadPending || m_documentOperationPending)
        return;

    if (!applyAndLeaveReconstruction()) {
        QMessageBox::information(
            this, "Print",
            "Apply or discard the pending reconstruct edits before printing.");
        return;
    }

    m_view->commitPendingEdits();
    const int pageCount = m_editor->pageCount();
    if (pageCount <= 0) {
        QMessageBox::warning(
            this, "Print",
            m_editor->lastError().isEmpty()
                ? QStringLiteral("This PDF has no printable pages.")
                : QStringLiteral("Could not read the PDF pages:\n\n") + m_editor->lastError());
        return;
    }

    QPrinter printer;
    printer.setResolution(300);
    QPrintDialog dialog(&printer, this);
    dialog.setWindowTitle("Print PDF");
    dialog.setMinMax(1, pageCount);
    dialog.setPrintRange(QAbstractPrintDialog::AllPages);
    if (dialog.exec() != QDialog::Accepted)
        return;

    int firstPage = 0;
    int lastPage = pageCount - 1;
    if (printer.printRange() == QPrinter::PageRange) {
        firstPage = qBound(0, printer.fromPage() - 1, pageCount - 1);
        lastPage = qBound(firstPage, printer.toPage() - 1, pageCount - 1);
    }

    EditOperationGuard operation(this);
    MuPdfPageProvider renderer;
    QString error;
    if (!renderer.open({m_editor->filePath(), m_password}, &error)) {
        QMessageBox::warning(this, "Print failed",
                             "Could not open the current PDF for printing:\n\n" + error);
        return;
    }

    const QRect printable = printer.pageLayout().paintRectPixels(printer.resolution());
    if (printable.isEmpty()) {
        QMessageBox::warning(this, "Print failed",
                             "The selected printer has no printable page area.");
        return;
    }

    QString failure;
    QPainter painter;
    if (!painter.begin(&printer)) {
        QMessageBox::warning(this, "Print failed",
                             "Could not start printing to the selected printer.");
        return;
    }

    for (int page = firstPage; page <= lastPage; ++page) {
        if (page > firstPage && !printer.newPage()) {
            failure = "The printer could not start the next page.";
            break;
        }

        QString renderError;
        const QImage image = renderer.renderPage(page, printable.size(), &renderError);
        if (image.isNull()) {
            failure = QString("Could not render page %1:\n\n%2")
                          .arg(page + 1)
                          .arg(renderError.isEmpty()
                                   ? QStringLiteral("Unknown rendering error.")
                                   : renderError);
            break;
        }

        QRect target(QPoint(), image.size());
        target.moveCenter(printable.center());
        painter.drawImage(target, image);
    }
    if (!painter.end() && failure.isEmpty())
        failure = "The printer could not finish the document.";

    if (!failure.isEmpty())
        QMessageBox::warning(this, "Print failed", failure);
    else
        statusBar()->showMessage("Sent the PDF to the printer.", 5000);
}
