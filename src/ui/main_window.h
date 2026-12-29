#pragma once

#include "common/i_storage.h"
#include "common/i_sync_engine.h"
#include <QMainWindow>
#include <optional>

class QTimer;
class QPushButton;
class QTableWidget;
class QTabWidget;
class QComboBox;
class QLineEdit;
class QLabel;

namespace pottery {
class ConfigPanel;
class PipelineWidget;
class GanttWidget;
class ChartWidget;

class MainWindow final : public QMainWindow {
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

private:
    ConfigPanel *settings_;
    QTabWidget *tabs_;
    PipelineWidget *pipeline_;
    GanttWidget *gantt_;
    ChartWidget *charts_;
    QTimer *timer_;
    QPushButton *start_, *pause_, *stop_, *save_, *load_, *rerun_, *remove_, *export_;
    QLabel *traceInfo_, *recordCount_, *status_;
    QTableWidget *history_;
    QLineEdit *keyword_;
    QComboBox *mode_;

    std::unique_ptr<ISyncEngine> engine_;
    std::unique_ptr<IStorage> storage_;
    std::optional<ExperimentRecord> result_;
    std::vector<ExperimentRecord> shown_;
    SimConfig activeConfig_;
    bool paused_ = false;

    QWidget *buildSidebar();
    QWidget *buildGantt();
    QWidget *buildHistory();
    void setRunning(bool running);
    void updateActions();
    void startExperiment();
    void poll();
    void saveResult();
    void reloadHistory();
    void filterHistory();
    void displayHistory();
    void loadSelected(bool rerun);
    void removeSelected();
    void exportRecords();
    void warn(const QString &title, const std::string &error);
};
} // namespace pottery
