#include "common/i_sync_engine.h"
#include "common/i_scheduler.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace pottery {

namespace {

struct WorkerSlot {
    uint32_t uid = 0;
    WorkerRole role = WorkerRole::A_Shape;
    std::atomic<int> state{static_cast<int>(WorkerState::Idle)};
    std::atomic<uint64_t> current_item_id{0};
    std::atomic<uint64_t> completed_count{0};
};

class WinSemaphoreEngine final : public ISyncEngine {
public:
    WinSemaphoreEngine() = default;
    ~WinSemaphoreEngine() override {
        stop();
    }

    std::string name() const override {
        return "Windows原生最少信号量";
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

        // 严格最少 7 个 Windows 原生信号量（泥塑刀兼任 Buffer1 互斥，绝不多建 mutex1）
        const LONG m = static_cast<LONG>(cfg_.buffer1_cap);
        const LONG n = static_cast<LONG>(cfg_.buffer2_cap);
        sem_empty1_ = CreateSemaphoreW(nullptr, m, m, nullptr);
        sem_full1_  = CreateSemaphoreW(nullptr, 0, m, nullptr);
        sem_knife_  = CreateSemaphoreW(nullptr, 1, 1, nullptr);
        sem_empty2_ = CreateSemaphoreW(nullptr, n, n, nullptr);
        sem_full2_  = CreateSemaphoreW(nullptr, 0, n, nullptr);
        sem_mutex2_ = CreateSemaphoreW(nullptr, 1, 1, nullptr);
        sem_kiln_   = CreateSemaphoreW(nullptr, 1, 1, nullptr);

        stop_event_   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        resume_event_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);

        if (!sem_empty1_ || !sem_full1_ || !sem_knife_ ||
            !sem_empty2_ || !sem_full2_ || !sem_mutex2_ || !sem_kiln_ ||
            !stop_event_ || !resume_event_) {
            closeAllHandles();
            err_msg = "创建 Windows 内核信号量或事件句柄失败";
            return false;
        }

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
            std::lock_guard<std::mutex> tlk(time_mtx_);
            start_tp_ = std::chrono::steady_clock::now();
            pause_tp_ = start_tp_;
            accumulated_paused_us_ = 0;
            frozen_elapsed_sec_ = 0.0;
            is_paused_.store(false, std::memory_order_relaxed);
        }

        stop_requested_.store(false, std::memory_order_relaxed);
        alive_workers_.store(static_cast<int>(total_workers_), std::memory_order_relaxed);
        is_running_.store(true, std::memory_order_release);

        worker_threads_.clear();
        worker_threads_.reserve(total_workers_);
        idx = 0;
        for (int i = 0; i < cfg_.num_a; ++i, ++idx) {
            worker_threads_.emplace_back(&WinSemaphoreEngine::runWorkerA, this, idx);
        }
        for (int i = 0; i < cfg_.num_b; ++i, ++idx) {
            worker_threads_.emplace_back(&WinSemaphoreEngine::runWorkerB, this, idx);
        }
        for (int i = 0; i < cfg_.num_c; ++i, ++idx) {
            worker_threads_.emplace_back(&WinSemaphoreEngine::runWorkerC, this, idx);
        }

        watchdog_thread_ = std::thread(&WinSemaphoreEngine::runWatchdog, this);
        return true;
    }

    void pause() override {
        if (!is_running_.load(std::memory_order_acquire) || stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> tlk(time_mtx_);
        if (!is_paused_.load(std::memory_order_relaxed)) {
            pause_tp_ = std::chrono::steady_clock::now();
            is_paused_.store(true, std::memory_order_release);
            if (resume_event_) {
                ResetEvent(resume_event_);
            }
        }
    }

    void resume() override {
        std::lock_guard<std::mutex> tlk(time_mtx_);
        if (is_paused_.load(std::memory_order_relaxed)) {
            const auto now = std::chrono::steady_clock::now();
            accumulated_paused_us_ +=
                std::chrono::duration_cast<std::chrono::microseconds>(now - pause_tp_).count();
            is_paused_.store(false, std::memory_order_release);
            if (resume_event_) {
                SetEvent(resume_event_);
            }
        }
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
        closeAllHandles();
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
    enum class WaitStatus { Acquired, Timeout, Stopped };

    void requestStopInternal() {
        const bool already = stop_requested_.exchange(true, std::memory_order_acq_rel);
        if (stop_event_) {
            SetEvent(stop_event_);
        }
        if (resume_event_) {
            SetEvent(resume_event_);
        }
        if (!already && arbitrator_) {
            arbitrator_->abortAll();
        }
        done_cv_.notify_all();
    }

    void closeHandleSafe(HANDLE &h) {
        if (h != nullptr) {
            CloseHandle(h);
            h = nullptr;
        }
    }

    void closeAllHandles() {
        closeHandleSafe(sem_empty1_);
        closeHandleSafe(sem_full1_);
        closeHandleSafe(sem_knife_);
        closeHandleSafe(sem_empty2_);
        closeHandleSafe(sem_full2_);
        closeHandleSafe(sem_mutex2_);
        closeHandleSafe(sem_kiln_);
        closeHandleSafe(stop_event_);
        closeHandleSafe(resume_event_);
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
        std::lock_guard<std::mutex> tlk(time_mtx_);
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

    // stop_event_ 置于 handles[0]：若停止与信号量同时就绪，Win32 优先返回 index 0，绝不误扣信号量
    WaitStatus waitSemaphore(HANDLE sem, DWORD timeout_ms) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return WaitStatus::Stopped;
        }
        HANDLE handles[2] = {stop_event_, sem};
        const DWORD rc = WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
        if (rc == WAIT_OBJECT_0 + 1) {
            return WaitStatus::Acquired;
        }
        if (rc == WAIT_TIMEOUT) {
            return stop_requested_.load(std::memory_order_acquire) ? WaitStatus::Stopped : WaitStatus::Timeout;
        }
        return WaitStatus::Stopped;
    }

    bool waitIfPaused(WorkerSlot &slot) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return false;
        }
        if (WaitForSingleObject(resume_event_, 0) == WAIT_OBJECT_0) {
            return !stop_requested_.load(std::memory_order_acquire);
        }
        const int prev_state = slot.state.exchange(static_cast<int>(WorkerState::Paused), std::memory_order_acq_rel);
        HANDLE handles[2] = {stop_event_, resume_event_};
        const DWORD rc = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (rc == WAIT_OBJECT_0 + 1 && !stop_requested_.load(std::memory_order_acquire)) {
            slot.state.store(prev_state, std::memory_order_release);
            return true;
        }
        return false;
    }

    // 可中断工作耗时模拟：严禁 Sleep(ms) 睡死，收到 stop_event_ 在数毫秒内立即唤醒
    bool interruptibleWorkMs(double ms) {
        const DWORD wait_ms = static_cast<DWORD>(std::max<long long>(1LL, std::llround(ms)));
        const DWORD rc = WaitForSingleObject(stop_event_, wait_ms);
        return (rc != WAIT_TIMEOUT) || stop_requested_.load(std::memory_order_acquire);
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
            ok = (waitSemaphore(sem_knife_, INFINITE) == WaitStatus::Acquired);
        }

        role_blocked_counter.fetch_sub(1, std::memory_order_acq_rel);
        recordEvent(slot, EventType::WaitKnifeEnd, slot.current_item_id.load(std::memory_order_relaxed));
        return ok;
    }

    void releaseKnifeFromWorker() {
        if (cfg_.knife_policy == KnifePolicy::BackpressureAging && arbitrator_) {
            arbitrator_->releaseKnife(currentLevels());
        } else {
            ReleaseSemaphore(sem_knife_, 1, nullptr);
        }
    }

    void markWorkerExited(WorkerSlot &slot) {
        slot.current_item_id.store(0, std::memory_order_release);
        slot.state.store(static_cast<int>(WorkerState::Stopped), std::memory_order_release);
        if (alive_workers_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            done_cv_.notify_all();
        }
    }

    void runWatchdog() {
        std::unique_lock<std::mutex> lk(watchdog_mtx_);
        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (cfg_.duration_sec > 0) {
                int64_t active_us = 0;
                {
                    std::lock_guard<std::mutex> tlk(time_mtx_);
                    active_us = currentActiveElapsedUsLocked();
                }
                if (active_us >= static_cast<int64_t>(cfg_.duration_sec) * 1000000LL) {
                    requestStopInternal();
                    break;
                }
            }
            done_cv_.wait_for(lk, std::chrono::milliseconds(10));
        }

        done_cv_.wait(lk, [this]() {
            return alive_workers_.load(std::memory_order_acquire) <= 0;
        });

        {
            std::lock_guard<std::mutex> tlk(time_mtx_);
            if (is_paused_.load(std::memory_order_relaxed)) {
                is_paused_.store(false, std::memory_order_relaxed);
            }
            frozen_elapsed_sec_ = static_cast<double>(currentActiveElapsedUsLocked()) / 1e6;
        }
        is_running_.store(false, std::memory_order_release);
    }

    // 工人 A：P(empty1) -> 抢泥塑刀 -> 塑形耗时 + 放入 Buffer1 -> 放刀 -> V(full1)
    void runWorkerA(size_t slot_idx) {
        WorkerSlot &slot = slots_[slot_idx];
        std::mt19937 rng(cfg_.random_seed + slot.uid * 1009u);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!waitIfPaused(slot)) break;

            // 1. P(empty1)
            slot.state.store(static_cast<int>(WorkerState::WaitingBuffer), std::memory_order_release);
            blocked_a_.fetch_add(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferStart);
            const WaitStatus ws = waitSemaphore(sem_empty1_, INFINITE);
            blocked_a_.fetch_sub(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferEnd);
            if (ws != WaitStatus::Acquired) break;

            if (!waitIfPaused(slot)) {
                ReleaseSemaphore(sem_empty1_, 1, nullptr);
                break;
            }

            // 2. 抢泥塑刀（同时取得 Buffer1 独占访问权）
            if (!acquireKnifeForWorker(slot, blocked_a_)) {
                ReleaseSemaphore(sem_empty1_, 1, nullptr);
                break;
            }

            // 3. 持刀临界区：塑形 + 放入 Buffer1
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
                releaseKnifeFromWorker();
                ReleaseSemaphore(sem_empty1_, 1, nullptr);
                break;
            }

            item.enter_b1_us = t_knife_end;
            buf1_.push_back(item);
            b1_count_.store(static_cast<int>(buf1_.size()), std::memory_order_release);
            b1_total_put_.fetch_add(1, std::memory_order_release);
            slot.completed_count.fetch_add(1, std::memory_order_release);
            recordEvent(slot, EventType::Buffer1Put, item.id);

            // 4. 放刀 -> V(full1)
            knife_holder_uid_.store(-1, std::memory_order_release);
            slot.current_item_id.store(0, std::memory_order_release);
            slot.state.store(static_cast<int>(WorkerState::Idle), std::memory_order_release);
            recordEvent(slot, EventType::KnifeRelease, item.id);
            releaseKnifeFromWorker();

            ReleaseSemaphore(sem_full1_, 1, nullptr);
        }

        markWorkerExited(slot);
    }

    // 工人 B：P(full1) -> P(empty2) -> 抢泥塑刀 -> 从 Buffer1 取出 + 精修 -> 放刀 -> V(empty1) -> P(mutex2) -> 放 Buffer2 -> V(mutex2) -> V(full2)
    void runWorkerB(size_t slot_idx) {
        WorkerSlot &slot = slots_[slot_idx];
        std::mt19937 rng(cfg_.random_seed + slot.uid * 1009u);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!waitIfPaused(slot)) break;

            // 1. P(full1) -> P(empty2)
            slot.state.store(static_cast<int>(WorkerState::WaitingBuffer), std::memory_order_release);
            blocked_b_.fetch_add(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferStart);

            if (waitSemaphore(sem_full1_, INFINITE) != WaitStatus::Acquired) {
                blocked_b_.fetch_sub(1, std::memory_order_acq_rel);
                recordEvent(slot, EventType::WaitBufferEnd);
                break;
            }
            if (waitSemaphore(sem_empty2_, INFINITE) != WaitStatus::Acquired) {
                ReleaseSemaphore(sem_full1_, 1, nullptr);
                blocked_b_.fetch_sub(1, std::memory_order_acq_rel);
                recordEvent(slot, EventType::WaitBufferEnd);
                break;
            }
            blocked_b_.fetch_sub(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferEnd);

            if (!waitIfPaused(slot)) {
                ReleaseSemaphore(sem_empty2_, 1, nullptr);
                ReleaseSemaphore(sem_full1_, 1, nullptr);
                break;
            }

            // 2. 抢泥塑刀（同时保护 Buffer1 出队）
            if (!acquireKnifeForWorker(slot, blocked_b_)) {
                ReleaseSemaphore(sem_empty2_, 1, nullptr);
                ReleaseSemaphore(sem_full1_, 1, nullptr);
                break;
            }

            // 3. 持刀临界区：从 Buffer1 取出 + 精修上色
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

            // 4. 放刀 -> V(empty1)
            knife_holder_uid_.store(-1, std::memory_order_release);
            recordEvent(slot, EventType::KnifeRelease, item.id);
            releaseKnifeFromWorker();
            ReleaseSemaphore(sem_empty1_, 1, nullptr);

            if (stopped) {
                ReleaseSemaphore(sem_empty2_, 1, nullptr);
                break;
            }

            // 5. P(mutex2) -> 放入 Buffer2 -> V(mutex2) -> onBuffer2Arrival -> V(full2)
            if (waitSemaphore(sem_mutex2_, INFINITE) != WaitStatus::Acquired) {
                ReleaseSemaphore(sem_empty2_, 1, nullptr);
                break;
            }
            item.enter_b2_us = recorder_.nowUs();
            buf2_.push_back(item);
            b2_count_.store(static_cast<int>(buf2_.size()), std::memory_order_release);
            b2_total_put_.fetch_add(1, std::memory_order_release);
            slot.completed_count.fetch_add(1, std::memory_order_release);
            recordEvent(slot, EventType::Buffer2Put, item.id);
            ReleaseSemaphore(sem_mutex2_, 1, nullptr);

            if (kiln_policy_) {
                std::lock_guard<std::mutex> plk(policy_mtx_);
                kiln_policy_->onBuffer2Arrival(item.enter_b2_us);
            }
            ReleaseSemaphore(sem_full2_, 1, nullptr);

            slot.current_item_id.store(0, std::memory_order_release);
            slot.state.store(static_cast<int>(WorkerState::Idle), std::memory_order_release);
        }

        markWorkerExited(slot);
    }

    // 工人 C：P(kiln) -> decideBatch -> 凑批取 Buffer2 (至少1件，支持超时开窑) -> V(empty2, got) -> 烧窑 -> V(kiln)
    void runWorkerC(size_t slot_idx) {
        WorkerSlot &slot = slots_[slot_idx];
        std::mt19937 rng(cfg_.random_seed + slot.uid * 1009u);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!waitIfPaused(slot)) break;

            // 1. P(kiln) 独占窑并串行化多 C 工人凑批，杜绝分摊余料死锁
            slot.state.store(static_cast<int>(WorkerState::WaitingKiln), std::memory_order_release);
            blocked_c_.fetch_add(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitKilnStart);
            const WaitStatus ws_kiln = waitSemaphore(sem_kiln_, INFINITE);
            blocked_c_.fetch_sub(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitKilnEnd);
            if (ws_kiln != WaitStatus::Acquired) break;

            if (!waitIfPaused(slot)) {
                ReleaseSemaphore(sem_kiln_, 1, nullptr);
                break;
            }

            // 2. 询问入窑批次策略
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

            // 3. 先阻塞等第 1 件（确保至少 1 件才开窑），再在 max_wait_ms 预算内凑齐剩余件数
            slot.state.store(static_cast<int>(WorkerState::WaitingBuffer), std::memory_order_release);
            blocked_c_.fetch_add(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferStart);

            if (waitSemaphore(sem_full2_, INFINITE) != WaitStatus::Acquired) {
                blocked_c_.fetch_sub(1, std::memory_order_acq_rel);
                recordEvent(slot, EventType::WaitBufferEnd);
                ReleaseSemaphore(sem_kiln_, 1, nullptr);
                break;
            }

            int got = 1;
            bool aborted = false;
            const auto batch_deadline = (max_wait_ms >= 0)
                ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms))
                : std::chrono::steady_clock::time_point::max();

            while (got < target_k) {
                DWORD wait_budget = INFINITE;
                if (max_wait_ms >= 0) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= batch_deadline) {
                        break; // 超时：直接拿已凑齐的 got 件入窑
                    }
                    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(batch_deadline - now).count();
                    wait_budget = static_cast<DWORD>(std::max<int64_t>(0, rem));
                }

                const WaitStatus ws = waitSemaphore(sem_full2_, wait_budget);
                if (ws == WaitStatus::Acquired) {
                    ++got;
                } else if (ws == WaitStatus::Timeout) {
                    break; // 超时开窑
                } else {
                    aborted = true;
                    break;
                }
            }

            blocked_c_.fetch_sub(1, std::memory_order_acq_rel);
            recordEvent(slot, EventType::WaitBufferEnd);

            if (aborted) {
                ReleaseSemaphore(sem_full2_, static_cast<LONG>(got), nullptr);
                ReleaseSemaphore(sem_kiln_, 1, nullptr);
                break;
            }

            // 4. P(mutex2) 取出 got 件陶器 -> V(mutex2) -> V(empty2, got)
            if (waitSemaphore(sem_mutex2_, INFINITE) != WaitStatus::Acquired) {
                ReleaseSemaphore(sem_full2_, static_cast<LONG>(got), nullptr);
                ReleaseSemaphore(sem_kiln_, 1, nullptr);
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
            ReleaseSemaphore(sem_mutex2_, 1, nullptr);
            ReleaseSemaphore(sem_empty2_, static_cast<LONG>(got), nullptr);

            // 5. 入窑烧制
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

            ReleaseSemaphore(sem_kiln_, 1, nullptr);
            if (stopped) break;
        }

        markWorkerExited(slot);
    }

private:
    SimConfig cfg_;
    EventRecorder recorder_;

    std::unique_ptr<IKnifeArbitrator> arbitrator_;
    std::unique_ptr<IKilnBatchPolicy> kiln_policy_;
    std::mutex policy_mtx_;

    // 7 个 Windows 原生信号量句柄 + 2 个控制事件句柄
    HANDLE sem_empty1_ = nullptr;
    HANDLE sem_full1_  = nullptr;
    HANDLE sem_knife_  = nullptr;
    HANDLE sem_empty2_ = nullptr;
    HANDLE sem_full2_  = nullptr;
    HANDLE sem_mutex2_ = nullptr;
    HANDLE sem_kiln_   = nullptr;
    HANDLE stop_event_   = nullptr;
    HANDLE resume_event_ = nullptr;

    std::deque<PotteryItem> buf1_; // 由泥塑刀互斥保护，无 mutex1
    std::deque<PotteryItem> buf2_; // 由 sem_mutex2_ 保护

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
    std::mutex watchdog_mtx_;
    std::condition_variable done_cv_;
    std::atomic<int> alive_workers_{0};
    std::atomic<bool> is_running_{false};
    std::atomic<bool> stop_requested_{false};

    mutable std::mutex time_mtx_;
    std::chrono::steady_clock::time_point start_tp_{};
    std::chrono::steady_clock::time_point pause_tp_{};
    int64_t accumulated_paused_us_ = 0;
    double frozen_elapsed_sec_ = 0.0;
    std::atomic<bool> is_paused_{false};
};

} // namespace

std::unique_ptr<ISyncEngine> createWinSemaphoreEngine() {
    return std::make_unique<WinSemaphoreEngine>();
}

} // namespace pottery
