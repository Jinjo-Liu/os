#include "common/i_scheduler.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

namespace pottery {

namespace {

using SteadyClock = std::chrono::steady_clock;

class BackpressureAgingArbitrator final : public IKnifeArbitrator {
public:
    explicit BackpressureAgingArbitrator(const SimConfig &cfg) : cfg_(cfg) {}

    bool acquireKnife(WorkerRole role,
                      uint32_t worker_uid,
                      const BufferLevels &levels) override {
        std::unique_lock<std::mutex> lk(mtx_);
        if (aborted_) {
            return false;
        }

        // 快速路径：刀空闲、没有待接管的胜出者、且无人排队，直接拿刀
        if (!knife_busy_ && granted_ticket_ == 0 && queue_.empty()) {
            knife_busy_ = true;
            return true;
        }

        const uint64_t my_ticket = next_ticket_++;
        queue_.push_back(Waiter{my_ticket, role, worker_uid, SteadyClock::now()});

        // 若刀此刻空闲但未指定胜出者（防御性兜底），立刻按策略选一人
        if (!knife_busy_ && granted_ticket_ == 0) {
            grantNextLocked(levels);
        }

        cv_.wait(lk, [&]() {
            return aborted_ || granted_ticket_ == my_ticket;
        });

        if (aborted_) {
            // 清理残留条目（若尚未被 abortAll 清空）
            auto it = std::find_if(queue_.begin(), queue_.end(),
                                   [my_ticket](const Waiter &w) { return w.ticket == my_ticket; });
            if (it != queue_.end()) {
                queue_.erase(it);
            }
            if (granted_ticket_ == my_ticket) {
                granted_ticket_ = 0;
            }
            return false;
        }

        // 消费本轮授权，正式持刀
        granted_ticket_ = 0;
        knife_busy_ = true;
        return true;
    }

    void releaseKnife(const BufferLevels &levels) override {
        std::lock_guard<std::mutex> lk(mtx_);
        knife_busy_ = false;
        if (aborted_) {
            cv_.notify_all();
            return;
        }
        if (!queue_.empty() && granted_ticket_ == 0) {
            grantNextLocked(levels);
            cv_.notify_all();
        }
    }

    void abortAll() override {
        std::lock_guard<std::mutex> lk(mtx_);
        aborted_ = true;
        granted_ticket_ = 0;
        queue_.clear();
        cv_.notify_all();
    }

    void reset() override {
        std::lock_guard<std::mutex> lk(mtx_);
        knife_busy_ = false;
        aborted_ = false;
        granted_ticket_ = 0;
        next_ticket_ = 1;
        queue_.clear();
    }

private:
    struct Waiter {
        uint64_t ticket = 0;
        WorkerRole role = WorkerRole::A_Shape;
        uint32_t worker_uid = 0;
        SteadyClock::time_point enqueue_tp;
    };

    void grantNextLocked(const BufferLevels &levels) {
        if (queue_.empty()) {
            return;
        }
        const size_t best_idx = pickBestWaiterLocked(levels);
        granted_ticket_ = queue_[best_idx].ticket;
        queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(best_idx));
    }

    size_t pickBestWaiterLocked(const BufferLevels &levels) const {
        const auto now = SteadyClock::now();

        // 1. 老化防饥饿检查：只要存在等待时间 >= aging_threshold_ms 的线程，优先唤醒等待最久者
        size_t oldest_starving_idx = queue_.size();
        double max_starving_ms = -1.0;
        for (size_t i = 0; i < queue_.size(); ++i) {
            const double wait_ms =
                std::chrono::duration<double, std::milli>(now - queue_[i].enqueue_tp).count();
            if (wait_ms >= cfg_.aging_threshold_ms && wait_ms > max_starving_ms) {
                max_starving_ms = wait_ms;
                oldest_starving_idx = i;
            }
        }
        if (oldest_starving_idx < queue_.size()) {
            return oldest_starving_idx;
        }

        // 2. 在 A、B 两类候选人中各找最早入队者（同角色内部严格 FIFO）
        size_t first_a = queue_.size();
        size_t first_b = queue_.size();
        for (size_t i = 0; i < queue_.size(); ++i) {
            if (queue_[i].role == WorkerRole::A_Shape && first_a == queue_.size()) {
                first_a = i;
            } else if (queue_[i].role == WorkerRole::B_Refine && first_b == queue_.size()) {
                first_b = i;
            }
            if (first_a < queue_.size() && first_b < queue_.size()) {
                break;
            }
        }

        // 防死锁铁律：如果队列中只有一类工人，无条件立即放行
        if (first_a == queue_.size()) {
            return (first_b < queue_.size()) ? first_b : 0;
        }
        if (first_b == queue_.size()) {
            return first_a;
        }

        // 3. A 与 B 同时在排队：按缓冲区当前水位做反压动态决策
        const double r1 = std::clamp(
            static_cast<double>(levels.b1_count) / static_cast<double>(std::max(1, levels.b1_cap)),
            0.0, 1.0);
        const double r2 = std::clamp(
            static_cast<double>(levels.b2_count) / static_cast<double>(std::max(1, levels.b2_cap)),
            0.0, 1.0);

        // 规则 3a：Buffer2 低于低水位阈值（窑面临断料空转）-> 优先给 B 精修补料
        if (r2 < cfg_.b2_low_ratio) {
            return first_b;
        }

        // 规则 3b：Buffer2 高于高水位阈值且 Buffer1 已有较多积压（窑受限区反压节流 A，降低在制品延迟）
        if (r2 > cfg_.b2_high_ratio && r1 >= 0.50) {
            return first_b;
        }

        // 规则 3c：Buffer1 偏空而 Buffer2 尚充裕 -> 优先给 A 塑形，防止下游随后断粮
        if (r1 < 0.25 && r2 >= cfg_.b2_low_ratio) {
            return first_a;
        }

        // 规则 3d：均衡区按积压比例决定，把库存往前推进；比例相等时退化为全局 FIFO
        if (r1 > r2 + 0.05) {
            return first_b;
        }
        if (r2 > r1 + 0.05) {
            return first_a;
        }
        return (queue_[first_a].enqueue_tp <= queue_[first_b].enqueue_tp) ? first_a : first_b;
    }

    SimConfig cfg_;
    std::mutex mtx_;
    std::condition_variable cv_;
    bool knife_busy_ = false;
    bool aborted_ = false;
    uint64_t next_ticket_ = 1;
    uint64_t granted_ticket_ = 0;
    std::vector<Waiter> queue_;
};

class KilnBatchPolicyImpl final : public IKilnBatchPolicy {
public:
    explicit KilnBatchPolicyImpl(const SimConfig &cfg) : cfg_(cfg) {}

    void onBuffer2Arrival(int64_t now_us) override {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!arrivals_us_.empty() && now_us < arrivals_us_.back()) {
            return;
        }
        arrivals_us_.push_back(now_us);
        constexpr size_t kWindowSize = 12;
        while (arrivals_us_.size() > kWindowSize) {
            arrivals_us_.pop_front();
        }
    }

    void decideBatch(int current_b2_count,
                     int64_t now_us,
                     int &out_target_k,
                     int &out_max_wait_ms) override {
        const int max_k = std::max(1, cfg_.kiln_batch_k);

        if (cfg_.kiln_policy == KilnPolicy::FixedBatch) {
            out_target_k = max_k;
            out_max_wait_ms = -1;
            return;
        }

        if (cfg_.kiln_policy == KilnPolicy::TimeoutBatch) {
            out_target_k = max_k;
            out_max_wait_ms = std::max(1, static_cast<int>(std::lround(cfg_.kiln_timeout_ms)));
            return;
        }

        // KilnPolicy::DynamicBatch：按近期上游到达间隔动态调整目标批次大小 [1, k]
        const int avail = std::clamp(current_b2_count, 0, max_k);
        if (avail >= max_k) {
            // Buffer2 已经攒够满窑件数，直接取满 k 个（给足非零等待预算，避免 0ms 立即超时截断）
            out_target_k = max_k;
            out_max_wait_ms = std::max(50, static_cast<int>(std::lround(cfg_.kiln_timeout_ms)));
            return;
        }

        double eff_gap_ms = cfg_.time_a_ms + cfg_.time_b_ms;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (arrivals_us_.size() >= 2) {
                const int64_t span_us = arrivals_us_.back() - arrivals_us_.front();
                const double avg_gap_ms =
                    (static_cast<double>(span_us) / static_cast<double>(arrivals_us_.size() - 1)) / 1000.0;
                const double stale_ms =
                    (avail <= 1 && now_us > arrivals_us_.back())
                        ? static_cast<double>(now_us - arrivals_us_.back()) / 1000.0
                        : 0.0;
                eff_gap_ms = std::max(1.0, std::max(avg_gap_ms, stale_ms));
            }
        }

        // 愿意为凑批额外等待的时间预算：不超过 kiln_timeout_ms，也不超过单窑烧制时间的 80%
        const double budget_ms = std::max(10.0, std::min(cfg_.kiln_timeout_ms, cfg_.time_c_ms * 0.8));
        const int expected_extra = static_cast<int>(std::floor(budget_ms / std::max(1.0, eff_gap_ms)));
        const int base_count = std::max(1, avail);

        out_target_k = std::clamp(base_count + expected_extra, 1, max_k);
        out_max_wait_ms = std::max(10, static_cast<int>(std::lround(budget_ms)));
    }

    void reset() override {
        std::lock_guard<std::mutex> lk(mtx_);
        arrivals_us_.clear();
    }

private:
    SimConfig cfg_;
    std::mutex mtx_;
    std::deque<int64_t> arrivals_us_;
};

} // namespace

std::unique_ptr<IKnifeArbitrator> createKnifeArbitrator(const SimConfig &cfg) {
    return std::make_unique<BackpressureAgingArbitrator>(cfg);
}

std::unique_ptr<IKilnBatchPolicy> createKilnBatchPolicy(const SimConfig &cfg) {
    return std::make_unique<KilnBatchPolicyImpl>(cfg);
}

double computeTheoreticalMaxTps(const SimConfig &cfg) {
    if (cfg.time_a_ms + cfg.time_b_ms <= 0.0 || cfg.time_c_ms <= 0.0 || cfg.kiln_batch_k <= 0) {
        return 0.0;
    }
    const double knife_tps = 1000.0 / (cfg.time_a_ms + cfg.time_b_ms);
    const double kiln_tps = 1000.0 * static_cast<double>(cfg.kiln_batch_k) / cfg.time_c_ms;
    return std::min(knife_tps, kiln_tps);
}

} // namespace pottery
