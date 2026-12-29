#pragma once

#include "common/types.h"
#include <QAbstractScrollArea>

namespace pottery {
class GanttWidget final : public QAbstractScrollArea {
public:
    explicit GanttWidget(QWidget *parent = nullptr);
    void setEvents(std::vector<EventRecord> events, const RuntimeSnapshot &snap,
                   bool truncated = false);
    void zoom(double factor, double anchor = -1);
    void fit();

protected:
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void wheelEvent(QWheelEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void scrollContentsBy(int, int) override;

private:
    struct Segment {
        int64_t begin, end;
        int kind;
        bool partial;
    };
    struct Lane {
        QString name;
        std::vector<Segment> spans;
    };
    std::vector<Lane> lanes_;
    double endUs_ = 1, magnification_ = 1;
    QPoint dragOrigin_;
    int scrollOrigin_ = 0;
    bool dragging_ = false;

    double plotWidth() const;
    double scale() const;
    void updateRange();
};
} // namespace pottery
