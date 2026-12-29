#include "pipeline_widget.h"
#include "presentation.h"

#include <QPainterPath>
#include <algorithm>
#include <cmath>

namespace pottery {
namespace {
using namespace ui;
constexpr auto left = Qt::AlignLeft | Qt::AlignVCenter;

void stroke(QPainter &p, QPointF a, QPointF b, QColor color, double thickness = 2) {
    p.setPen(QPen(color, thickness, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(a, b);
}

// 陶坯、釉纹与转盘分层绘制，转动时只有釉纹随相位移动。
void vase(QPainter &p, double x, double y, double scale, bool glazed, double phase = 0) {
    p.save();
    p.translate(x, y);
    p.scale(scale, scale);
    QColor dark = glazed ? QColor("#186b67") : QColor("#a7472b");
    QColor light = glazed ? QColor("#6fc6b7") : QColor("#eeaa74");
    QPainterPath body;
    body.moveTo(-12, -23);
    body.cubicTo(-8, -9, -26, -11, -24, 5);
    body.quadTo(-23, 16, -13, 22);
    body.lineTo(13, 22);
    body.quadTo(23, 16, 24, 5);
    body.cubicTo(26, -11, 8, -9, 12, -23);
    body.closeSubpath();
    QLinearGradient glaze(-25, 0, 25, 0);
    glaze.setColorAt(0, dark);
    glaze.setColorAt(.32, light);
    glaze.setColorAt(1, dark);
    p.setPen(Qt::NoPen);
    p.setBrush(glaze);
    p.drawPath(body);
    box(p, {-15,-25,30,5}, light, 2);
    box(p, {-13,20,26,4}, dark, 2);
    p.setClipPath(body, Qt::IntersectClip);
    stroke(p, {-26,-2}, {26,-2}, "#ffe1b6", 2);
    stroke(p, {-26,10}, {26,10}, "#ffe1b6", 2);
    if (glazed) {
        p.setPen(QPen(QColor("#fff0d2"), 1.6));
        for (int i = -4; i < 4; ++i) {
            double x0 = i * 14 + std::fmod(phase * 16, 14.);
            p.drawPolyline(QPolygonF{{x0,9},{x0+7,-1},{x0+14,9}});
        }
    }
    p.restore();
}

void kilnArt(QPainter &p, bool active, double t) {
    box(p, {-37,-38,74,76}, "#b55938", 34);
    box(p, {-37,0,74,35}, "#b55938", 2);
    for (int row = 0; row < 5; ++row) {
        double y = -23 + 12 * row;
        double w = row == 0 ? 29 : 36;
        stroke(p, {-w,y}, {w,y}, "#e48e5c", 1.5);
        for (int i = -1; i <= 1; ++i) {
            double x = i * 22 + (row % 2 ? 8 : -4);
            if (row > 0 || std::abs(x) < 20)
                stroke(p, {x,y}, {x,y-11}, "#e48e5c", 1.5);
        }
    }
    box(p, {-24,-13,48,49}, "#653731", 23, "#f1a871");
    box(p, {-23,10,46,24}, "#653731", 1);
    if (active) {
        for (int i = -1; i <= 1; ++i) {
            double x = i * 10, h = 26 - std::abs(i) * 9 + 5 * std::sin(17*t + i);
            QPainterPath flame;
            flame.moveTo(x,30-h);
            flame.cubicTo(x-4,13, x-17,31, x,31);
            flame.cubicTo(x+15,30, x+3,15, x,30-h);
            p.fillPath(flame, QColor(i == 0 ? "#ffdb69" : "#ff843e"));
        }
    }
    box(p, {-42,32,84,6}, "#69483d", 3);
}

void workshop(QPainter &p, double x, int stage, bool busy, double time) {
    p.save();
    p.translate(x, 132);
    p.setPen(Qt::NoPen);
    p.setBrush(stage == 2 ? QColor("#fff0df") : stage == 1 ? QColor("#e1f4ee") : QColor("#e8f1fa"));
    p.drawEllipse(QPointF(0,0), 48, 48);
    double t = busy ? time : 0;
    if (stage == 2) kilnArt(p, busy, t);
    else {
        box(p, {-21,22,42,15}, "#63767b", 4);
        box(p, {-36,17,72,8}, "#394f55", 4);
        vase(p, -3, -7, 1., stage == 1, t);
        p.translate(16, -9 + 6 * std::sin(t*8));
        p.rotate(34 + 5 * std::sin(t*7));
        box(p, {-3,-35,6,32}, "#945734", 3);
        box(p, {-4,-8,8,8}, "#e7bc7b", 2);
        p.setBrush(stage == 1 ? QColor("#225953") : QColor("#93acbb"));
        p.setPen(Qt::NoPen);
        p.drawPolygon(QPolygonF{{-4,0},{4,0},{0,14}});
    }
    p.restore();
}

void buffer(QPainter &p, int index, double x, double w, int count, int cap, double t) {
    const auto color = index == 1 ? blue : teal;
    label(p, {x-w/2,52,w,24}, QString("Buffer%1").arg(index), 14, muted, true);
    // 大容量时每格代表一组槽位，精确占用、空闲数始终显示在数字卡片。
    const int cells = std::min(cap, 30);
    const int cols = cells > 12 ? 6 : cells > 6 ? 4 : 3;
    const int rows = (cells + cols - 1) / cols;
    const double d = std::min({30., (w-8)/cols, 85./std::max(rows,1)});
    for (int i = 0; i < cells; ++i) {
        const int row = i / cols;
        const int n = std::min(cols, cells-row*cols);
        QRectF slot(x + (i%cols - n/2.)*d+2, 132 + (row-rows/2.)*d+2, d-4, d-4);
        box(p, slot, "#f2f6f6", 4, "#d6e2e2");
        const double filled = std::clamp(double(count)*cells/cap-i, 0., 1.);
        if (filled > 0) {
            auto part = slot;
            part.setHeight(slot.height()*filled);
            part.moveBottom(slot.bottom());
            box(p, part, color, 4);
            if (d >= 24) vase(p, slot.center().x(), slot.center().y(), .32, index == 2);
        }
    }
    label(p, {x-w/2,180,w,24}, QString("%1 / %2").arg(count).arg(cap), 15, color, true);
    if (cap > cells) label(p, {x-w/2,205,w,18}, "按比例显示", 11, muted);
    for (int side : {-1,1}) {
        double cx = x + side * w/2;
        stroke(p, {cx-14,132}, {cx+13,132}, "#bdccce");
        stroke(p, {cx+8,127}, {cx+13,132}, "#97aeaf");
        stroke(p, {cx+8,137}, {cx+13,132}, "#97aeaf");
        if (t > 0 && count) {
            p.setBrush(color);
            p.setPen(Qt::NoPen);
            p.drawEllipse(QPointF(cx-13+std::fmod(t*42,24.),132), 3, 3);
        }
    }
}

void worker(QPainter &p, double x, double y, double w, const WorkerRuntimeInfo &info) {
    QString state;
    QColor color = muted;
    switch (info.state) {
    case WorkerState::Idle: state = "空闲"; break;
    case WorkerState::WaitingBuffer: state = "等缓冲区"; break;
    case WorkerState::WaitingKnife: state = "等刀"; color = amber; break;
    case WorkerState::WaitingKiln: state = "等窑"; color = amber; break;
    case WorkerState::WorkingKnife:
        state = info.role == WorkerRole::A_Shape ? "塑形中" : "精修中";
        color = info.role == WorkerRole::A_Shape ? blue : teal;
        break;
    case WorkerState::WorkingKiln: state = "烧窑中"; color = clay; break;
    case WorkerState::Paused: state = "已暂停"; break;
    case WorkerState::Stopped: state = "已结束"; break;
    }
    QColor bg = color;
    bg.setAlpha(22);
    box(p, {x-w/2,y,w,25}, bg, 6);
    p.setBrush(color);
    p.setPen(Qt::NoPen);
    double ax = x-w/2+14;
    p.drawEllipse(QPointF(ax,y+9),3.5,3.5);
    box(p, {ax-6,y+13,12,6}, color, 3);
    label(p, {ax+10,y,34,25}, workerName(info.worker_uid, info.role), 12, ink, true, left);
    label(p, {ax+44,y,w-64,25}, state, 12, color, true, Qt::AlignRight | Qt::AlignVCenter);
}
} // namespace

PipelineWidget::PipelineWidget(QWidget *parent) : QWidget(parent) {
    setMinimumWidth(786);
}
QPixmap PipelineWidget::logo() {
    QPixmap pm(80,80);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    ui::box(p, {1,1,78,78}, "#174f50", 20);
    vase(p,40,41,1.14,false);
    pm.setDevicePixelRatio(2);
    return pm;
}

void PipelineWidget::preview(const SimConfig &cfg) {
    summary_.reset();
    name_ = ui::str(cfg.experiment_name);
    batch_ = cfg.kiln_batch_k;
    duration_ = cfg.duration_sec;
    RuntimeSnapshot s;
    s.b1_cap = s.b1_free = cfg.buffer1_cap;
    s.b2_cap = s.b2_free = cfg.buffer2_cap;
    int role = 0;
    for (int count : {cfg.num_a, cfg.num_b, cfg.num_c}) {
        for (int i = 0; i < count; ++i)
            s.workers.push_back({uint32_t(role*100+i), WorkerRole(role)});
        ++role;
    }
    setSnapshot(s);
}

void PipelineWidget::setSnapshot(const RuntimeSnapshot &snap) {
    snap_ = snap;
    int n[3] = {};
    for (const auto &w : snap_.workers) ++n[int(w.role)];
    sceneHeight_ = 261 + 30 * std::max({2,n[0],n[1],n[2]});
    setMinimumHeight(sceneHeight_ + 355);
    update();
}
void PipelineWidget::setSummary(const SimSummary &s, bool incomplete) {
    summary_ = s;
    incomplete_ = incomplete;
    update();
}
void PipelineWidget::drawScene(QPainter &p) {
    const auto &s = snap_;
    const double w = width();
    box(p, {1,1,w-2,double(sceneHeight_-2)}, Qt::white, 12, line);
    label(p, {20,9,140,34}, "制陶流水线", 17, ink, true, left);
    label(p, {146,9,w-290,34}, name_, 13, muted, false, left);
    QString state = s.is_paused ? "已暂停" : s.is_running ? "运行中" : summary_ ? "已结束" : "待启动";
    box(p, {w-103,13,82,26}, s.is_paused ? "#fff2d9" : "#e5f4ef", 13);
    label(p, {w-103,13,82,26}, "●  " + state, 12, s.is_paused ? amber : teal, true);
    const double x[] = {w*.116, w*.5, w*.884};
    const QString titles[] = {"A  塑形", "B  精修上色", "C  入窑烧制"};
    for (int i = 0; i < 3; ++i) {
        label(p, {x[i]-77,52,154,24}, titles[i], 15, ink, true);
        bool active = i == 2 ? s.kiln_current_batch > 0 :
                      s.knife_holder_uid >= 0 && s.knife_holder_uid / 100 == i;
        workshop(p,x[i],i,active,s.elapsed_sec);
    }
    buffer(p,1,w*.308,w*.18,s.b1_count,s.b1_cap,s.elapsed_sec);
    buffer(p,2,w*.692,w*.18,s.b2_count,s.b2_cap,s.elapsed_sec);
    int rows[3] = {};
    for (const auto &info : s.workers) {
        int i = int(info.role);
        worker(p, x[i], 188 + rows[i]++ * 30, std::min(168., w*.197), info);
    }
    const double y = sceneHeight_ - 55;
    box(p, {16,y,w*.60-24,40}, "#eff5f7");
    box(p, {w*.60+6,y,w*.40-22,40}, "#fff3e9");
    p.save();
    p.translate(w*.30-72,y+21);
    p.rotate(-44);
    box(p, {-17,-3,16,6}, "#95603a", 2);
    box(p, {0,-4,16,8}, "#7998a4", 3);
    p.restore();
    QString knife = "空闲";
    if (s.knife_holder_uid >= 0)
        knife = workerName(s.knife_holder_uid, s.knife_holder_uid < 100 ?
                           WorkerRole::A_Shape : WorkerRole::B_Refine) + " 持有";
    label(p, {32,y,w*.60-25,40}, "泥塑刀   " + knife, 14, s.knife_holder_uid < 0 ? muted : teal, true);
    QString kiln = s.kiln_holder_uid < 0 ? "空闲" : workerName(s.kiln_holder_uid,WorkerRole::C_Kiln)
                 + (s.kiln_current_batch ? " 烧制中" : " 待料");
    label(p, {w*.60+6,y,w*.40-22,40}, QString("窑炉   %1    %2 / %3 件").arg(kiln)
          .arg(s.kiln_current_batch).arg(batch_), 14, clay, true);
}

void PipelineWidget::drawMetrics(QPainter &p, int y) {
    const auto &s = snap_;
    const double w = (width()-40)/5.;
    auto card = [&](int i, QString title, QString value, QString note, QColor color) {
        double x = i*(w+10);
        box(p, {x+1,y+1.,w-2,98}, Qt::white, 10, line);
        label(p, {x+14,y+8.,w-26,20}, title, 13, muted, false, left);
        label(p, {x+14,y+29.,w-26,35}, value, 23, color, true, left);
        label(p, {x+14,y+66.,w-20,24}, note, 12, muted, false, left);
    };
    card(0,"Buffer1 已放",QString::number(s.b1_count),QString("空闲 %1 格").arg(s.b1_free),blue);
    card(1,"Buffer2 已放",QString::number(s.b2_count),QString("空闲 %1 格").arg(s.b2_free),teal);
    card(2,"阻塞线程",QString::number(s.blocked_total),
         QString("A %1   B %2   C %3").arg(s.blocked_a).arg(s.blocked_b).arg(s.blocked_c),clay);
    card(3,"运行时间",num(s.elapsed_sec)+" s",duration_ ? QString("目标 %1 秒").arg(duration_) : "手动停止",ink);
    card(4,"已完成陶器",QString::number(s.total_finished_items)+" 件",
         QString("累计入窑 %1 件").arg(s.b2_total_take),teal);
}
void PipelineWidget::drawSummary(QPainter &p, int y) {
    p.save();
    p.translate(0,y);
    const double w = width();
    box(p, {1,1,w-2,222}, Qt::white, 12, line);
    label(p, {20,9,108,30}, "实验汇总", 16, ink, true, left);
    QString note = !summary_ ? "实验结束后自动计算" :
                   incomplete_ ? "日志不完整，阻塞次数、平均占用和 Little 误差仅供参考" :
                   "平均占用按时间加权，入库速率按每分钟折算";
    label(p, {127,9,w-148,30}, note, 12, muted, false, left);
    const auto s = summary_.value_or(SimSummary{});
    const QString titles[] = {"总时间（秒）","吞吐率（件/秒）","平均延迟（ms）","窑空闲率","阻塞次数"};
    const QString values[] = {num(s.total_duration_sec),num(s.throughput_per_sec),
        num(s.avg_item_latency_ms),percent(s.kiln_idle_ratio),QString::number(s.total_block_events)};
    const double col = (w-40)/5;
    for (int i=0; i<5; ++i) {
        label(p,{20+i*col,45,col,21},titles[i],12,muted,false,left);
        label(p,{20+i*col,67,col,27},summary_ ? values[i] : "—",17,ink,true,left);
    }
    stroke(p,{20,101},{w-20,101},line,1);
    auto entry = [&](int i, int j, QString title, QString value) {
        const double wid = (w-40)/3;
        label(p,{20+i*wid,110.+j*35,wid-5,30},title+"   "+(summary_ ? value : "—"),13,ink,false,left);
    };
    auto bufferRow = [&](int j, uint64_t put, uint64_t take, double avg) {
        entry(0,j,QString("Buffer%1 放入 / 取出").arg(j+1), QString("%1 / %2").arg(put).arg(take));
        entry(1,j,"平均占用",num(avg)+" 件");
        entry(2,j,"入库速率",num(s.total_duration_sec>0 ? 60.*put/s.total_duration_sec : 0)+" 件/分");
    };
    bufferRow(0,s.b1_put_count,s.b1_take_count,s.b1_avg_items_per_min);
    bufferRow(1,s.b2_put_count,s.b2_take_count,s.b2_avg_items_per_min);
    entry(0,2,"Jain 公平指数 A / B",num(s.jain_fairness_a,3)+" / "+num(s.jain_fairness_b,3));
    entry(1,2,"Little 相对误差",percent(s.little_rel_error));
    entry(2,2,"泥塑刀利用率",percent(s.knife_util_ratio));
    p.restore();
}
void PipelineWidget::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    drawScene(p);
    drawMetrics(p,sceneHeight_+13);
    drawSummary(p,sceneHeight_+126);
}
} // namespace pottery
