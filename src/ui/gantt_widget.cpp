#include "gantt_widget.h"
#include "presentation.h"
#include <QMouseEvent>
#include <QScrollBar>
#include <QToolTip>
#include <algorithm>
#include <cmath>
#include <map>

namespace pottery {
namespace {
using namespace ui;
constexpr int gutter = 72, header = 82, heightPerLane = 56;
const QColor colors[] = {blue,teal,"#e56b43","#edb948","#ced8df","#a28ac5"};
const QString names[] = {"塑形","精修","烧窑","等刀","等缓冲区","等窑"};
int classify(const EventRecord &e) {
    using E = EventType;
    switch (e.type) {
    case E::KnifeAcquire: case E::KnifeRelease: return e.role == WorkerRole::A_Shape ? 0 : 1;
    case E::KilnFireStart: case E::KilnFireEnd: return 2;
    case E::WaitKnifeStart: case E::WaitKnifeEnd: return 3;
    case E::WaitBufferStart: case E::WaitBufferEnd: return 4;
    case E::WaitKilnStart: case E::WaitKilnEnd: return 5;
    default: return -1;
    }
}
bool beginning(EventType type) {
    using E = EventType;
    return type == E::KnifeAcquire || type == E::KilnFireStart || type == E::WaitKnifeStart ||
           type == E::WaitBufferStart || type == E::WaitKilnStart;
}
} // namespace

GanttWidget::GanttWidget(QWidget *parent) : QAbstractScrollArea(parent) {
    setFrameShape(QFrame::NoFrame);
    setMouseTracking(true);
    horizontalScrollBar()->setSingleStep(48);
    verticalScrollBar()->setSingleStep(heightPerLane);
}

void GanttWidget::setEvents(std::vector<EventRecord> events, const RuntimeSnapshot &snap, bool truncated) {
    std::stable_sort(events.begin(),events.end(),[](const auto &a,const auto &b){ return a.ts_us < b.ts_us; });
    const int64_t last = events.empty() ? 0 : events.back().ts_us;
    const int64_t end = truncated ? last : std::max<int64_t>(last,std::llround(snap.elapsed_sec*1e6));
    endUs_ = std::max<int64_t>(1,end);
    std::map<uint32_t,Lane> lanes;
    for (const auto &w : snap.workers) lanes[w.worker_uid].name = workerName(w.worker_uid,w.role);
    // 每条线程同一时刻仅处于一种状态。缺失结束事件时只延伸到下一个状态或日志边界。
    for (const auto &e : events) {
        const int kind = classify(e);
        auto &lane = lanes[e.worker_uid];
        if (lane.name.isEmpty()) lane.name = workerName(e.worker_uid,e.role);
        if (kind < 0) continue;
        auto &v = lane.spans;
        const bool start = beginning(e.type);
        if (!v.empty() && v.back().partial && (start || kind == v.back().kind)) {
            v.back().end = e.ts_us;
            v.back().partial = start;
            if (v.back().end == v.back().begin) v.pop_back();
        }
        if (start) v.push_back({e.ts_us,end,kind,true});
    }
    lanes_.clear();
    if (!events.empty())
        for (auto &pair : lanes) lanes_.push_back(std::move(pair.second));
    verticalScrollBar()->setValue(0);
    fit();
}

double GanttWidget::plotWidth() const { return std::max(1,viewport()->width()-gutter-16); }
double GanttWidget::scale() const { return plotWidth()*magnification_/endUs_; }
void GanttWidget::updateRange() {
    horizontalScrollBar()->setPageStep(int(plotWidth()));
    horizontalScrollBar()->setRange(0,int(std::round(plotWidth()*(magnification_-1))));
    const int h = std::max(1,viewport()->height()-header);
    verticalScrollBar()->setPageStep(h);
    verticalScrollBar()->setRange(0,std::max(0,int(lanes_.size())*heightPerLane-h));
    viewport()->update();
}
void GanttWidget::fit() {
    magnification_ = 1;
    updateRange();
}
void GanttWidget::zoom(double factor, double anchor) {
    if (lanes_.empty()) return;
    if (anchor < 0) anchor = plotWidth()/2;
    anchor = std::clamp(anchor,0.,plotWidth());
    const double time = (horizontalScrollBar()->value()+anchor)/scale();
    magnification_ = std::clamp(magnification_*factor,1.,std::max(1.,std::min(100000.,endUs_/50.)));
    updateRange();
    horizontalScrollBar()->setValue(qRound(time*scale()-anchor));
    QToolTip::hideText();
}
void GanttWidget::resizeEvent(QResizeEvent *e) {
    QAbstractScrollArea::resizeEvent(e);
    updateRange();
}
void GanttWidget::scrollContentsBy(int, int) { viewport()->update(); }

void GanttWidget::paintEvent(QPaintEvent *) {
    QPainter p(viewport());
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(viewport()->rect(),Qt::white);
    for (int i=0; i<6; ++i) {
        box(p,{18.+i*99,18,13,13},colors[i],3);
        label(p,{38.+i*99,10,72,28},names[i],13,ink,false,Qt::AlignLeft | Qt::AlignVCenter);
    }
    if (lanes_.empty()) {
        label(p,viewport()->rect(),"实验结束后显示线程事件，请确保已开启事件记录",15,muted);
        return;
    }
    const double px = scale();
    const double start = horizontalScrollBar()->value()/px;
    const double finish = start + plotWidth()/px;
    auto x = [&](double t) { return gutter+(t-start)*px; };
    const double base = std::pow(10.,std::floor(std::log10(88/px)));
    double step = base;
    for (double d : {1.,2.,5.,10.}) {
        step = base*d;
        if (step*px >= 88) break;
    }
    label(p,{0,45,gutter,30},"毫秒",12,muted);
    const int digits = std::clamp(3-int(std::floor(std::log10(step))),0,3);
    for (double t=std::ceil(start/step)*step; t<=finish; t+=step) {
        p.setPen(line);
        p.drawLine(QPointF(x(t),header-5),QPointF(x(t),viewport()->height()));
        const double tx = std::clamp(x(t)-44.,double(gutter-8),std::max(double(gutter),viewport()->width()-90.));
        label(p,{tx,45,90,30},num(t/1000,digits),12,muted);
    }
    p.setClipRect(0,header,viewport()->width(),viewport()->height());
    const int offset = verticalScrollBar()->value();
    for (int i=offset/heightPerLane; i<int(lanes_.size()); ++i) {
        const double y = header+i*heightPerLane-offset;
        if (y>viewport()->height()) break;
        p.setPen(line);
        p.drawLine(QPointF(0,y),QPointF(viewport()->width(),y));
        const auto &lane = lanes_[i];
        label(p,{0,y,gutter,heightPerLane},lane.name,14,ink,true);
        auto it = std::lower_bound(lane.spans.begin(),lane.spans.end(),start,
                                   [](const Segment &s,double t){return s.end<t;});
        for (;it!=lane.spans.end() && it->begin<finish; ++it) {
            const double x0 = std::max(double(gutter),x(it->begin));
            const double x1 = std::min(x(finish),x(it->end));
            if (it->end <= it->begin || x1<=x0) continue;
            const QRectF rect(x0,y+11,std::max(1.,x1-x0),heightPerLane-22);
            p.fillRect(rect,colors[it->kind]);
            if (rect.width()>72) label(p,rect,names[it->kind],12,it->kind<3 ? Qt::white : ink,true);
        }
    }
}

void GanttWidget::wheelEvent(QWheelEvent *e) {
    if (e->modifiers() & Qt::ShiftModifier) {
        verticalScrollBar()->setValue(verticalScrollBar()->value()-e->angleDelta().y());
    } else {
        zoom(std::pow(1.25,e->angleDelta().y()/120.),e->position().x()-gutter);
    }
    e->accept();
}
void GanttWidget::mousePressEvent(QMouseEvent *e) {
    if (e->button()!=Qt::LeftButton) return;
    dragging_ = true;
    dragOrigin_ = e->pos();
    scrollOrigin_ = horizontalScrollBar()->value();
    viewport()->setCursor(Qt::ClosedHandCursor);
    QToolTip::hideText();
}
void GanttWidget::mouseReleaseEvent(QMouseEvent *) {
    dragging_ = false;
    viewport()->unsetCursor();
}
void GanttWidget::mouseMoveEvent(QMouseEvent *e) {
    if (dragging_) {
        horizontalScrollBar()->setValue(scrollOrigin_+dragOrigin_.x()-e->pos().x());
        return;
    }
    const auto point = e->pos();
    const int y = point.y()-header+verticalScrollBar()->value(), i = y/heightPerLane;
    if (point.x()>=gutter && point.y()>=header && y%heightPerLane>=11 &&
        y%heightPerLane<heightPerLane-11 && i<int(lanes_.size())) {
        const auto &lane = lanes_[i];
        const double time = (point.x()-gutter+horizontalScrollBar()->value())/scale();
        auto it = std::lower_bound(lane.spans.begin(),lane.spans.end(),time,
                                   [](const Segment &s,double t){return s.end<=t;});
        if (it!=lane.spans.end() && it->begin<=time) {
            const QString tip = QString("%1  %2\n起点 %3 μs   终点 %4 μs\n耗时 %5 μs%6")
                .arg(lane.name,names[it->kind]).arg(it->begin).arg(it->end).arg(it->end-it->begin)
                .arg(it->partial ? "（截至记录边界）" : "");
            QToolTip::showText(e->globalPosition().toPoint(),tip,viewport());
            return;
        }
    }
    QToolTip::hideText();
}
} // namespace pottery
