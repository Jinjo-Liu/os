#include "common/event_recorder.h"
#include <atomic>
#include <chrono>
#include <mutex>

namespace pottery {

// TODO(宋宸宇): 按 docs/接口文档与任务说明.md 5.2 节完善 EventRecorder 实现
struct EventRecorder::Impl {
    mutable std::mutex mtx;
    std::chrono::steady_clock::time_point start_tp = std::chrono::steady_clock::now();
    bool enabled = true;
    uint32_t max_events = 200000;
    std::vector<EventRecord> events;
    std::vector<PotteryItem> items;
    std::atomic<int64_t> knife_busy_us{0};
    std::atomic<int64_t> kiln_busy_us{0};
};

EventRecorder::EventRecorder() : impl_(new Impl()) {}
EventRecorder::~EventRecorder() { delete impl_; }

void EventRecorder::reset(bool enabled, uint32_t max_events) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->enabled = enabled;
    impl_->max_events = max_events;
    impl_->start_tp = std::chrono::steady_clock::now();
    impl_->events.clear();
    impl_->items.clear();
    impl_->knife_busy_us.store(0);
    impl_->kiln_busy_us.store(0);
}

int64_t EventRecorder::nowUs() const {
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::microseconds>(now - impl_->start_tp).count();
}

void EventRecorder::record(uint32_t worker_uid, WorkerRole role, EventType type,
                           uint64_t item_id, int b1_count, int b2_count,
                           int blocked_count, int extra_val) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    if (!impl_->enabled || impl_->events.size() >= impl_->max_events) return;
    EventRecord rec;
    rec.ts_us = nowUs();
    rec.worker_uid = worker_uid;
    rec.role = role;
    rec.type = type;
    rec.item_id = item_id;
    rec.b1_count = b1_count;
    rec.b2_count = b2_count;
    rec.blocked_count = blocked_count;
    rec.extra_val = extra_val;
    impl_->events.push_back(rec);
}

void EventRecorder::recordCompletedItem(const PotteryItem &item) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->items.push_back(item);
}

void EventRecorder::addKnifeBusyUs(int64_t us) { impl_->knife_busy_us.fetch_add(us); }
void EventRecorder::addKilnBusyUs(int64_t us) { impl_->kiln_busy_us.fetch_add(us); }

std::vector<EventRecord> EventRecorder::copyEvents() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->events;
}

std::vector<PotteryItem> EventRecorder::copyCompletedItems() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->items;
}

int64_t EventRecorder::totalKnifeBusyUs() const { return impl_->knife_busy_us.load(); }
int64_t EventRecorder::totalKilnBusyUs() const { return impl_->kiln_busy_us.load(); }

} // namespace pottery
