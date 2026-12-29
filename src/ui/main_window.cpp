#include "main_window.h"
#include "chart_widget.h"
#include "gantt_widget.h"
#include "pipeline_widget.h"
#include "presentation.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QLineEdit>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <type_traits>

namespace pottery {
using namespace ui;
namespace {
QPushButton *button(QString text, const QString &style = {}) {
    auto b = new QPushButton(text);
    b->setObjectName(style);
    b->setCursor(Qt::PointingHandCursor);
    return b;
}
QLabel *caption(QString text, const QString &style = "hint") {
    auto l = new QLabel(text);
    l->setObjectName(style);
    l->setTextFormat(Qt::PlainText);
    return l;
}
QComboBox *combo(const QStringList &names) {
    auto box = new QComboBox;
    box->addItems(names);
    return box;
}
template<class T>
T *spin(const QString &id, double maximum, int decimals = 0) {
    auto box = new T;
    box->setObjectName(id);
    if constexpr (std::is_same_v<T,QDoubleSpinBox>) box->setDecimals(decimals);
    box->setRange(0,maximum);
    box->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
    box->setButtonSymbols(QAbstractSpinBox::NoButtons);
    box->setAlignment(Qt::AlignCenter);
    box->setGroupSeparatorShown(false);
    return box;
}
} // namespace

class ConfigPanel final : public QWidget {
    QLineEdit *name_, *notes_;
    QSpinBox *m_, *n_, *k_, *a_, *b_, *c_, *duration_;
    QDoubleSpinBox *ta_, *tb_, *tc_, *timeout_, *aging_, *low_, *high_, *seed_, *limit_;
    QComboBox *sync_, *knife_, *kiln_;
    QCheckBox *random_, *trace_;
public:
    ConfigPanel() {
        setObjectName("settings");
        auto column = new QVBoxLayout(this);
        column->setContentsMargins(17,0,17,10);
        column->setSpacing(7);
        column->addWidget(caption("实验参数","section"));
        name_ = new QLineEdit;
        name_->setObjectName("experimentName");
        name_->setPlaceholderText("实验名称");
        column->addWidget(name_);
        auto grid = new QGridLayout;
        grid->setSpacing(6);
        auto field = [&](int row, int col, QString title, QWidget *input) {
            grid->addWidget(caption(title),row*2,col,Qt::AlignCenter);
            grid->addWidget(input,row*2+1,col);
            grid->setColumnStretch(col,1);
        };
        field(0,0,"容量 m",m_=spin<QSpinBox>("m",1000000));
        field(0,1,"容量 n",n_=spin<QSpinBox>("n",1000000));
        field(0,2,"每窑 k",k_=spin<QSpinBox>("k",1000000));
        m_->setToolTip("Buffer1 容量");
        n_->setToolTip("Buffer2 容量，不能小于每窑件数 k");
        // 冻结接口将 A、B、C 的 UID 分别从 0、100、200 开始编号。
        field(1,0,"A 人数",a_=spin<QSpinBox>("numA",100));
        field(1,1,"B 人数",b_=spin<QSpinBox>("numB",100));
        field(1,2,"C 人数",c_=spin<QSpinBox>("numC",100));
        field(2,0,"塑形 ms",ta_=spin<QDoubleSpinBox>("timeA",1e7,2));
        field(2,1,"精修 ms",tb_=spin<QDoubleSpinBox>("timeB",1e7,2));
        field(2,2,"烧窑 ms",tc_=spin<QDoubleSpinBox>("timeC",1e7,2));
        column->addLayout(grid);
        auto run = new QHBoxLayout;
        random_ = new QCheckBox("随机间隔");
        random_->setToolTip("操作耗时在平均值的 0.5 至 1.5 倍之间均匀变化");
        run->addWidget(random_,1);
        run->addWidget(new QLabel("时长（秒）"));
        duration_ = spin<QSpinBox>("duration",999999);
        duration_->setSpecialValueText("手动");
        duration_->setToolTip("填 0 表示手动停止");
        duration_->setSizePolicy(QSizePolicy::Fixed,QSizePolicy::Fixed);
        duration_->setFixedWidth(76);
        run->addWidget(duration_);
        column->addLayout(run);
        column->addWidget(caption("同步与调度","section"));
        sync_ = combo(modes());
        knife_ = combo({"系统默认","反压防饥饿"});
        kiln_ = combo({"固定批次","超时入窑","动态调整 k"});
        auto form = new QFormLayout;
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        form->setSpacing(7);
        form->addRow("同步方案",sync_);
        form->addRow("泥塑刀",knife_);
        form->addRow("烧窑策略",kiln_);
        form->addRow("超时 ms",timeout_=spin<QDoubleSpinBox>("timeout",1e8,2));
        form->addRow("老化 ms",aging_=spin<QDoubleSpinBox>("aging",1e8,2));
        column->addLayout(form);
        connect(knife_,&QComboBox::currentIndexChanged,this,[this](int i){ aging_->setEnabled(i==1); });
        connect(kiln_,&QComboBox::currentIndexChanged,this,[this](int i){ timeout_->setEnabled(i==1); });

        auto more = button("更多参数与备注  ＋");
        more->setCheckable(true);
        column->addWidget(more);
        auto advanced = new QWidget;
        auto extra = new QFormLayout(advanced);
        extra->setContentsMargins(0,0,0,0);
        extra->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        extra->addRow("随机种子",seed_=spin<QDoubleSpinBox>("seed",UINT32_MAX));
        extra->addRow("B2 低水位",low_=spin<QDoubleSpinBox>("low",1,4));
        extra->addRow("B2 高水位",high_=spin<QDoubleSpinBox>("high",1,4));
        trace_ = new QCheckBox("记录线程事件");
        extra->addRow(trace_);
        extra->addRow("事件上限",limit_=spin<QDoubleSpinBox>("limit",UINT32_MAX));
        extra->addRow("实验备注",notes_=new QLineEdit);
        column->addWidget(advanced);
        advanced->hide();
        connect(trace_,&QCheckBox::toggled,limit_,&QWidget::setEnabled);
        connect(more,&QPushButton::toggled,this,[=](bool open) {
            advanced->setVisible(open);
            more->setText(open ? "收起更多参数  －" : "更多参数与备注  ＋");
        });
        column->addStretch();
        setConfig(SimConfig{});
    }

    void setConfig(const SimConfig &c, const std::string &notes = {}) {
        name_->setText(str(c.experiment_name));
        notes_->setText(str(notes));
        m_->setValue(c.buffer1_cap);
        n_->setValue(c.buffer2_cap);
        k_->setValue(c.kiln_batch_k);
        a_->setValue(c.num_a);
        b_->setValue(c.num_b);
        c_->setValue(c.num_c);
        ta_->setValue(c.time_a_ms);
        tb_->setValue(c.time_b_ms);
        tc_->setValue(c.time_c_ms);
        duration_->setValue(c.duration_sec);
        random_->setChecked(c.random_interval);
        sync_->setCurrentIndex(int(c.sync_mode));
        knife_->setCurrentIndex(int(c.knife_policy));
        kiln_->setCurrentIndex(int(c.kiln_policy));
        timeout_->setEnabled(c.kiln_policy==KilnPolicy::TimeoutBatch);
        aging_->setEnabled(c.knife_policy==KnifePolicy::BackpressureAging);
        timeout_->setValue(c.kiln_timeout_ms);
        aging_->setValue(c.aging_threshold_ms);
        low_->setValue(c.b2_low_ratio);
        high_->setValue(c.b2_high_ratio);
        seed_->setValue(c.random_seed);
        trace_->setChecked(c.enable_trace);
        limit_->setValue(c.max_trace_events);
    }
    std::string notes() const { return notes_->text().toStdString(); }
    SimConfig config() const {
        SimConfig c;
        if (!name_->text().trimmed().isEmpty()) c.experiment_name = name_->text().trimmed().toStdString();
        c.buffer1_cap = m_->value();
        c.buffer2_cap = n_->value();
        c.kiln_batch_k = k_->value();
        c.num_a = a_->value();
        c.num_b = b_->value();
        c.num_c = c_->value();
        c.time_a_ms = ta_->value();
        c.time_b_ms = tb_->value();
        c.time_c_ms = tc_->value();
        c.duration_sec = duration_->value();
        c.random_interval = random_->isChecked();
        c.random_seed = uint32_t(seed_->value());
        c.sync_mode = SyncMode(sync_->currentIndex());
        c.knife_policy = KnifePolicy(knife_->currentIndex());
        c.kiln_policy = KilnPolicy(kiln_->currentIndex());
        c.kiln_timeout_ms = timeout_->value();
        c.aging_threshold_ms = aging_->value();
        c.b2_low_ratio = low_->value();
        c.b2_high_ratio = high_->value();
        c.enable_trace = trace_->isChecked();
        c.max_trace_events = uint32_t(limit_->value());
        return c;
    }
};

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent), storage_(createStorage()) {
    setWindowTitle("制陶仿真实验室 · 多道程序缓冲区协同操作与调度分析");
    setWindowIcon(QIcon(PipelineWidget::logo()));
    auto root = new QWidget;
    setCentralWidget(root);
    auto row = new QHBoxLayout(root);
    row->setContentsMargins(0,0,0,0);
    row->setSpacing(0);
    timer_ = new QTimer(this);
    timer_->setTimerType(Qt::PreciseTimer);
    timer_->setInterval(40);
    connect(timer_,&QTimer::timeout,this,&MainWindow::poll);
    tabs_ = new QTabWidget;
    tabs_->setDocumentMode(true);
    tabs_->tabBar()->setExpanding(true);
    row->addWidget(buildSidebar());
    row->addWidget(tabs_,1);
    auto monitor = new QWidget;
    auto layout = new QVBoxLayout(monitor);
    layout->setContentsMargins(16,15,16,8);
    auto area = new QScrollArea;
    area->setWidgetResizable(true);
    area->viewport()->setAutoFillBackground(false);
    pipeline_ = new PipelineWidget;
    area->setWidget(pipeline_);
    pipeline_->setAutoFillBackground(false);
    layout->addWidget(area);
    pipeline_->preview(settings_->config());
    tabs_->addTab(monitor,"实时流水线");
    tabs_->addTab(buildGantt(),"线程甘特图");
    tabs_->addTab(charts_=new ChartWidget,"实验对比");
    tabs_->addTab(buildHistory(),"历史记录");
    setRunning(false);
    reloadHistory();
    const auto available = screen()->availableGeometry().size();
    resize(QSize(1360,864).boundedTo(available-QSize(32,70)));
}
MainWindow::~MainWindow() {
    timer_->stop();
    if (engine_) engine_->stop();
}

QWidget *MainWindow::buildSidebar() {
    auto panel = new QWidget;
    panel->setObjectName("sidebar");
    panel->setFixedWidth(326);
    auto col = new QVBoxLayout(panel);
    col->setContentsMargins(0,14,1,14);
    auto heading = new QHBoxLayout;
    heading->setContentsMargins(17,0,8,4);
    auto icon = new QLabel;
    icon->setPixmap(PipelineWidget::logo());
    heading->addWidget(icon);
    auto stack = new QVBoxLayout;
    stack->setSpacing(2);
    stack->addWidget(caption("制陶仿真实验室","brand"));
#ifdef POTTERY_MOCK
    stack->addWidget(caption("离线演示  ·  记录仅在本次会话保留"));
#else
    stack->addWidget(caption("缓冲区协同操作与调度分析"));
#endif
    heading->addLayout(stack,1);
    col->addLayout(heading);
    auto area = new QScrollArea;
    area->setWidgetResizable(true);
    area->setObjectName("parameters");
    settings_ = new ConfigPanel;
    area->setWidget(settings_);
    col->addWidget(area,1);
    auto controls = new QVBoxLayout;
    controls->setContentsMargins(16,0,16,0);
    status_ = caption("准备就绪");
    status_->setWordWrap(true);
    controls->addWidget(status_);
    auto run = new QHBoxLayout;
    run->addWidget(start_=button("开始","primary"),4);
    run->addWidget(pause_=button("暂停"),3);
    run->addWidget(stop_=button("停止","danger"),3);
    controls->addLayout(run);
    auto records = new QHBoxLayout;
    records->addWidget(save_=button("保存本次结果"));
    auto history = button("加载历史实验");
    records->addWidget(history);
    controls->addLayout(records);
    col->addLayout(controls);
    connect(start_,&QPushButton::clicked,this,&MainWindow::startExperiment);
    connect(pause_,&QPushButton::clicked,this,[this] {
        if (paused_) engine_->resume();
        else engine_->pause();
        paused_ = !paused_;
        pause_->setText(paused_ ? "继续" : "暂停");
        status_->setText(paused_ ? "仿真已暂停" : "仿真运行中");
    });
    connect(stop_,&QPushButton::clicked,this,[this] {
        stop_->setEnabled(false);
        pause_->setEnabled(false);
        engine_->stop(); // 下一次定时轮询统一处理手动和定时结束
    });
    connect(save_,&QPushButton::clicked,this,&MainWindow::saveResult);
    connect(history,&QPushButton::clicked,this,[this] {
        reloadHistory();
        tabs_->setCurrentIndex(3);
    });
    return panel;
}

QWidget *MainWindow::buildGantt() {
    auto page = new QWidget;
    auto col = new QVBoxLayout(page);
    auto row = new QHBoxLayout;
    auto plus = button("放大");
    auto minus = button("缩小");
    auto fit = button("显示全程");
    row->addWidget(caption("滚轮缩放，按住左键平移，悬停查看微秒时间"));
    row->addStretch();
    row->addWidget(minus);
    row->addWidget(plus);
    row->addWidget(fit);
    col->addLayout(row);
    col->addWidget(gantt_=new GanttWidget,1);
    col->addWidget(traceInfo_=caption("等待实验结束"));
    connect(plus,&QPushButton::clicked,this,[this]{ gantt_->zoom(1.5); });
    connect(minus,&QPushButton::clicked,this,[this]{ gantt_->zoom(1/1.5); });
    connect(fit,&QPushButton::clicked,gantt_,&GanttWidget::fit);
    return page;
}

QWidget *MainWindow::buildHistory() {
    auto page = new QWidget;
    auto col = new QVBoxLayout(page);
    auto filters = new QHBoxLayout;
    keyword_ = new QLineEdit;
    keyword_->setClearButtonEnabled(true);
    keyword_->setPlaceholderText("搜索实验名称或备注");
    filters->addWidget(keyword_,1);
    mode_ = combo(QStringList{"全部同步方案"} + modes());
    filters->addWidget(mode_);
    auto reload = button("刷新");
    filters->addWidget(reload);
    col->addLayout(filters);
    history_ = table({"实验名称","记录时间","同步方案","m / n / k","时长 s","成品","件/秒",
                      "延迟 ms","窑空闲率","阻塞次数","公平 A","公平 B","备注"});
    col->addWidget(history_,1);
    auto actions = new QHBoxLayout;
    actions->addWidget(recordCount_=caption(""));
    actions->addStretch();
    actions->addWidget(load_=button("载入参数"));
    actions->addWidget(rerun_=button("载入并重新运行","primary"));
    actions->addWidget(remove_=button("删除记录","danger"));
    actions->addWidget(export_=button("导出 CSV"));
    export_->setToolTip("导出当前筛选出的全部记录");
    col->addLayout(actions);
    connect(keyword_,&QLineEdit::textChanged,this,&MainWindow::filterHistory);
    connect(mode_,&QComboBox::currentIndexChanged,this,&MainWindow::filterHistory);
    connect(reload,&QPushButton::clicked,this,&MainWindow::reloadHistory);
    connect(history_,&QTableWidget::itemSelectionChanged,this,&MainWindow::updateActions);
    connect(history_,&QTableWidget::cellDoubleClicked,this,[this]{ loadSelected(false); });
    connect(load_,&QPushButton::clicked,this,[this]{ loadSelected(false); });
    connect(rerun_,&QPushButton::clicked,this,[this]{ loadSelected(true); });
    connect(remove_,&QPushButton::clicked,this,&MainWindow::removeSelected);
    connect(export_,&QPushButton::clicked,this,&MainWindow::exportRecords);
    return page;
}

void MainWindow::warn(const QString &title, const std::string &error) {
    QMessageBox::warning(this,title,error.empty() ? QString("操作失败，请检查配置") : str(error));
}
void MainWindow::setRunning(bool running) {
    settings_->setEnabled(!running);
    start_->setEnabled(!running);
    pause_->setEnabled(running);
    pause_->setText("暂停");
    paused_ = false;
    stop_->setEnabled(running);
    save_->setEnabled(!running && result_.has_value());
    updateActions();
}
void MainWindow::updateActions() {
    bool selected = history_->currentRow() >= 0 && !history_->selectedItems().empty();
    load_->setEnabled(selected && !timer_->isActive());
    rerun_->setEnabled(load_->isEnabled());
    remove_->setEnabled(selected);
    export_->setEnabled(!shown_.empty());
}
void MainWindow::startExperiment() {
    if (timer_->isActive()) return;
    auto cfg = settings_->config();
    std::string error;
    if (!cfg.validate(error)) return warn("参数校验失败",error);
    if (cfg.knife_policy == KnifePolicy::BackpressureAging && cfg.b2_low_ratio >= cfg.b2_high_ratio)
        return warn("参数校验失败","Buffer2 低水位必须小于高水位");
    auto engine = createSyncEngine(cfg.sync_mode);
    if (!engine || !engine->start(cfg,error)) return warn("启动失败",error);
    engine_ = std::move(engine);
    activeConfig_ = cfg;
    result_.reset();
    tabs_->setCurrentIndex(0);
    pipeline_->preview(cfg);
    gantt_->setEvents({},{});
    traceInfo_->setText(cfg.enable_trace ? "正在记录事件，实验结束后绘制" : "本次实验未开启事件记录");
    status_->setText("仿真运行中");
    timer_->start();
    setRunning(true);
}
void MainWindow::poll() {
    // 只有此处读取快照。计时器与所有控件同属 GUI 线程。
    const auto snap = engine_->getSnapshot();
    pipeline_->setSnapshot(snap);
    if (engine_->isRunning() || snap.is_running) return;
    timer_->stop();
    const auto &recorder = engine_->getRecorder();
    auto events = recorder.copyEvents();
    const bool truncated = events.size() >= activeConfig_.max_trace_events;
    const bool incomplete = !activeConfig_.enable_trace || truncated || events.empty();
    QString message = QString("共 %1 条事件").arg(events.size());
    if (!activeConfig_.enable_trace) message += "  ·  未开启事件记录";
    else if (truncated) message += "  ·  已达到事件上限，仅显示已记录的时段";
    traceInfo_->setText(message);
    gantt_->setEvents(std::move(events),snap,truncated);
    result_.emplace();
    result_->config = activeConfig_;
    result_->notes = settings_->notes();
    result_->summary = computeSummary(activeConfig_,snap,recorder);
    pipeline_->setSummary(result_->summary,incomplete);
    status_->setText("实验已结束，可保存本次结果");
    setRunning(false);
}
void MainWindow::saveResult() {
    if (!result_) return;
    std::string error;
    if (!storage_->saveRecord(*result_,error)) return warn("保存失败",error);
    save_->setEnabled(false);
    status_->setText("已保存至历史记录");
    reloadHistory();
}

void MainWindow::reloadHistory() {
    std::string error;
    auto all = storage_->loadAllRecords(error);
    if (!error.empty()) return warn("读取历史失败",error);
    charts_->setRecords(all);
    if (!keyword_->text().trimmed().isEmpty() || mode_->currentIndex()!=0) {
        filterHistory();
        return;
    }
    shown_ = std::move(all);
    displayHistory();
}
void MainWindow::filterHistory() {
    shown_ = storage_->queryRecords(keyword_->text().trimmed().toStdString(),mode_->currentIndex()-1);
    displayHistory();
}
void MainWindow::displayHistory() {
    QSignalBlocker block(history_);
    history_->clearSelection();
    history_->setRowCount(int(shown_.size()));
    for (int i=0; i<history_->rowCount(); ++i) {
        const auto &r = shown_[i];
        const auto &s = r.summary;
        const auto &c = r.config;
        fillRow(history_,i,{str(c.experiment_name),str(r.created_at),modes().value(int(c.sync_mode)),
            QString("%1 / %2 / %3").arg(c.buffer1_cap).arg(c.buffer2_cap).arg(c.kiln_batch_k),
            num(s.total_duration_sec),QString::number(s.finished_items),num(s.throughput_per_sec),
            num(s.avg_item_latency_ms),percent(s.kiln_idle_ratio),QString::number(s.total_block_events),
            num(s.jain_fairness_a,4),num(s.jain_fairness_b,4),str(r.notes)});
    }
    if (!shown_.empty()) history_->selectRow(0);
    recordCount_->setText(shown_.empty() ? "没有匹配的实验" : QString("共 %1 条记录").arg(shown_.size()));
    updateActions();
}
void MainWindow::loadSelected(bool rerun) {
    if (!load_->isEnabled()) return;
    const auto &r = shown_.at(history_->currentRow());
    settings_->setConfig(r.config,r.notes);
    tabs_->setCurrentIndex(0);
    if (rerun) return startExperiment();
    status_->setText("已载入参数，点击开始运行");
    if (!result_) pipeline_->preview(settings_->config());
}
void MainWindow::removeSelected() {
    if (!remove_->isEnabled()) return;
    const auto &r = shown_.at(history_->currentRow());
    if (QMessageBox::question(this,"删除记录",QString("确定删除「%1」的实验记录吗？").arg(str(r.config.experiment_name)),
        QMessageBox::Yes | QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes) return;
    std::string error;
    if (!storage_->deleteRecord(r.record_id,error)) return warn("删除失败",error);
    reloadHistory();
}
void MainWindow::exportRecords() {
    auto path = QFileDialog::getSaveFileName(this,"导出当前筛选结果","制陶实验.csv","CSV 文件 (*.csv)");
    if (path.isEmpty()) return;
    if (!path.endsWith(".csv",Qt::CaseInsensitive)) path += ".csv";
    std::string error;
    if (!storage_->exportCsv(shown_,path.toStdString(),error)) return warn("导出失败",error);
    QMessageBox::information(this,"导出成功",QString("已导出 %1 条记录至\n%2").arg(shown_.size()).arg(path));
}
} // namespace pottery
