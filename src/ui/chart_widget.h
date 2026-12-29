#pragma once

#include "common/types.h"
#include <QWidget>

class QTableWidget;
class QComboBox;
class QLabel;

namespace pottery {
class ComparisonPlot;
class ChartWidget final : public QWidget {
public:
    explicit ChartWidget(QWidget *parent = nullptr);
    void setRecords(const std::vector<ExperimentRecord> &records);

private:
    QTableWidget *table_;
    QComboBox *metric_, *style_;
    QLabel *count_;
    ComparisonPlot *plot_;
    std::vector<ExperimentRecord> records_;
    void refresh();
};
} // namespace pottery
