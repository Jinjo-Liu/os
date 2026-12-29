#include "common/event_recorder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

namespace pottery {

namespace {
int64_t steadyNowUs() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds>(now).count();
}
} // namespace

struct EventRecorder::Impl {
    mutable std::mutex mtx;
    std::atomic<int64_t> start_us{steadyNowUs()};
    std::atomic<bool> enabled{true};
    std::atomic<uint32_t> max_events{200000};
    int64_t last_event_ts_us = 0;

    std::vector<EventRecord> events;
    std::vector<PotteryItem> items;

    std::atomic<int64_t> knife_busy_us{0};
    std::atomic<int64_t> kiln_busy_us{0};
};

EventRecorder::EventRecorder() : impl_(new Impl()) {}

EventRecorder::~EventRecorder() {
    delete impl_;
}

void EventRecorder::reset(bool enabled, uint32_t max_events) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->enabled.store(enabled, std::memory_order_relaxed);
    impl_->max_events.store(max_events, std::memory_order_relaxed);
    impl_->start_us.store(steadyNowUs(), std::memory_order_release);
    impl_->last_event_ts_us = 0;

    impl_->events.clear();
    if (enabled && max_events > 0) {
        impl_->events.reserve(std::min<uint32_t>(max_events, 50000u));
    }

    impl_->items.clear();
    impl_->items.reserve(4096);

    impl_->knife_busy_us.store(0, std::memory_order_relaxed);
    impl_->kiln_busy_us.store(0, std::memory_order_relaxed);
}

int64_t EventRecorder::nowUs() const {
    const int64_t cur = steadyNowUs();
    const int64_t base = impl_->start_us.load(std::memory_order_acquire);
    return std::max<int64_t>(0, cur - base);
}

void EventRecorder::record(uint32_t worker_uid,
                           WorkerRole role,
                           EventType type,
                           uint64_t item_id,
                           int b1_count,
                           int b2_count,
                           int blocked_count,
                           int extra_val) {
    if (!impl_->enabled.load(std::memory_order_relaxed)) {
        return;
    }

    std::lock_guard<std::mutex> lk(impl_->mtx);
    if (!impl_->enabled.load(std::memory_order_relaxed) ||
        impl_->events.size() >= impl_->max_events.load(std::memory_order_relaxed)) {
        return;
    }

    const int64_t ts = std::max<int64_t>(impl_->last_event_ts_us, nowUs());
    impl_->last_event_ts_us = ts;

    EventRecord rec;
    rec.ts_us = ts;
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

void EventRecorder::addKnifeBusyUs(int64_t us) {
    if (us > 0) {
        impl_->knife_busy_us.fetch_add(us, std::memory_order_relaxed);
    }
}

void EventRecorder::addKilnBusyUs(int64_t us) {
    if (us > 0) {
        impl_->kiln_busy_us.fetch_add(us, std::memory_order_relaxed);
    }
}

std::vector<EventRecord> EventRecorder::copyEvents() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->events;
}

std::vector<PotteryItem> EventRecorder::copyCompletedItems() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->items;
}

int64_t EventRecorder::totalKnifeBusyUs() const {
    return impl_->knife_busy_us.load(std::memory_order_relaxed);
}

int64_t EventRecorder::totalKilnBusyUs() const {
    return impl_->kiln_busy_us.load(std::memory_order_relaxed);
}

} // namespace pottery
