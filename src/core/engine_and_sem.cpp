#include "common/i_sync_engine.h"
#include "common/i_scheduler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace pottery {

namespace {

enum ResId : int {
    RES_EMPTY1 = 0,
    RES_FULL1  = 1,
    RES_KNIFE  = 2,
    RES_EMPTY2 = 3,
    RES_FULL2  = 4,
    RES_MUTEX2 = 5,
    RES_KILN   = 6,
    RES_COUNT  = 7
};

// 课本风格 AND 型信号量集：要么一次性原子扣减全部请求资源，要么一个都不扣直接阻塞
class AndSemaphoreSet {
public:
    void init(std::initializer_list<int> init_vals) {
        std::lock_guard<std::mutex> lk(mtx_);
        aborted_ = false;
        counts_.fill(0);
        size_t i = 0;
        for (int v : init_vals) {
            if (i < counts_.size()) {
                counts_[i++] = v;
            }
        }
    }

    // timeout_ms < 0 表示无限等待；返回 true 表示原子获取成功，返回 false 表示已中止或超时
    bool swait(std::initializer_list<std::pair<int, int>> reqs,
               int timeout_ms = -1,
               bool *out_timed_out = nullptr) {
        if (out_timed_out) {
            *out_timed_out = false;
        }
        std::unique_lock<std::mutex> lk(mtx_);
        auto pred = [&]() { return aborted_ || canAcquireAllLocked(reqs); };

        if (timeout_ms < 0) {
            cv_.wait(lk, pred);
        } else {
            const bool ready = cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred);
            if (!ready) {
                if (out_timed_out) {
                    *out_timed_out = !aborted_;
                }
                return false;
            }
        }

        if (aborted_) {
            return false;
        }
        for (const auto &pr : reqs) {
            counts_[static_cast<size_t>(pr.first)] -= pr.second;
        }
        return true;
    }

    // 用于 C 工人入窑原子申请：
    // - max_wait_ms < 0 (FixedBatch)：纯课本原子 Swait({{RES_KILN, 1}, {RES_FULL2, target_k}})
    // - max_wait_ms >= 0 (TimeoutBatch / DynamicBatch)：不提前占用任何资源，待至少有 1 件陶器且窑空闲后，
    //   最多再等 max_wait_ms 凑满 target_k；超时则一次性原子扣减 KILN(1) 与当前可用的 [1, target_k] 件陶器
    int swaitKilnBatch(int target_k, int max_wait_ms) {
        target_k = std::max(1, target_k);
        if (max_wait_ms < 0) {
            return swait({{RES_KILN, 1}, {RES_FULL2, target_k}}, -1) ? target_k : 0;
        }

        std::unique_lock<std::mutex> lk(mtx_);
        while (!aborted_) {
            cv_.wait(lk, [&]() {
                return aborted_ || (counts_[RES_KILN] >= 1 && counts_[RES_FULL2] >= 1);
            });
            if (aborted_) {
                return 0;
            }
            if (counts_[RES_FULL2] >= target_k) {
                counts_[RES_KILN] -= 1;
                counts_[RES_FULL2] -= target_k;
                return target_k;
            }

            cv_.wait_for(lk, std::chrono::milliseconds(max_wait_ms), [&]() {
                return aborted_ || (counts_[RES_KILN] >= 1 && counts_[RES_FULL2] >= target_k);
            });
            if (aborted_) {
                return 0;
            }
            if (counts_[RES_KILN] >= 1 && counts_[RES_FULL2] >= 1) {
                const int got = std::min(target_k, counts_[RES_FULL2]);
                counts_[RES_KILN] -= 1;
                counts_[RES_FULL2] -= got;
                return got;
            }
        }
        return 0;
    }

    void ssignal(std::initializer_list<std::pair<int, int>> rels) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto &pr : rels) {
                counts_[static_cast<size_t>(pr.first)] += pr.second;
            }
        }
        cv_.notify_all();
    }

    void abortAll() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            aborted_ = true;
        }
        cv_.notify_all();
    }

private:
    bool canAcquireAllLocked(std::initializer_list<std::pair<int, int>> reqs) const {
        for (const auto &pr : reqs) {
            if (counts_[static_cast<size_t>(pr.first)] < pr.second) {
                return false;
            }
        }
        return true;
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::array<int, RES_COUNT> counts_{};
    bool aborted_ = false;
};

struct WorkerSlot {
    uint32_t uid = 0;
    WorkerRole role = WorkerRole::A_Shape;
    std::atomic<int> state{static_cast<int>(WorkerState::Idle)};
    std::atomic<uint64_t> current_item_id{0};
    std::atomic<uint64_t> completed_count{0};
};

class AndSemaphoreSetEngine final : public ISyncEngine {
public:
    AndSemaphoreSetEngine() = default;
    ~AndSemaphoreSetEngine() override {
        stop();
    }

    std::string name() const override {
        return "AND型信号量集(Swait)";
    }

    bool start(const SimConfig &cfg, std::string &err_msg) override {
        if (!cfg.validate(err_msg)) {
            return false;
        }
        stop();

        std::lock_guard<std::mutex> lk(lifecycle_mtx_);
        cfg_ = cfg;
        recorder_.reset(cfg_.enable_trace, cfg_.max_trace_events);

        arbitrator_ = createKnifeArbitrator(cfg_);
        kiln_policy_ = createKilnBatchPolicy(cfg_);
        if (arbitrator_) arbitrator_->reset();
        if (kiln_policy_) kiln_policy_->reset();

        buf1_.clear();
        buf2_.clear();
        b1_count_.store(0, std::memory_order_relaxed);
        b2_count_.store(0, std::memory_order_relaxed);
        blocked_a_.store(0, std::memory_order_relaxed);
        blocked_b_.store(0, std::memory_order_relaxed);
        blocked_c_.store(0, std::memory_order_relaxed);
        knife_holder_uid_.store(-1, std::memory_order_relaxed);
        kiln_holder_uid_.store(-1, std::memory_order_relaxed);
        kiln_current_batch_.store(0, std::memory_order_relaxed);
        b1_total_put_.store(0, std::memory_order_relaxed);
        b1_total_take_.store(0, std::memory_order_relaxed);
        b2_total_put_.store(0, std::memory_order_relaxed);
        b2_total_take_.store(0, std::memory_order_relaxed);
        total_finished_items_.store(0, std::memory_order_relaxed);
        next_item_id_.store(1, std::memory_order_relaxed);

        // 初始化 7 维信号量向量：{empty1=m, full1=0, knife=1, empty2=n, full2=0, mutex2=1, kiln=1}
        sem_set_.init({cfg_.buffer1_cap, 0, 1, cfg_.buffer2_cap, 0, 1, 1});

        total_workers_ = static_cast<size_t>(cfg_.num_a + cfg_.num_b + cfg_.num_c);
        slots_ = std::make_unique<WorkerSlot[]>(total_workers_);
        size_t idx = 0;
        for (int i = 0; i < cfg_.num_a; ++i, ++idx) {
            slots_[idx].uid = static_cast<uint32_t>(i);
            slots_[idx].role = WorkerRole::A_Shape;
        }
        for (int i = 0; i < cfg_.num_b; ++i, ++idx) {
            slots_[idx].uid = static_cast<uint32_t>(100 + i);
            slots_[idx].role = WorkerRole::B_Refine;
        }
        for (int i = 0; i < cfg_.num_c; ++i, ++idx) {
            slots_[idx].uid = static_cast<uint32_t>(200 + i);
            slots_[idx].role = WorkerRole::C_Kiln;
        }

        {
            std::lock_guard<std::mutex> clk(ctrl_mtx_);
            start_tp_ = std::chrono::steady_clock::now();
            pause_tp_ = start_tp_;
            accumulated_paused_us_ = 0;
            frozen_elapsed_sec_ = 0.0;
            is_paused_.store(false, std::memory_order_relaxed);
            stop_requested_.store(false, std::memory_order_relaxed);
        }

        alive_workers_.store(static_cast<int>(total_workers_), std::memory_order_relaxed);
        is_running_.store(true, std::memory_order_release);

        worker_threads_.clear();
        worker_threads_.reserve(total_workers_);
        idx = 0;
        for (int i = 0; i < cfg_.num_a; ++i, ++idx) {
            worker_threads_.emplace_back(&AndSemaphoreSetEngine::runWorkerA, this, idx);
        }
        for (int i = 0; i < cfg_.num_b; ++i, ++idx) {
            worker_threads_.emplace_back(&AndSemaphoreSetEngine::runWorkerB, this, idx);
        }
        for (int i = 0; i < cfg_.num_c; ++i, ++idx) {
            worker_threads_.emplace_back(&AndSemaphoreSetEngine::runWorkerC, this, idx);
        }

        watchdog_thread_ = std::thread(&AndSemaphoreSetEngine::runWatchdog, this);
        return true;
    }

    void pause() override {
        if (!is_running_.load(std::memory_order_acquire) || stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> clk(ctrl_mtx_);
        if (!is_paused_.load(std::memory_order_relaxed)) {
            pause_tp_ = std::chrono::steady_clock::now();
            is_paused_.store(true, std::memory_order_release);
        }
    }

    void resume() override {
        {
            std::lock_guard<std::mutex> clk(ctrl_mtx_);
            if (is_paused_.load(std::memory_order_relaxed)) {
                const auto now = std::chrono::steady_clock::now();
                accumulated_paused_us_ +=
                    std::chrono::duration_cast<std::chrono::microseconds>(now - pause_tp_).count();
                is_paused_.store(false, std::memory_order_release);
            }
        }
        ctrl_cv_.notify_all();
    }

    void stop() override {
        requestStopInternal();

        std::lock_guard<std::mutex> lk(lifecycle_mtx_);
        if (watchdog_thread_.joinable()) {
            watchdog_thread_.join();
        }
        for (auto &t : worker_threads_) {
            if (t.joinable()) {
                t.join();
            }
        }
        worker_threads_.clear();
        is_running_.store(false, std::memory_order_release);
    }

    bool isRunning() const override {
        return is_running_.load(std::memory_order_acquire);
    }

    RuntimeSnapshot getSnapshot() const override {
        RuntimeSnapshot s;
        s.is_running = is_running_.load(std::memory_order_acquire);
        s.is_paused = is_paused_.load(std::memory_order_acquire) && s.is_running;
        s.elapsed_sec = currentActiveElapsedSec();

        s.b1_cap = cfg_.buffer1_cap;
        s.b1_count = b1_count_.load(std::memory_order_acquire);
        s.b1_free = std::max(0, s.b1_cap - s.b1_count);

        s.b2_cap = cfg_.buffer2_cap;
        s.b2_count = b2_count_.load(std::memory_order_acquire);
        s.b2_free = std::max(0, s.b2_cap - s.b2_count);

        s.blocked_a = blocked_a_.load(std::memory_order_acquire);
        s.blocked_b = blocked_b_.load(std::memory_order_acquire);
        s.blocked_c = blocked_c_.load(std::memory_order_acquire);
        s.blocked_total = s.blocked_a + s.blocked_b + s.blocked_c;

        s.knife_holder_uid = knife_holder_uid_.load(std::memory_order_acquire);
        s.kiln_holder_uid = kiln_holder_uid_.load(std::memory_order_acquire);
        s.kiln_current_batch = kiln_current_batch_.load(std::memory_order_acquire);

        s.b1_total_put = b1_total_put_.load(std::memory_order_acquire);
        s.b1_total_take = b1_total_take_.load(std::memory_order_acquire);
        s.b2_total_put = b2_total_put_.load(std::memory_order_acquire);
        s.b2_total_take = b2_total_take_.load(std::memory_order_acquire);
        s.total_finished_items = total_finished_items_.load(std::memory_order_acquire);

        s.workers.reserve(total_workers_);
        if (slots_) {
            for (size_t i = 0; i < total_workers_; ++i) {
                WorkerRuntimeInfo info;
                info.worker_uid = slots_[i].uid;
                info.role = slots_[i].role;
                info.state = static_cast<WorkerState>(slots_[i].state.load(std::memory_order_acquire));
                info.current_item_id = slots_[i].current_item_id.load(std::memory_order_acquire);
                info.completed_count = slots_[i].completed_count.load(std::memory_order_acquire);
                s.workers.push_back(info);
            }
        }
        return s;
    }

    const EventRecorder &getRecorder() const override {
        return recorder_;
    }

    SimConfig getConfig() const override {
        return cfg_;
    }

private:
    void requestStopInternal() {
        bool already = false;
        {
            std::lock_guard<std::mutex> clk(ctrl_mtx_);
            already = stop_requested_.exchange(true, std::memory_order_acq_rel);
        }
        sem_set_.abortAll();
        if (!already && arbitrator_) {
            arbitrator_->abortAll();
        }
        ctrl_cv_.notify_all();
    }

    int64_t currentActiveElapsedUsLocked() const {
        const auto end_tp = is_paused_.load(std::memory_order_relaxed)
                                ? pause_tp_
                                : std::chrono::steady_clock::now();
        const int64_t wall_us =
            std::chrono::duration_cast<std::chrono::microseconds>(end_tp - start_tp_).count();
        return std::max<int64_t>(0, wall_us - accumulated_paused_us_);
    }

    double currentActiveElapsedSec() const {
        std::lock_guard<std::mutex> clk(ctrl_mtx_);
        if (!is_running_.load(std::memory_order_acquire)) {
            return frozen_elapsed_sec_;
        }
        return static_cast<double>(currentActiveElapsedUsLocked()) / 1e6;
    }

    BufferLevels currentLevels() const {
        BufferLevels lv;
        lv.b1_count = b1_count_.load(std::memory_order_acquire);
        lv.b1_cap = cfg_.buffer1_cap;
        lv.b2_count = b2_count_.load(std::memory_order_acquire);
        lv.b2_cap = cfg_.buffer2_cap;
        return lv;
    }

    int totalBlocked() const {
        return blocked_a_.load(std::memory_order_relaxed) +
               blocked_b_.load(std::memory_order_relaxed) +
               blocked_c_.load(std::memory_order_relaxed);
    }

    void recordEvent(const WorkerSlot &slot, EventType type, uint64_t item_id = 0, int extra_val = 0) {
        recorder_.record(slot.uid,
                         slot.role,
                         type,
                         item_id,
                         b1_count_.load(std::memory_order_acquire),
                         b2_count_.load(std::memory_order_acquire),
                         totalBlocked(),
                         extra_val);
    }

    bool waitIfPaused(WorkerSlot &slot) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return false;
        }
        if (!is_paused_.load(std::memory_order_acquire)) {
            return true;
        }
        std::unique_lock<std::mutex> clk(ctrl_mtx_);
        if (!is_paused_.load(std::memory_order_relaxed)) {
            return !stop_requested_.load(std::memory_order_relaxed);
        }
        const int prev_state = slot.state.exchange(static_cast<int>(WorkerState::Paused), std::memory_order_acq_rel);
        ctrl_cv_.wait(clk, [this]() {
            return !is_paused_.load(std::memory_order_relaxed) ||
                   stop_requested_.load(std::memory_order_relaxed);
        });
        if (stop_requested_.load(std::memory_order_relaxed)) {
            return false;
        }
        slot.state.store(prev_state, std::memory_order_release);
        return true;
    }

    bool interruptibleWorkMs(double ms) {
        const int64_t wait_us = std::max<int64_t>(500, std::llround(ms * 1000.0));
        std::unique_lock<std::mutex> clk(ctrl_mtx_);
        return ctrl_cv_.wait_for(clk, std::chrono::microseconds(wait_us), [this]() {
            return stop_requested_.load(std::memory_order_relaxed);
        });
    }

    double sampleDurationMs(double base_ms, std::mt19937 &rng) const {
        if (!cfg_.random_interval) {
            return base_ms;
        }
        std::uniform_real_distribution<double> dist(0.5, 1.5);
        return base_ms * dist(rng);
    }

    bool acquireKnifeForWorker(WorkerSlot &slot, std::atomic<int> &role_blocked_counter) {
        slot.state.store(static_cast<int>(WorkerState::WaitingKnife), std::memory_order_release);
        role_blocked_counter.fetch_add(1, std::memory_order_acq_rel);
        recordEvent(slot, EventType::WaitKnifeStart, slot.current_item_id.load(std::memory_order_relaxed));

        bool ok = false;
        if (cfg_.knife_policy == KnifePolicy::BackpressureAging && arbitrator_) {
            ok = !stop_requested_.load(std::memory_order_acquire) &&
                 arbitrator_->acquireKnife(slot.role, slot.uid, currentLevels());
            if (ok && stop_requested_.load(std::memory_order_acquire)) {
                arbitrator_->releaseKnife(currentLevels());
                ok = false;
            }
        } else {
            ok = sem_set_.swait({{RES_KNIFE, 1}}, -1);
        }

        role_blocked_counter.fetch_sub(1, std::memory_order_acq_rel);
        recordEvent(slot, EventType::WaitKnifeEnd, slot.current_item_id.load(std::memory_order_relaxed));
        return ok;
    }

    void releaseKnifeFromWorker(bool also_release_empty1 = false) {
        if (cfg_.knife_policy == KnifePolicy::BackpressureAging && arbitrator_) {
            arbitrator_->releaseKnife(currentLevels());
            if (also_release_empty1) {
                sem_set_.ssignal({{RES_EMPTY1, 1}});
            }
        } else {
            if (also_release_empty1) {
                sem_set_.ssignal({{RES_KNIFE, 1}, {RES_EMPTY1, 1}});
            } else {
                sem_set_.ssignal({{RES_KNIFE, 1}});
            }
        }
    }

    void markWorkerExited(WorkerSlot &slot) {
        slot.current_item_id.store(0, std::memory_order_release);
        slot.state.store(static_cast<int>(WorkerState::Stopped), std::memory_order_release);
        if (alive_workers_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            ctrl_cv_.notify_all();
        }
    }

    void runWatchdog() {
        std::unique_lock<std::mutex> clk(ctrl_mtx_);
        while (!stop_requested_.load(std::memory_order_relaxed)) {
            if (cfg_.duration_sec > 0) {
                const int64_t active_us = currentActiveElapsedUsLocked();
                if (active_us >= static_cast<int64_t>(cfg_.duration_sec) * 1000000LL) {
                    clk.unlock();
                    requestStopInternal();
                    clk.lock();
                    break;
                }
            }
            ctrl_cv_.wait_for(clk, std::chrono::milliseconds(10));
        }

        ctrl_cv_.wait(clk, [this]() {
            return alive_workers_.load(std::memory_order_acquire) <= 0;
        });

        if (is_paused_.load(std::memory_order_relaxed)) {
            is_paused_.store(false, std::memory_order_relaxed);
        }
        frozen_elapsed_sec_ = static_cast<double>(currentActiveElapsedUsLocked()) / 1e6;
        is_running_.store(false, std::memory_order_release);
    }

    // 工人 A：Swait(EMPTY1) -> 抢泥塑刀 -> 塑形 + 入 Buffer1 -> Ssignal(KNIFE, FULL1)
    void runWorkerA(size_t slot_idx) {
        WorkerSlot &slot = slots_[slot_idx];
        std::mt19937 rng(cfg_.random_seed + slot.uid * 1009u);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!waitIfPaused(slot)) break;

            slot.state.store(static_cast<int>(WorkerState::WaitingBuffer), std::memory_order_release);
            blocked_a_.fetch_add(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferStart);
            const bool got_slot = sem_set_.swait({{RES_EMPTY1, 1}}, -1);
            blocked_a_.fetch_sub(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferEnd);
            if (!got_slot) break;

            if (!waitIfPaused(slot)) {
                sem_set_.ssignal({{RES_EMPTY1, 1}});
                break;
            }

            if (!acquireKnifeForWorker(slot, blocked_a_)) {
                sem_set_.ssignal({{RES_EMPTY1, 1}});
                break;
            }

            PotteryItem item;
            item.id = next_item_id_.fetch_add(1, std::memory_order_relaxed);
            item.created_us = recorder_.nowUs();

            slot.current_item_id.store(item.id, std::memory_order_release);
            slot.state.store(static_cast<int>(WorkerState::WorkingKnife), std::memory_order_release);
            knife_holder_uid_.store(static_cast<int>(slot.uid), std::memory_order_release);
            const int64_t t_knife_start = item.created_us;
            recordEvent(slot, EventType::KnifeAcquire, item.id);

            const bool stopped = interruptibleWorkMs(sampleDurationMs(cfg_.time_a_ms, rng));
            const int64_t t_knife_end = recorder_.nowUs();
            recorder_.addKnifeBusyUs(t_knife_end - t_knife_start);

            if (stopped) {
                knife_holder_uid_.store(-1, std::memory_order_release);
                recordEvent(slot, EventType::KnifeRelease, item.id);
                releaseKnifeFromWorker(false);
                sem_set_.ssignal({{RES_EMPTY1, 1}});
                break;
            }

            item.enter_b1_us = t_knife_end;
            buf1_.push_back(item);
            b1_count_.store(static_cast<int>(buf1_.size()), std::memory_order_release);
            b1_total_put_.fetch_add(1, std::memory_order_release);
            slot.completed_count.fetch_add(1, std::memory_order_release);
            recordEvent(slot, EventType::Buffer1Put, item.id);

            knife_holder_uid_.store(-1, std::memory_order_release);
            slot.current_item_id.store(0, std::memory_order_release);
            slot.state.store(static_cast<int>(WorkerState::Idle), std::memory_order_release);
            recordEvent(slot, EventType::KnifeRelease, item.id);
            releaseKnifeFromWorker(false);
            sem_set_.ssignal({{RES_FULL1, 1}});
        }

        markWorkerExited(slot);
    }

    // 工人 B：一步原子 Swait({{FULL1, 1}, {EMPTY2, 1}}) -> 抢泥塑刀 -> 取 Buffer1 + 精修 -> 放刀并释放 EMPTY1 -> 放入 Buffer2
    void runWorkerB(size_t slot_idx) {
        WorkerSlot &slot = slots_[slot_idx];
        std::mt19937 rng(cfg_.random_seed + slot.uid * 1009u);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!waitIfPaused(slot)) break;

            // 课本 AND 型信号量核心亮点 1：一步原子申请 FULL1 与 EMPTY2 双条件
            slot.state.store(static_cast<int>(WorkerState::WaitingBuffer), std::memory_order_release);
            blocked_b_.fetch_add(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferStart);
            const bool got_buffers = sem_set_.swait({{RES_FULL1, 1}, {RES_EMPTY2, 1}}, -1);
            blocked_b_.fetch_sub(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferEnd);
            if (!got_buffers) break;

            if (!waitIfPaused(slot)) {
                sem_set_.ssignal({{RES_FULL1, 1}, {RES_EMPTY2, 1}});
                break;
            }

            if (!acquireKnifeForWorker(slot, blocked_b_)) {
                sem_set_.ssignal({{RES_FULL1, 1}, {RES_EMPTY2, 1}});
                break;
            }

            PotteryItem item = buf1_.front();
            buf1_.pop_front();
            const int64_t t_knife_start = recorder_.nowUs();
            item.leave_b1_us = t_knife_start;
            b1_count_.store(static_cast<int>(buf1_.size()), std::memory_order_release);
            b1_total_take_.fetch_add(1, std::memory_order_release);

            slot.current_item_id.store(item.id, std::memory_order_release);
            slot.state.store(static_cast<int>(WorkerState::WorkingKnife), std::memory_order_release);
            knife_holder_uid_.store(static_cast<int>(slot.uid), std::memory_order_release);
            recordEvent(slot, EventType::KnifeAcquire, item.id);
            recordEvent(slot, EventType::Buffer1Take, item.id);

            const bool stopped = interruptibleWorkMs(sampleDurationMs(cfg_.time_b_ms, rng));
            const int64_t t_knife_end = recorder_.nowUs();
            recorder_.addKnifeBusyUs(t_knife_end - t_knife_start);

            knife_holder_uid_.store(-1, std::memory_order_release);
            recordEvent(slot, EventType::KnifeRelease, item.id);
            releaseKnifeFromWorker(true); // 归还泥塑刀 + EMPTY1

            if (stopped) {
                sem_set_.ssignal({{RES_EMPTY2, 1}});
                break;
            }

            if (!sem_set_.swait({{RES_MUTEX2, 1}}, -1)) {
                sem_set_.ssignal({{RES_EMPTY2, 1}});
                break;
            }
            item.enter_b2_us = recorder_.nowUs();
            buf2_.push_back(item);
            b2_count_.store(static_cast<int>(buf2_.size()), std::memory_order_release);
            b2_total_put_.fetch_add(1, std::memory_order_release);
            slot.completed_count.fetch_add(1, std::memory_order_release);
            recordEvent(slot, EventType::Buffer2Put, item.id);

            if (kiln_policy_) {
                std::lock_guard<std::mutex> plk(policy_mtx_);
                kiln_policy_->onBuffer2Arrival(item.enter_b2_us);
            }
            // 原子归还 MUTEX2 并通知 FULL2 +1
            sem_set_.ssignal({{RES_MUTEX2, 1}, {RES_FULL2, 1}});

            slot.current_item_id.store(0, std::memory_order_release);
            slot.state.store(static_cast<int>(WorkerState::Idle), std::memory_order_release);
        }

        markWorkerExited(slot);
    }

    // 工人 C：一步原子 Swait({{KILN, 1}, {FULL2, target_k}}) 一次取走一窑陶器并入窑烧制
    void runWorkerC(size_t slot_idx) {
        WorkerSlot &slot = slots_[slot_idx];
        std::mt19937 rng(cfg_.random_seed + slot.uid * 1009u);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!waitIfPaused(slot)) break;

            int target_k = cfg_.kiln_batch_k;
            int max_wait_ms = -1;
            if (kiln_policy_) {
                std::lock_guard<std::mutex> plk(policy_mtx_);
                kiln_policy_->decideBatch(b2_count_.load(std::memory_order_acquire),
                                          recorder_.nowUs(),
                                          target_k,
                                          max_wait_ms);
            }
            target_k = std::clamp(target_k, 1, cfg_.kiln_batch_k);

            // 课本 AND 型信号量核心亮点 2：一步原子申请窑使用权 + target_k 件陶器（支持超时降级批次）
            slot.state.store(static_cast<int>(WorkerState::WaitingKiln), std::memory_order_release);
            blocked_c_.fetch_add(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitKilnStart);
            recordEvent(slot, EventType::WaitBufferStart);

            const int got = sem_set_.swaitKilnBatch(target_k, max_wait_ms);

            blocked_c_.fetch_sub(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferEnd);
            recordEvent(slot, EventType::WaitKilnEnd);

            if (got <= 0) {
                break;
            }

            if (!sem_set_.swait({{RES_MUTEX2, 1}}, -1)) {
                sem_set_.ssignal({{RES_KILN, 1}, {RES_FULL2, got}});
                break;
            }

            std::vector<PotteryItem> batch;
            batch.reserve(static_cast<size_t>(got));
            const int64_t leave_ts = recorder_.nowUs();
            for (int i = 0; i < got; ++i) {
                PotteryItem it = buf2_.front();
                buf2_.pop_front();
                it.leave_b2_us = leave_ts;
                batch.push_back(it);
                b2_count_.store(static_cast<int>(buf2_.size()), std::memory_order_release);
                b2_total_take_.fetch_add(1, std::memory_order_release);
                recordEvent(slot, EventType::Buffer2Take, it.id);
            }
            // 原子释放 MUTEX2 与 got 个 EMPTY2 空位
            sem_set_.ssignal({{RES_MUTEX2, 1}, {RES_EMPTY2, got}});

            // 入窑烧制
            const uint64_t lead_id = batch.front().id;
            kiln_holder_uid_.store(static_cast<int>(slot.uid), std::memory_order_release);
            kiln_current_batch_.store(got, std::memory_order_release);
            slot.current_item_id.store(lead_id, std::memory_order_release);
            slot.state.store(static_cast<int>(WorkerState::WorkingKiln), std::memory_order_release);

            const int64_t t_fire_start = recorder_.nowUs();
            recordEvent(slot, EventType::KilnFireStart, lead_id, got);

            const bool stopped = interruptibleWorkMs(sampleDurationMs(cfg_.time_c_ms, rng));
            const int64_t t_fire_end = recorder_.nowUs();
            recorder_.addKilnBusyUs(t_fire_end - t_fire_start);

            if (!stopped) {
                for (auto &it : batch) {
                    it.finished_us = t_fire_end;
                    recorder_.recordCompletedItem(it);
                }
                total_finished_items_.fetch_add(static_cast<uint64_t>(got), std::memory_order_release);
                slot.completed_count.fetch_add(static_cast<uint64_t>(got), std::memory_order_release);
            }

            kiln_current_batch_.store(0, std::memory_order_release);
            kiln_holder_uid_.store(-1, std::memory_order_release);
            slot.current_item_id.store(0, std::memory_order_release);
            slot.state.store(static_cast<int>(WorkerState::Idle), std::memory_order_release);
            recordEvent(slot, EventType::KilnFireEnd, lead_id, stopped ? 0 : got);

            sem_set_.ssignal({{RES_KILN, 1}});
            if (stopped) break;
        }

        markWorkerExited(slot);
    }

private:
    SimConfig cfg_;
    EventRecorder recorder_;
    AndSemaphoreSet sem_set_;

    std::unique_ptr<IKnifeArbitrator> arbitrator_;
    std::unique_ptr<IKilnBatchPolicy> kiln_policy_;
    std::mutex policy_mtx_;

    std::deque<PotteryItem> buf1_;
    std::deque<PotteryItem> buf2_;

    std::atomic<int> b1_count_{0};
    std::atomic<int> b2_count_{0};
    std::atomic<int> blocked_a_{0};
    std::atomic<int> blocked_b_{0};
    std::atomic<int> blocked_c_{0};
    std::atomic<int> knife_holder_uid_{-1};
    std::atomic<int> kiln_holder_uid_{-1};
    std::atomic<int> kiln_current_batch_{0};

    std::atomic<uint64_t> b1_total_put_{0};
    std::atomic<uint64_t> b1_total_take_{0};
    std::atomic<uint64_t> b2_total_put_{0};
    std::atomic<uint64_t> b2_total_take_{0};
    std::atomic<uint64_t> total_finished_items_{0};
    std::atomic<uint64_t> next_item_id_{1};

    size_t total_workers_ = 0;
    std::unique_ptr<WorkerSlot[]> slots_;
    std::vector<std::thread> worker_threads_;
    std::thread watchdog_thread_;

    std::mutex lifecycle_mtx_;
    mutable std::mutex ctrl_mtx_;
    std::condition_variable ctrl_cv_;
    std::atomic<int> alive_workers_{0};
    std::atomic<bool> is_running_{false};
    std::atomic<bool> stop_requested_{false};

    std::chrono::steady_clock::time_point start_tp_{};
    std::chrono::steady_clock::time_point pause_tp_{};
    int64_t accumulated_paused_us_ = 0;
    double frozen_elapsed_sec_ = 0.0;
    std::atomic<bool> is_paused_{false};
};

} // namespace

std::unique_ptr<ISyncEngine> createAndSemaphoreSetEngine() {
    return std::make_unique<AndSemaphoreSetEngine>();
}

} // namespace pottery
