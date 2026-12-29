#include "chart_widget.h"
#include "presentation.h"
#include <QComboBox>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <cmath>
#include <set>

namespace pottery {
using namespace ui;
namespace {
const QStringList metrics = {"吞吐率（件/秒）","平均延迟（毫秒）","窑空闲率（%）","阻塞次数（次）","Jain 公平指数"};
double value(const SimSummary &s, int metric, int group) {
    switch (metric) {
    case 0: return s.throughput_per_sec;
    case 1: return s.avg_item_latency_ms;
    case 2: return 100*s.kiln_idle_ratio;
    case 3: return s.total_block_events;
    default: return group ? s.jain_fairness_b : s.jain_fairness_a;
    }
}
}

class ComparisonPlot final : public QWidget {
public:
    struct Point { QString label; double a, b; };
    std::vector<Point> points;
    int metric = 0;
    bool lines = false;
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(),Qt::white);
        p.setRenderHint(QPainter::Antialiasing);
        if (points.empty()) {
            label(p,rect(),"请在下方勾选实验记录",15,muted);
            return;
        }
        const bool paired = metric == 4;
        double high = paired ? 1 : metric == 2 ? 100 : 0;
        if (!high) {
            for (const auto &v : points) high = std::max(high,v.a);
            high = high > 0 ? high * 1.12 : 1;
            const double unit = std::pow(10.,std::floor(std::log10(high))-1);
            high = std::ceil(high/unit)*unit;
            if (metric == 3) high = std::ceil(high/4)*4;
        }
        label(p,{18,10,245,28},metrics[metric],15,ink,true,Qt::AlignLeft | Qt::AlignVCenter);
        if (paired) {
            label(p,{270,10,100,28},"●  A 塑形",13,teal,true);
            label(p,{375,10,100,28},"●  B 精修",13,clay,true);
        }
        const double widthPer = (width()-108.)/points.size(), bottom = height()-52;
        auto y = [&](double v) { return bottom - (bottom-64)*v/high; };
        for (int i=0; i<=4; ++i) {
            const double tick = high*i/4;
            p.setPen(line);
            p.drawLine(QPointF(82,y(tick)),QPointF(width()-24,y(tick)));
            label(p,{2,y(tick)-12,70,24},QString::number(tick,'g',5),12,muted,false,
                  Qt::AlignRight | Qt::AlignVCenter);
        }
        for (int series=0; series<=(paired ? 1 : 0); ++series) {
            QColor color = series ? clay : teal;
            QPointF previous;
            for (int i=0; i<int(points.size()); ++i) {
                const auto &v = points[i];
                const double mid = 82+(i+.5)*widthPer;
                const double val = series ? v.b : v.a;
                const double dx = paired ? (series ? 30 : -30) : 0;
                const double x = lines ? mid : mid+dx;
                const double bw = paired ? 46 : std::min(78.,widthPer*.52);
                if (lines) {
                    p.setPen(QPen(color,2.5));
                    if (i) p.drawLine(previous,QPointF(x,y(val)));
                    previous = {x,y(val)};
                    p.setBrush(Qt::white);
                    p.drawEllipse(previous,4,4);
                } else if (val > 0) {
                    box(p,{x-bw/2,y(val),bw,bottom-y(val)},color,3);
                }
                const int digits = paired ? 4 : metric == 3 ? 0 : 2;
                label(p,{mid+dx-(paired?30:66),y(val)-26,paired?60.:132.,22},num(val,digits),12,color,true);
                if (!series)
                    label(p,{mid-widthPer/2+3,bottom+9,widthPer-6,28},v.label,12,ink);
            }
        }
    }
};

ChartWidget::ChartWidget(QWidget *parent) : QWidget(parent) {
    auto layout = new QVBoxLayout(this);
    auto toolbar = new QHBoxLayout;
    metric_ = new QComboBox;
    metric_->addItems(metrics);
    style_ = new QComboBox;
    style_->addItems({"柱状图","折线图"});
    count_ = new QLabel;
    toolbar->addWidget(new QLabel("对比指标"));
    toolbar->addWidget(metric_);
    toolbar->addWidget(style_);
    toolbar->addStretch();
    toolbar->addWidget(count_);
    layout->addLayout(toolbar);
    auto area = new QScrollArea;
    area->setWidgetResizable(true);
    area->setMinimumHeight(265);
    plot_ = new ComparisonPlot;
    area->setWidget(plot_);
    layout->addWidget(area,3);
    table_ = table({"选择","实验名称","同步方案","件/秒","延迟 ms","窑空闲率","阻塞次数","公平 A","公平 B","记录时间"});
    auto actions = new QHBoxLayout;
    actions->addWidget(new QLabel("勾选历史实验即可更新图表"));
    actions->addStretch();
    for (bool check : {true,false}) {
        auto button = new QPushButton(check ? "全选" : "清空选择");
        actions->addWidget(button);
        connect(button,&QPushButton::clicked,this,[this,check] {
            QSignalBlocker block(table_);
            for (int i=0; i<table_->rowCount(); ++i)
                table_->item(i,0)->setCheckState(check ? Qt::Checked : Qt::Unchecked);
            refresh();
        });
    }
    layout->addLayout(actions);
    layout->addWidget(table_,2);
    connect(metric_,&QComboBox::currentIndexChanged,this,&ChartWidget::refresh);
    connect(style_,&QComboBox::currentIndexChanged,this,&ChartWidget::refresh);
    connect(table_,&QTableWidget::itemChanged,this,&ChartWidget::refresh);
}
void ChartWidget::setRecords(const std::vector<ExperimentRecord> &records) {
    QSignalBlocker block(table_);
    std::set<std::string> checked, known;
    for (int i=0; i<table_->rowCount(); ++i) {
        known.insert(records_[i].record_id);
        if (table_->item(i,0)->checkState()==Qt::Checked) checked.insert(records_[i].record_id);
    }
    records_ = records;
    table_->setRowCount(int(records_.size()));
    for (int i=0; i<table_->rowCount(); ++i) {
        const auto &r = records_[i];
        const auto &s = r.summary;
        fillRow(table_,i,{QString::number(i+1),str(r.config.experiment_name),modes().value(int(r.config.sync_mode)),
                          num(s.throughput_per_sec),num(s.avg_item_latency_ms),percent(s.kiln_idle_ratio),
                          QString::number(s.total_block_events),num(s.jain_fairness_a,4),num(s.jain_fairness_b,4),str(r.created_at)});
        bool selected = checked.count(r.record_id) || (!known.count(r.record_id) && i<4);
        table_->item(i,0)->setCheckState(selected ? Qt::Checked : Qt::Unchecked);
    }
    refresh();
}
void ChartWidget::refresh() {
    plot_->points.clear();
    plot_->metric = metric_->currentIndex();
    plot_->lines = style_->currentIndex()==1;
    for (int i=0; i<table_->rowCount(); ++i) {
        if (table_->item(i,0)->checkState()!=Qt::Checked) continue;
        const auto &r = records_[i];
        plot_->points.push_back({QString::number(i+1)+" · "+str(r.config.experiment_name),
            value(r.summary,plot_->metric,0),value(r.summary,plot_->metric,1)});
    }
    plot_->setMinimumWidth(110+int(plot_->points.size())*148);
    count_->setText(QString("已选 %1 / %2 条").arg(plot_->points.size()).arg(records_.size()));
    plot_->update();
}
} // namespace pottery
