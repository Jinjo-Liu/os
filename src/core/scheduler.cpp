#include "common/i_scheduler.h"
#include <algorithm>
#include <mutex>

namespace pottery {

// TODO(刘阳): 按 docs/接口文档与任务说明.md 5.1 节实现反压+老化抢刀仲裁器与三种窑入窑策略
namespace {
class KnifeArbitratorStub : public IKnifeArbitrator {
public:
    bool acquireKnife(WorkerRole, uint32_t, const BufferLevels &) override {
        mtx_.lock();
        return true;
    }
    void releaseKnife(const BufferLevels &) override { mtx_.unlock(); }
    void abortAll() override {}
    void reset() override {}
private:
    std::mutex mtx_;
};

class KilnBatchPolicyStub : public IKilnBatchPolicy {
public:
    explicit KilnBatchPolicyStub(const SimConfig &cfg) : cfg_(cfg) {}
    void onBuffer2Arrival(int64_t) override {}
    void decideBatch(int, int64_t, int &out_target_k, int &out_max_wait_ms) override {
        out_target_k = cfg_.kiln_batch_k;
        out_max_wait_ms = -1;
    }
    void reset() override {}
private:
    SimConfig cfg_;
};
} // namespace

std::unique_ptr<IKnifeArbitrator> createKnifeArbitrator(const SimConfig &) {
    return std::make_unique<KnifeArbitratorStub>();
}

std::unique_ptr<IKilnBatchPolicy> createKilnBatchPolicy(const SimConfig &cfg) {
    return std::make_unique<KilnBatchPolicyStub>(cfg);
}

double computeTheoreticalMaxTps(const SimConfig &cfg) {
    double knife_tps = 1000.0 / (cfg.time_a_ms + cfg.time_b_ms);
    double kiln_tps = 1000.0 * static_cast<double>(cfg.kiln_batch_k) / cfg.time_c_ms;
    return std::min(knife_tps, kiln_tps);
}

} // namespace pottery
