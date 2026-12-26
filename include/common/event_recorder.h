#pragma once

#include "types.h"
#include <vector>

namespace pottery {

// 高精度微秒级事件记录器（内部线程安全，使用 std::chrono::steady_clock）
class EventRecorder {
public:
    EventRecorder();
    ~EventRecorder();

    EventRecorder(const EventRecorder &) = delete;
    EventRecorder &operator=(const EventRecorder &) = delete;

    void reset(bool enabled, uint32_t max_events);
    int64_t nowUs() const;

    void record(uint32_t worker_uid,
                WorkerRole role,
                EventType type,
                uint64_t item_id,
                int b1_count,
                int b2_count,
                int blocked_count,
                int extra_val = 0);

    void recordCompletedItem(const PotteryItem &item);
    void addKnifeBusyUs(int64_t us);
    void addKilnBusyUs(int64_t us);

    std::vector<EventRecord> copyEvents() const;
    std::vector<PotteryItem> copyCompletedItems() const;
    int64_t totalKnifeBusyUs() const;
    int64_t totalKilnBusyUs() const;

private:
    struct Impl;
    Impl *impl_;
};

} // namespace pottery
