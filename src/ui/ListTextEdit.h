#pragma once

#include <QPainter>
#include <QScrollBar>
#include <QTextEdit>

#include "reconstruction/ListFormat.h"

class ListTextEdit : public QTextEdit
{
public:
    using QTextEdit::QTextEdit;

protected:
    void paintEvent(QPaintEvent *event) override
    {
        QTextEdit::paintEvent(event);

        QPainter painter(viewport());
        painter.translate(-horizontalScrollBar()->value(), -verticalScrollBar()->value());
        ListFormat::paintMarkers(&painter, document());
    }
};