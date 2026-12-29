#pragma once

#include "common/types.h"
#include <QWidget>
#include <optional>

namespace pottery {
class PipelineWidget final : public QWidget {
public:
    explicit PipelineWidget(QWidget *parent = nullptr);
    void preview(const SimConfig &cfg);
    void setSnapshot(const RuntimeSnapshot &snap);
    void setSummary(const SimSummary &summary, bool incompleteTrace);
    static QPixmap logo();

protected:
    void paintEvent(QPaintEvent *) override;

private:
    RuntimeSnapshot snap_;
    std::optional<SimSummary> summary_;
    QString name_;
    int batch_ = 0, duration_ = 0, sceneHeight_ = 0;
    bool incomplete_ = false;

    void drawScene(QPainter &p);
    void drawMetrics(QPainter &p, int y);
    void drawSummary(QPainter &p, int y);
};
} // namespace pottery
