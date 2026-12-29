// 同步方案 4：无锁环形队列 + 细粒度资源锁
// 成员 4（王梓航）。Buffer1/Buffer2 使用 Vyukov 序列号 MPMC 无锁环形队列，
// 不再给缓冲区加互斥锁；泥塑刀与窑是物理排他资源，仍用原子自旋锁。
#include "common/i_sync_engine.h"
#include "common/event_recorder.h"
#include "common/i_scheduler.h"
#include "core_internal.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace pottery {
namespace {

// ---------------------------------------------------------------- MPMC 无锁队列
template <typename T>
class LockFreeRingBuffer {
public:
    explicit LockFreeRingBuffer(size_t logical_cap)
        : logical_cap_(logical_cap > 0 ? logical_cap : 1) {
        size_t cap = 2;
        while (cap < logical_cap_) cap <<= 1;
        cap_ = cap;
        mask_ = cap_ - 1;
        cells_ = std::make_unique<Cell[]>(cap_);   // std::atomic 不可拷贝，不能用 vector::resize
        for (size_t i = 0; i < cap_; ++i) cells_[i].seq.store(i, std::memory_order_relaxed);
    }

    bool tryPush(const T &v) {
        // 逻辑容量控制（m 不一定是 2 的幂）
        int cur = size_.load(std::memory_order_relaxed);
        while (cur < static_cast<int>(logical_cap_)) {
            if (size_.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel))
                break;
        }
        if (cur >= static_cast<int>(logical_cap_)) return false;

        size_t pos = enq_.load(std::memory_order_relaxed);
        for (;;) {
            Cell &c = cells_[pos & mask_];
            size_t seq = c.seq.load(std::memory_order_acquire);
            if (seq == pos) {
                if (enq_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                    c.data = v;
                    c.seq.store(pos + 1, std::memory_order_release);
                    return true;
                }
            } else {
                pos = enq_.load(std::memory_order_relaxed);
            }
        }
    }

    bool tryPop(T &out) {
        int cur = size_.load(std::memory_order_relaxed);
        while (cur > 0) {
            if (size_.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel))
                break;
        }
        if (cur <= 0) return false;

        size_t pos = deq_.load(std::memory_order_relaxed);
        for (;;) {
            Cell &c = cells_[pos & mask_];
            size_t seq = c.seq.load(std::memory_order_acquire);
            if (seq == pos + 1) {
                if (deq_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                    out = c.data;
                    c.seq.store(pos + mask_ + 1, std::memory_order_release);
                    return true;
                }
            } else {
                pos = deq_.load(std::memory_order_relaxed);
            }
        }
    }

    int size() const { return size_.load(std::memory_order_acquire); }
    int capacity() const { return static_cast<int>(cap_); }

private:
    struct Cell {
        std::atomic<size_t> seq{0};
        T data{};
    };
    std::unique_ptr<Cell[]> cells_;
    size_t cap_ = 2, mask_ = 1;
    size_t logical_cap_ = 1;
    alignas(64) std::atomic<size_t> enq_{0};
    alignas(64) std::atomic<size_t> deq_{0};
    alignas(64) std::atomic<int> size_{0};
};

constexpr int kSpinLimit = 200;

} // namespace

class LockFreeRingEngine : public ISyncEngine {
public:
    std::string name() const override { return "无锁环形队列 + 细粒度资源锁"; }

    bool start(const SimConfig &cfg, std::string &err_msg) override {
        if (!cfg.validate(err_msg)) return false;
        stop();

        cfg_ = cfg;
        stop_ = false;
        paused_ = false;
        running_ = true;

        b1_ = std::make_unique<LockFreeRingBuffer<PotteryItem>>(static_cast<size_t>(cfg.buffer1_cap));
        b2_ = std::make_unique<LockFreeRingBuffer<PotteryItem>>(static_cast<size_t>(cfg.buffer2_cap));

        knife_flag_.clear();
        kiln_flag_.clear();
        blocked_a_ = blocked_b_ = blocked_c_ = 0;
        b1_put_ = b1_take_ = b2_put_ = b2_take_ = finished_ = 0;
        next_id_ = 1;
        knife_owner_ = -1;
        kiln_owner_ = -1;
        b1_reserved_ = 0;
        b2_reserved_ = 0;
        kiln_batch_ = 0;

        {
            std::lock_guard<std::mutex> lk(state_mu_);
            workers_.clear();
            for (int i = 0; i < cfg_.num_a; ++i)
                workers_.push_back({static_cast<uint32_t>(i), WorkerRole::A_Shape,
                                    WorkerState::Idle, 0, 0});
            for (int i = 0; i < cfg_.num_b; ++i)
                workers_.push_back({static_cast<uint32_t>(100 + i), WorkerRole::B_Refine,
                                    WorkerState::Idle, 0, 0});
            for (int i = 0; i < cfg_.num_c; ++i)
                workers_.push_back({static_cast<uint32_t>(200 + i), WorkerRole::C_Kiln,
                                    WorkerState::Idle, 0, 0});
        }

        rec_.reset(cfg_.enable_trace, cfg_.max_trace_events);

        if (cfg_.knife_policy == KnifePolicy::BackpressureAging)
            arb_ = createKnifeArbitrator(cfg_);
        else
            arb_.reset();
        if (cfg_.kiln_policy != KilnPolicy::FixedBatch)
            kiln_pol_ = createKilnBatchPolicy(cfg_);
        else
            kiln_pol_.reset();
        if (arb_) arb_->reset();
        if (kiln_pol_) kiln_pol_->reset();

        stop_evt_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        start_tp_ = std::chrono::steady_clock::now();

        for (int i = 0; i < cfg_.num_a; ++i)
            threads_.emplace_back([this, i] { workerA(static_cast<uint32_t>(i)); });
        for (int i = 0; i < cfg_.num_b; ++i)
            threads_.emplace_back([this, i] { workerB(static_cast<uint32_t>(100 + i)); });
        for (int i = 0; i < cfg_.num_c; ++i)
            threads_.emplace_back([this, i] { workerC(static_cast<uint32_t>(200 + i)); });
        timer_thread_ = std::thread([this] { timerLoop(); });
        return true;
    }

    void pause() override { paused_ = true; }
    void resume() override { paused_ = false; }

    void stop() override {
        if (!running_ && threads_.empty()) return;
        stop_ = true;
        paused_ = false;
        if (stop_evt_) SetEvent(stop_evt_);
        if (arb_) arb_->abortAll();
        for (auto &t : threads_) if (t.joinable()) t.join();
        threads_.clear();
        if (timer_thread_.joinable()) timer_thread_.join();
        if (stop_evt_) { CloseHandle(stop_evt_); stop_evt_ = nullptr; }
        running_ = false;
    }

    bool isRunning() const override { return running_ && !stop_; }

    RuntimeSnapshot getSnapshot() const override {
        RuntimeSnapshot s;
        s.is_running = running_ && !stop_;
        s.is_paused = paused_;
        s.elapsed_sec = elapsedSec();
        s.b1_cap = cfg_.buffer1_cap;
        s.b1_count = b1_ ? b1_->size() : 0;
        s.b1_free = s.b1_cap - s.b1_count;
        s.b2_cap = cfg_.buffer2_cap;
        s.b2_count = b2_ ? b2_->size() : 0;
        s.b2_free = s.b2_cap - s.b2_count;
        s.blocked_a = blocked_a_;
        s.blocked_b = blocked_b_;
        s.blocked_c = blocked_c_;
        s.blocked_total = s.blocked_a + s.blocked_b + s.blocked_c;
        s.knife_holder_uid = knife_owner_.load();
        s.kiln_holder_uid = kiln_owner_.load();
        s.kiln_current_batch = kiln_batch_.load();
        s.b1_total_put = b1_put_;
        s.b1_total_take = b1_take_;
        s.b2_total_put = b2_put_;
        s.b2_total_take = b2_take_;
        s.total_finished_items = finished_;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            s.workers = workers_;
        }
        return s;
    }

    const EventRecorder &getRecorder() const override { return rec_; }
    SimConfig getConfig() const override { return cfg_; }

private:
    double elapsedSec() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp_).count();
    }

    void setState(uint32_t uid, WorkerState st) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto &w : workers_)
            if (w.worker_uid == uid) { w.state = st; break; }
    }

    void addDone(uint32_t uid, uint64_t n = 1) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto &w : workers_)
            if (w.worker_uid == uid) { w.completed_count += n; break; }
    }

    bool pauseGate() {
        while (paused_ && !stop_) {
            setState(current_uid_hint_, WorkerState::Paused);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return !stop_;
    }
    std::atomic<uint32_t> current_uid_hint_{0};

    bool waitKnife(WorkerRole role, uint32_t uid) {
        if (cfg_.knife_policy == KnifePolicy::BackpressureAging && arb_) {
            BufferLevels lv;
            lv.b1_count = b1_ ? b1_->size() : 0;
            lv.b1_cap = cfg_.buffer1_cap;
            lv.b2_count = b2_ ? b2_->size() : 0;
            lv.b2_cap = cfg_.buffer2_cap;
            rec_.record(uid, role, EventType::WaitKnifeStart, 0, lv.b1_count, lv.b2_count, blockedTotal());
            bool ok = arb_->acquireKnife(role, uid, lv);
            if (ok) {
                knife_owner_ = static_cast<int>(uid);
                rec_.record(uid, role, EventType::KnifeAcquire, 0, lv.b1_count, lv.b2_count, blockedTotal());
            }
            return ok;
        }
        int spins = 0;
        bool waited_k = false;
        while (knife_flag_.test_and_set(std::memory_order_acquire)) {
            if (stop_) {
                if (waited_k) {
                    if (role == WorkerRole::A_Shape) blocked_a_--; else blocked_b_--;
                }
                return false;
            }
            if (spins++ >= kSpinLimit) {
                if (!waited_k) {
                    waited_k = true;
                    if (role == WorkerRole::A_Shape) blocked_a_++; else blocked_b_++;
                    rec_.record(uid, role, EventType::WaitKnifeStart, 0, b1_->size(), b2_->size(), blockedTotal());
                    setState(uid, WorkerState::WaitingKnife);
                }
                std::this_thread::yield();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (waited_k) {
            if (role == WorkerRole::A_Shape) blocked_a_--; else blocked_b_--;
            rec_.record(uid, role, EventType::WaitKnifeEnd, 0, b1_->size(), b2_->size(), blockedTotal());
        }
        knife_owner_ = static_cast<int>(uid);
        rec_.record(uid, role, EventType::KnifeAcquire, 0, b1_->size(), b2_->size(), blockedTotal());
        return true;
    }

    void releaseKnife(WorkerRole role, uint32_t uid) {
        if (cfg_.knife_policy == KnifePolicy::BackpressureAging && arb_) {
            BufferLevels lv;
            lv.b1_count = b1_ ? b1_->size() : 0;
            lv.b1_cap = cfg_.buffer1_cap;
            lv.b2_count = b2_ ? b2_->size() : 0;
            lv.b2_cap = cfg_.buffer2_cap;
            rec_.record(uid, role, EventType::KnifeRelease, 0, lv.b1_count, lv.b2_count, blockedTotal());
            arb_->releaseKnife(lv);
            return;
        }
        knife_owner_ = -1;
        rec_.record(uid, role, EventType::KnifeRelease, 0, b1_->size(), b2_->size(), blockedTotal());
        knife_flag_.clear(std::memory_order_release);
    }

    int blockedTotal() const { return blocked_a_ + blocked_b_ + blocked_c_; }

    int sampleMs(std::mt19937 &rng, double base) {
        if (!cfg_.random_interval) return static_cast<int>(base);
        std::uniform_real_distribution<double> d(0.5, 1.5);
        return static_cast<int>(base * d(rng));
    }

    // ---------------- A ----------------
    void workerA(uint32_t uid) {
        current_uid_hint_ = uid;
        std::mt19937 rng(cfg_.random_seed + uid * 1009u);
        while (!stop_) {
            if (!pauseGate()) break;
            // 等 Buffer1 空位并预占 1 个名额（size + reserved < cap 才允许去抢刀）
            bool waited_a = false;
            while (true) {
                if (stop_) {
                    if (waited_a) blocked_a_--;
                    return;
                }
                int sz = b1_->size();
                int rsv = b1_reserved_.load(std::memory_order_relaxed);
                if (sz + rsv < cfg_.buffer1_cap
                    && b1_reserved_.compare_exchange_weak(rsv, rsv + 1)) break;
                if (!waited_a) {
                    waited_a = true;
                    blocked_a_++;
                    rec_.record(uid, WorkerRole::A_Shape, EventType::WaitBufferStart, 0,
                                b1_->size(), b2_->size(), blockedTotal());
                    setState(uid, WorkerState::WaitingBuffer);
                }
                std::this_thread::yield();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (waited_a) {
                blocked_a_--;
                rec_.record(uid, WorkerRole::A_Shape, EventType::WaitBufferEnd, 0,
                            b1_->size(), b2_->size(), blockedTotal());
            }

            if (!waitKnife(WorkerRole::A_Shape, uid)) return;
            int64_t createdTs = detail::nowUsSteady();
            int dur = sampleMs(rng, cfg_.time_a_ms);
            setState(uid, WorkerState::WorkingKnife);
            bool ok = detail::interruptibleSleepMs(stop_evt_, dur);
            int64_t endTs = detail::nowUsSteady();
            rec_.addKnifeBusyUs(endTs - createdTs);

            PotteryItem it;
            it.id = next_id_.fetch_add(1);
            it.created_us = createdTs;
            it.enter_b1_us = endTs;
            while (!b1_->tryPush(it)) {
                if (stop_) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            b1_put_++;
            addDone(uid);
            b1_reserved_--;
            rec_.record(uid, WorkerRole::A_Shape, EventType::Buffer1Put, it.id,
                        b1_->size(), b2_->size(), blockedTotal());
            releaseKnife(WorkerRole::A_Shape, uid);
            setState(uid, WorkerState::Idle);
            if (!ok) break;
        }
        setState(uid, WorkerState::Stopped);
    }

    // ---------------- B ----------------
    void workerB(uint32_t uid) {
        current_uid_hint_ = uid;
        std::mt19937 rng(cfg_.random_seed + uid * 1009u);
        while (!stop_) {
            if (!pauseGate()) break;

            PotteryItem it;
            bool waited_b1 = false;
            while (!b1_->tryPop(it)) {
                if (stop_) { if (waited_b1) blocked_b_--; return; }
                if (!waited_b1) {
                    waited_b1 = true;
                    blocked_b_++;
                    rec_.record(uid, WorkerRole::B_Refine, EventType::WaitBufferStart, 0,
                                b1_->size(), b2_->size(), blockedTotal());
                    setState(uid, WorkerState::WaitingBuffer);
                }
                std::this_thread::yield();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (waited_b1) {
                blocked_b_--;
                rec_.record(uid, WorkerRole::B_Refine, EventType::WaitBufferEnd, 0,
                            b1_->size(), b2_->size(), blockedTotal());
            }
            it.leave_b1_us = detail::nowUsSteady();
            b1_take_++;
            rec_.record(uid, WorkerRole::B_Refine, EventType::Buffer1Take, it.id,
                        b1_->size(), b2_->size(), blockedTotal());

            // 等 Buffer2 空位并预占 1 个名额
            bool waited_b2 = false;
            while (true) {
                if (stop_) { if (waited_b2) blocked_b_--; return; }
                int sz = b2_->size();
                int rsv = b2_reserved_.load(std::memory_order_relaxed);
                if (sz + rsv < cfg_.buffer2_cap
                    && b2_reserved_.compare_exchange_weak(rsv, rsv + 1)) break;
                if (!waited_b2) {
                    waited_b2 = true;
                    blocked_b_++;
                    rec_.record(uid, WorkerRole::B_Refine, EventType::WaitBufferStart, it.id,
                                b1_->size(), b2_->size(), blockedTotal());
                    setState(uid, WorkerState::WaitingBuffer);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (waited_b2) {
                blocked_b_--;
                rec_.record(uid, WorkerRole::B_Refine, EventType::WaitBufferEnd, it.id,
                            b1_->size(), b2_->size(), blockedTotal());
            }

            if (!waitKnife(WorkerRole::B_Refine, uid)) return;
            int dur = sampleMs(rng, cfg_.time_b_ms);
            setState(uid, WorkerState::WorkingKnife);
            bool ok = detail::interruptibleSleepMs(stop_evt_, dur);
            rec_.addKnifeBusyUs(static_cast<int64_t>(dur) * 1000);
            releaseKnife(WorkerRole::B_Refine, uid);

            it.enter_b2_us = detail::nowUsSteady();
            while (!b2_->tryPush(it)) {
                if (stop_) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            b2_put_++;
            addDone(uid);
            b2_reserved_--;
            rec_.record(uid, WorkerRole::B_Refine, EventType::Buffer2Put, it.id,
                        b1_->size(), b2_->size(), blockedTotal());
            if (kiln_pol_) kiln_pol_->onBuffer2Arrival(detail::nowUsSteady());
            setState(uid, WorkerState::Idle);
            if (!ok) break;
        }
        setState(uid, WorkerState::Stopped);
    }

    // ---------------- C ----------------
    void workerC(uint32_t uid) {
        current_uid_hint_ = uid;
        while (!stop_) {
            if (!pauseGate()) break;
            bool waited_kiln = false;
            while (kiln_flag_.test_and_set(std::memory_order_acquire)) {
                if (stop_) { if (waited_kiln) blocked_c_--; return; }
                if (!waited_kiln) {
                    waited_kiln = true;
                    blocked_c_++;
                    rec_.record(uid, WorkerRole::C_Kiln, EventType::WaitKilnStart, 0,
                                b1_->size(), b2_->size(), blockedTotal());
                    setState(uid, WorkerState::WaitingKiln);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (waited_kiln) {
                blocked_c_--;
                rec_.record(uid, WorkerRole::C_Kiln, EventType::WaitKilnEnd, 0,
                            b1_->size(), b2_->size(), blockedTotal());
            }
            kiln_owner_ = static_cast<int>(uid);

            int target = cfg_.kiln_batch_k;
            int max_wait = -1;
            if (kiln_pol_) {
                kiln_pol_->decideBatch(b2_->size(), detail::nowUsSteady(), target, max_wait);
                if (target < 1) target = 1;
                if (target > cfg_.kiln_batch_k) target = cfg_.kiln_batch_k;
            }
            auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(max_wait >= 0 ? max_wait : 0);

            std::vector<PotteryItem> batch;
            bool waited_b2 = false;
            while (!stop_) {
                int avail = b2_->size();
                if (avail >= target) break;
                if (avail >= 1 && max_wait >= 0 && std::chrono::steady_clock::now() >= deadline) break;
                if (!waited_b2) {
                    waited_b2 = true;
                    blocked_c_++;
                    rec_.record(uid, WorkerRole::C_Kiln, EventType::WaitBufferStart, 0,
                                b1_->size(), b2_->size(), blockedTotal());
                    setState(uid, WorkerState::WaitingBuffer);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (waited_b2) {
                blocked_c_--;
                rec_.record(uid, WorkerRole::C_Kiln, EventType::WaitBufferEnd, 0,
                            b1_->size(), b2_->size(), blockedTotal());
            }
            int64_t leaveB2Ts = detail::nowUsSteady();
            PotteryItem t;
            while (!stop_ && static_cast<int>(batch.size()) < target && b2_->tryPop(t)) {
                t.leave_b2_us = leaveB2Ts;
                batch.push_back(t);
            }
            if (batch.empty()) {
                kiln_flag_.clear(std::memory_order_release);
                kiln_owner_ = -1;
                continue;
            }
            b2_take_ += batch.size();
            kiln_batch_ = static_cast<int>(batch.size());
            rec_.record(uid, WorkerRole::C_Kiln, EventType::KilnFireStart, batch.front().id,
                        b1_->size(), b2_->size(), blockedTotal(), static_cast<int>(batch.size()));
            setState(uid, WorkerState::WorkingKiln);
            bool ok = detail::interruptibleSleepMs(stop_evt_, static_cast<int>(cfg_.time_c_ms));
            rec_.addKilnBusyUs(static_cast<int64_t>(cfg_.time_c_ms) * 1000);

            int64_t ts = detail::nowUsSteady();
            for (auto &it : batch) {
                it.finished_us = ts;
                rec_.recordCompletedItem(it);
            }
            finished_ += batch.size();
            addDone(uid, batch.size());
            rec_.record(uid, WorkerRole::C_Kiln, EventType::KilnFireEnd, batch.front().id,
                        b1_->size(), b2_->size(), blockedTotal(), static_cast<int>(batch.size()));
            kiln_batch_ = 0;
            kiln_owner_ = -1;
            kiln_flag_.clear(std::memory_order_release);
            setState(uid, WorkerState::Idle);
            if (!ok) break;
        }
        setState(uid, WorkerState::Stopped);
    }

    void timerLoop() {
        while (!stop_) {
            Sleep(50);
            if (cfg_.duration_sec > 0 && elapsedSec() >= cfg_.duration_sec) {
                stop_ = true;
                if (arb_) arb_->abortAll();
                break;
            }
        }
    }

    // ---------------- 数据成员 ----------------
    SimConfig cfg_;
    EventRecorder rec_;
    std::unique_ptr<LockFreeRingBuffer<PotteryItem>> b1_;
    std::unique_ptr<LockFreeRingBuffer<PotteryItem>> b2_;

    std::atomic<bool> stop_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> running_{false};
    std::atomic<int> blocked_a_{0}, blocked_b_{0}, blocked_c_{0};
    std::atomic_flag knife_flag_ = ATOMIC_FLAG_INIT;
    std::atomic_flag kiln_flag_ = ATOMIC_FLAG_INIT;
    std::atomic<int> knife_owner_{-1};
    std::atomic<int> kiln_owner_{-1};
    std::atomic<int> kiln_batch_{0};
    std::atomic<uint64_t> next_id_{1};
    std::atomic<int> b1_reserved_{0};
    std::atomic<int> b2_reserved_{0};
    std::atomic<uint64_t> b1_put_{0}, b1_take_{0}, b2_put_{0}, b2_take_{0}, finished_{0};

    mutable std::mutex state_mu_;
    std::vector<WorkerRuntimeInfo> workers_;
    std::vector<std::thread> threads_;
    std::thread timer_thread_;
    HANDLE stop_evt_ = nullptr;
    std::chrono::steady_clock::time_point start_tp_{};

    std::unique_ptr<IKnifeArbitrator> arb_;
    std::unique_ptr<IKilnBatchPolicy> kiln_pol_;
};

std::unique_ptr<ISyncEngine> createLockFreeRingEngine() {
    return std::make_unique<LockFreeRingEngine>();
}

} // namespace pottery
