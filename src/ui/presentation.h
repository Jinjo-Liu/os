#pragma once

#include "common/types.h"
#include <QPainter>
#include <QStringList>
#include <QTableWidget>
#include <QHeaderView>

namespace pottery::ui {
inline const QColor ink("#233b42"), muted("#60757b"), line("#dfe7e6"),
    teal("#10796e"), blue("#367ac1"), clay("#bb5838"), amber("#bb761c");

inline QStringList modes() {
    return {"Windows 最少信号量", "AND 型信号量集", "管程", "无锁环形队列"};
}
inline QString str(const std::string &s) { return QString::fromStdString(s); }
inline QString num(double n, int precision = 2) { return QString::number(n, 'f', precision); }
inline QString percent(double n) { return num(100 * n, 1) + "%"; }
inline QString workerName(uint32_t uid, WorkerRole role) {
    const int i = int(role);
    return QString(QChar('A' + i)) + QString::number(int(uid) - 100 * i);
}
inline void label(QPainter &p, QRectF r, const QString &text, int size = 13,
                  QColor color = ink, bool bold = false, int align = Qt::AlignCenter) {
    auto f = p.font();
    f.setPixelSize(size);
    f.setBold(bold);
    p.setFont(f);
    p.setPen(color);
    p.drawText(r, align, p.fontMetrics().elidedText(text, Qt::ElideRight, int(r.width())));
}
inline void box(QPainter &p, QRectF r, QColor color, qreal radius = 8,
                QColor border = Qt::transparent) {
    p.setPen(border);
    p.setBrush(color);
    p.drawRoundedRect(r, radius, radius);
}
inline QTableWidget *table(const QStringList &headers) {
    auto t = new QTableWidget(0, headers.size());
    t->setHorizontalHeaderLabels(headers);
    t->verticalHeader()->hide();
    t->verticalHeader()->setDefaultSectionSize(38);
    t->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    t->horizontalHeader()->setStretchLastSection(true);
    t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    t->setSelectionBehavior(QAbstractItemView::SelectRows);
    t->setSelectionMode(QAbstractItemView::SingleSelection);
    t->setShowGrid(false);
    t->setAlternatingRowColors(true);
    t->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    return t;
}
inline void fillRow(QTableWidget *table, int row, const QStringList &cells) {
    for (int i = 0; i < cells.size(); ++i) {
        auto item = new QTableWidgetItem(cells[i]);
        item->setToolTip(cells[i]);
        item->setTextAlignment(Qt::AlignCenter);
        table->setItem(row, i, item);
    }
}
} // namespace pottery::ui
