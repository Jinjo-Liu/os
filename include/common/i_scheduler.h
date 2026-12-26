#pragma once

#include "types.h"
#include <memory>

namespace pottery {

struct BufferLevels {
    int b1_count = 0;
    int b1_cap = 1;
    int b2_count = 0;
    int b2_cap = 1;
};

// 泥塑刀仲裁器接口：用于 KnifePolicy::BackpressureAging 模式
class IKnifeArbitrator {
public:
    virtual ~IKnifeArbitrator() = default;

    virtual bool acquireKnife(WorkerRole role,
                              uint32_t worker_uid,
                              const BufferLevels &levels) = 0;

    virtual void releaseKnife(const BufferLevels &levels) = 0;
    virtual void abortAll() = 0;
    virtual void reset() = 0;
};

// 窑入窑批次策略接口：供四套同步引擎中的 C 工人调用
class IKilnBatchPolicy {
public:
    virtual ~IKilnBatchPolicy() = default;

    virtual void onBuffer2Arrival(int64_t now_us) = 0;
    virtual void decideBatch(int current_b2_count,
                             int64_t now_us,
                             int &out_target_k,
                             int &out_max_wait_ms) = 0;
    virtual void reset() = 0;
};

std::unique_ptr<IKnifeArbitrator> createKnifeArbitrator(const SimConfig &cfg);
std::unique_ptr<IKilnBatchPolicy> createKilnBatchPolicy(const SimConfig &cfg);
double computeTheoreticalMaxTps(const SimConfig &cfg);

} // namespace pottery
