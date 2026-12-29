// 同步方案 3：管程（Monitor）= 临界区 + 条件变量
// 成员 4（王梓航）。不使用 Qt，仅 C++17 标准库 + <windows.h>。
#include "common/i_sync_engine.h"
#include "common/event_recorder.h"
#include "common/i_scheduler.h"
#include "core_internal.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace pottery {
namespace {
constexpr int kTickMs = 30;   // 条件变量单次等待上限，便于响应 stop/pause
}

class MonitorEngine : public ISyncEngine {
public:
    MonitorEngine() {
        InitializeCriticalSection(&cs_);
        InitializeConditionVariable(&cvResume_);
        InitializeConditionVariable(&cvB1NotFull_);
        InitializeConditionVariable(&cvB1NotEmpty_);
        InitializeConditionVariable(&cvB2NotFull_);
        InitializeConditionVariable(&cvB2NotEmpty_);
        InitializeConditionVariable(&cvKnife_);
        InitializeConditionVariable(&cvKiln_);
    }

    ~MonitorEngine() override {
        stop();
        DeleteCriticalSection(&cs_);
    }

    std::string name() const override { return "管程（CRITICAL_SECTION + CONDITION_VARIABLE）"; }

    bool start(const SimConfig &cfg, std::string &err_msg) override {
        if (!cfg.validate(err_msg)) return false;
        stop();

        cfg_ = cfg;
        stop_ = false;
        paused_ = false;
        running_ = true;

        b1_.clear();
        b2_.clear();
        knife_busy_ = false;
        knife_owner_ = 0;
        b1_reserved_ = 0;
        b2_reserved_ = 0;
        kiln_busy_ = false;
        kiln_owner_ = 0;
        kiln_batch_ = 0;
        blocked_a_ = blocked_b_ = blocked_c_ = 0;
        b1_put_ = b1_take_ = b2_put_ = b2_take_ = finished_ = 0;
        next_item_id_ = 1;

        workers_.clear();
        for (int i = 0; i < cfg_.num_a; ++i)
            workers_.push_back(WorkerRuntimeInfo{static_cast<uint32_t>(i), WorkerRole::A_Shape,
                                                 WorkerState::Idle, 0, 0});
        for (int i = 0; i < cfg_.num_b; ++i)
            workers_.push_back(WorkerRuntimeInfo{static_cast<uint32_t>(100 + i), WorkerRole::B_Refine,
                                                 WorkerState::Idle, 0, 0});
        for (int i = 0; i < cfg_.num_c; ++i)
            workers_.push_back(WorkerRuntimeInfo{static_cast<uint32_t>(200 + i), WorkerRole::C_Kiln,
                                                 WorkerState::Idle, 0, 0});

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

    void pause() override {
        paused_ = true;
        WakeAllConditionVariable(&cvResume_);
    }

    void resume() override {
        paused_ = false;
        WakeAllConditionVariable(&cvResume_);
    }

    void stop() override {
        if (!running_ && threads_.empty()) return;
        stop_ = true;
        paused_ = false;
        if (stop_evt_) SetEvent(stop_evt_);
        if (arb_) arb_->abortAll();

        EnterCriticalSection(&cs_);
        WakeAllConditionVariable(&cvResume_);
        WakeAllConditionVariable(&cvB1NotFull_);
        WakeAllConditionVariable(&cvB1NotEmpty_);
        WakeAllConditionVariable(&cvB2NotFull_);
        WakeAllConditionVariable(&cvB2NotEmpty_);
        WakeAllConditionVariable(&cvKnife_);
        WakeAllConditionVariable(&cvKiln_);
        LeaveCriticalSection(&cs_);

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
        EnterCriticalSection(&cs_);
        s.b1_cap = cfg_.buffer1_cap;
        s.b1_count = static_cast<int>(b1_.size());
        s.b1_free = cfg_.buffer1_cap - s.b1_count;
        s.b2_cap = cfg_.buffer2_cap;
        s.b2_count = static_cast<int>(b2_.size());
        s.b2_free = cfg_.buffer2_cap - s.b2_count;
        s.blocked_a = blocked_a_;
        s.blocked_b = blocked_b_;
        s.blocked_c = blocked_c_;
        s.blocked_total = s.blocked_a + s.blocked_b + s.blocked_c;
        s.knife_holder_uid = knife_busy_ ? static_cast<int>(knife_owner_) : -1;
        s.kiln_holder_uid = kiln_busy_ ? static_cast<int>(kiln_owner_) : -1;
        s.kiln_current_batch = kiln_batch_;
        s.b1_total_put = b1_put_;
        s.b1_total_take = b1_take_;
        s.b2_total_put = b2_put_;
        s.b2_total_take = b2_take_;
        s.total_finished_items = finished_;
        s.workers = workers_;
        LeaveCriticalSection(&cs_);
        return s;
    }

    const EventRecorder &getRecorder() const override { return rec_; }
    SimConfig getConfig() const override { return cfg_; }

private:
    // ---------------- 小工具 ----------------
    double elapsedSec() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp_).count();
    }

    void setState(uint32_t uid, WorkerState st) {
        for (auto &w : workers_)
            if (w.worker_uid == uid) { w.state = st; break; }
    }

    void addDone(uint32_t uid, uint64_t n = 1) {
        for (auto &w : workers_)
            if (w.worker_uid == uid) { w.completed_count += n; break; }
    }

    int blockedTotal() const { return blocked_a_ + blocked_b_ + blocked_c_; }

    bool waitPause() {
        EnterCriticalSection(&cs_);
        while (paused_ && !stop_) {
            uint32_t uid = 0;
            (void)uid;
            SleepConditionVariableCS(&cvResume_, &cs_, kTickMs);
        }
        bool go = !stop_;
        LeaveCriticalSection(&cs_);
        return go;
    }

    int sampleMs(std::mt19937 &rng, double base) {
        if (!cfg_.random_interval) return static_cast<int>(base);
        std::uniform_real_distribution<double> d(0.5, 1.5);
        return static_cast<int>(base * d(rng));
    }

    int findUidFor(WorkerRole role, uint32_t uid) {
        (void)role;
        return static_cast<int>(uid);
    }

    // ---------------- 泥塑刀 ----------------
    bool acquireKnife(WorkerRole role, uint32_t uid) {
        if (cfg_.knife_policy == KnifePolicy::BackpressureAging && arb_) {
            BufferLevels lv;
            EnterCriticalSection(&cs_);
            lv.b1_count = static_cast<int>(b1_.size());
            lv.b1_cap = cfg_.buffer1_cap;
            lv.b2_count = static_cast<int>(b2_.size());
            lv.b2_cap = cfg_.buffer2_cap;
            LeaveCriticalSection(&cs_);
            rec_.record(uid, role, EventType::WaitKnifeStart, 0, lv.b1_count, lv.b2_count, blockedTotal());
            bool ok = arb_->acquireKnife(role, uid, lv);
            if (ok) {
                EnterCriticalSection(&cs_);
                knife_busy_ = true;
                knife_owner_ = uid;
                LeaveCriticalSection(&cs_);
                rec_.record(uid, role, EventType::KnifeAcquire, 0, lv.b1_count, lv.b2_count, blockedTotal());
            }
            return ok;
        }

        EnterCriticalSection(&cs_);
        bool waited_knife = false;
        while (!stop_ && knife_busy_) {
            if (!waited_knife) {
                waited_knife = true;
                if (role == WorkerRole::A_Shape) blocked_a_++; else blocked_b_++;
                rec_.record(uid, role, EventType::WaitKnifeStart, 0,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                setState(uid, WorkerState::WaitingKnife);
            }
            SleepConditionVariableCS(&cvKnife_, &cs_, kTickMs);
        }
        if (waited_knife) {
            if (role == WorkerRole::A_Shape) blocked_a_--; else blocked_b_--;
            rec_.record(uid, role, EventType::WaitKnifeEnd, 0,
                        static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
        }
        if (stop_) { LeaveCriticalSection(&cs_); return false; }
        knife_busy_ = true;
        knife_owner_ = uid;
        rec_.record(uid, role, EventType::KnifeAcquire, 0,
                    static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
        LeaveCriticalSection(&cs_);
        return true;
    }

    void releaseKnife(WorkerRole role, uint32_t uid) {
        if (cfg_.knife_policy == KnifePolicy::BackpressureAging && arb_) {
            BufferLevels lv;
            EnterCriticalSection(&cs_);
            lv.b1_count = static_cast<int>(b1_.size());
            lv.b1_cap = cfg_.buffer1_cap;
            lv.b2_count = static_cast<int>(b2_.size());
            lv.b2_cap = cfg_.buffer2_cap;
            LeaveCriticalSection(&cs_);
            rec_.record(uid, role, EventType::KnifeRelease, 0, lv.b1_count, lv.b2_count, blockedTotal());
            arb_->releaseKnife(lv);
            return;
        }
        EnterCriticalSection(&cs_);
        knife_busy_ = false;
        knife_owner_ = 0;
        rec_.record(uid, role, EventType::KnifeRelease, 0,
                    static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
        WakeAllConditionVariable(&cvKnife_);
        LeaveCriticalSection(&cs_);
    }

    // ---------------- 工人 A：塑形 ----------------
    void workerA(uint32_t uid) {
        std::mt19937 rng(cfg_.random_seed + uid * 1009u);
        while (!stop_) {
            if (!waitPause()) break;

            // 等 Buffer1 空位，并先预留 1 个名额：
            // 否则两个 A 可能同时看到"还有 1 个空位"，后拿到刀的那个会被满的 B1 卡住，
            // 而 B 又要刀才能取货 → 死锁。
            EnterCriticalSection(&cs_);
            bool waited_b1 = false;
            while (!stop_ && static_cast<int>(b1_.size()) + b1_reserved_ >= cfg_.buffer1_cap) {
                if (!waited_b1) {
                    waited_b1 = true;
                    blocked_a_++;
                    rec_.record(uid, WorkerRole::A_Shape, EventType::WaitBufferStart, 0,
                                static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                    setState(uid, WorkerState::WaitingBuffer);
                }
                SleepConditionVariableCS(&cvB1NotFull_, &cs_, kTickMs);
            }
            if (waited_b1) {
                blocked_a_--;
                rec_.record(uid, WorkerRole::A_Shape, EventType::WaitBufferEnd, 0,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
            }
            if (stop_) { LeaveCriticalSection(&cs_); break; }
            b1_reserved_++;
            LeaveCriticalSection(&cs_);

            if (!acquireKnife(WorkerRole::A_Shape, uid)) break;

            int64_t createdTs = detail::nowUsSteady();
            int dur = sampleMs(rng, cfg_.time_a_ms);
            setState(uid, WorkerState::WorkingKnife);
            bool finishedWork = detail::interruptibleSleepMs(stop_evt_, dur);
            int64_t ts = detail::nowUsSteady();
            rec_.addKnifeBusyUs(ts - createdTs);

            uint64_t itemId = 0;
            EnterCriticalSection(&cs_);
            if (!stop_) {
                PotteryItem it;
                it.id = next_item_id_++;
                itemId = it.id;
                it.created_us = createdTs;
                it.enter_b1_us = ts;
                b1_.push_back(it);
                b1_put_++;
                addDone(uid);
                b1_reserved_--;
                rec_.record(uid, WorkerRole::A_Shape, EventType::Buffer1Put, it.id,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                WakeAllConditionVariable(&cvB1NotEmpty_);
            }
            LeaveCriticalSection(&cs_);
            (void)itemId;

            releaseKnife(WorkerRole::A_Shape, uid);
            setState(uid, WorkerState::Idle);
            if (!finishedWork) break;
        }
        setState(uid, WorkerState::Stopped);
    }

    // ---------------- 工人 B：精修上色 ----------------
    void workerB(uint32_t uid) {
        std::mt19937 rng(cfg_.random_seed + uid * 1009u);
        while (!stop_) {
            if (!waitPause()) break;

            // 等 Buffer1 有料
            EnterCriticalSection(&cs_);
            bool waited_b = false;
            while (!stop_ && b1_.empty()) {
                if (!waited_b) {
                    waited_b = true;
                    blocked_b_++;
                    rec_.record(uid, WorkerRole::B_Refine, EventType::WaitBufferStart, 0,
                                static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                    setState(uid, WorkerState::WaitingBuffer);
                }
                SleepConditionVariableCS(&cvB1NotEmpty_, &cs_, kTickMs);
            }
            // 等 Buffer2 空位，并先预留 1 个名额（同样为了不拿着刀被满的 B2 卡住）
            while (!stop_ && static_cast<int>(b2_.size()) + b2_reserved_ >= cfg_.buffer2_cap) {
                if (!waited_b) {
                    waited_b = true;
                    blocked_b_++;
                    rec_.record(uid, WorkerRole::B_Refine, EventType::WaitBufferStart, 0,
                                static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                    setState(uid, WorkerState::WaitingBuffer);
                }
                SleepConditionVariableCS(&cvB2NotFull_, &cs_, kTickMs);
            }
            if (waited_b) {
                blocked_b_--;
                rec_.record(uid, WorkerRole::B_Refine, EventType::WaitBufferEnd, 0,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
            }
            // 取料
            PotteryItem it;
            bool have = false;
            if (!stop_ && !b1_.empty()
                && static_cast<int>(b2_.size()) + b2_reserved_ < cfg_.buffer2_cap) {
                b2_reserved_++;
                it = b1_.front();
                b1_.pop_front();
                b1_take_++;
                it.leave_b1_us = detail::nowUsSteady();
                have = true;
                rec_.record(uid, WorkerRole::B_Refine, EventType::Buffer1Take, it.id,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                WakeAllConditionVariable(&cvB1NotFull_);
            }
            LeaveCriticalSection(&cs_);
            if (!have) { if (stop_) break; continue; }
            if (stop_) break;

            if (!acquireKnife(WorkerRole::B_Refine, uid)) break;

            int dur = sampleMs(rng, cfg_.time_b_ms);
            setState(uid, WorkerState::WorkingKnife);
            bool finishedWork = detail::interruptibleSleepMs(stop_evt_, dur);
            rec_.addKnifeBusyUs(static_cast<int64_t>(dur) * 1000);
            releaseKnife(WorkerRole::B_Refine, uid);

            if (stop_) break;

            // 放入 Buffer2（名额已预留，一定有空位）
            EnterCriticalSection(&cs_);
            if (b2_reserved_ > 0) b2_reserved_--;
            if (!stop_) {
                it.enter_b2_us = detail::nowUsSteady();
                b2_.push_back(it);
                b2_put_++;
                addDone(uid);
                rec_.record(uid, WorkerRole::B_Refine, EventType::Buffer2Put, it.id,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                WakeAllConditionVariable(&cvB2NotEmpty_);
            }
            LeaveCriticalSection(&cs_);

            if (kiln_pol_) kiln_pol_->onBuffer2Arrival(detail::nowUsSteady());
            setState(uid, WorkerState::Idle);
            if (!finishedWork) break;
        }
        setState(uid, WorkerState::Stopped);
    }

    // ---------------- 工人 C：烧窑 ----------------
    void workerC(uint32_t uid) {
        while (!stop_) {
            if (!waitPause()) break;

            // 等窑
            EnterCriticalSection(&cs_);
            bool waited_kiln = false;
            while (!stop_ && kiln_busy_) {
                if (!waited_kiln) {
                    waited_kiln = true;
                    blocked_c_++;
                    rec_.record(uid, WorkerRole::C_Kiln, EventType::WaitKilnStart, 0,
                                static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                    setState(uid, WorkerState::WaitingKiln);
                }
                SleepConditionVariableCS(&cvKiln_, &cs_, kTickMs);
            }
            if (waited_kiln) {
                blocked_c_--;
                rec_.record(uid, WorkerRole::C_Kiln, EventType::WaitKilnEnd, 0,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
            }
            if (stop_) { LeaveCriticalSection(&cs_); break; }
            kiln_busy_ = true;
            kiln_owner_ = uid;
            LeaveCriticalSection(&cs_);

            int target = cfg_.kiln_batch_k;
            int max_wait = -1;
            if (kiln_pol_) {
                EnterCriticalSection(&cs_);
                int cur = static_cast<int>(b2_.size());
                LeaveCriticalSection(&cs_);
                kiln_pol_->decideBatch(cur, detail::nowUsSteady(), target, max_wait);
                if (target < 1) target = 1;
                if (target > cfg_.kiln_batch_k) target = cfg_.kiln_batch_k;
            }
            auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(max_wait >= 0 ? max_wait : 0);

            std::vector<PotteryItem> batch;
            EnterCriticalSection(&cs_);
            // 等 Buffer2 凑满 target 件或超时（至少 1 件），保持物品留在 Buffer2 直到整批取出
            bool waited_b2 = false;
            while (!stop_) {
                int avail = static_cast<int>(b2_.size());
                if (avail >= target) break;
                if (avail >= 1 && max_wait >= 0 && std::chrono::steady_clock::now() >= deadline) break;
                if (!waited_b2) {
                    waited_b2 = true;
                    blocked_c_++;
                    rec_.record(uid, WorkerRole::C_Kiln, EventType::WaitBufferStart, 0,
                                static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
                    setState(uid, WorkerState::WaitingBuffer);
                }
                DWORD wait_ms = kTickMs;
                if (avail >= 1 && max_wait >= 0) {
                    auto now = std::chrono::steady_clock::now();
                    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                    wait_ms = left > 0 ? static_cast<DWORD>(std::min<long long>(left, kTickMs)) : 1;
                }
                SleepConditionVariableCS(&cvB2NotEmpty_, &cs_, wait_ms);
            }
            if (waited_b2) {
                blocked_c_--;
                rec_.record(uid, WorkerRole::C_Kiln, EventType::WaitBufferEnd, 0,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()), blockedTotal());
            }
            int64_t leaveB2Ts = detail::nowUsSteady();
            while (!stop_ && static_cast<int>(batch.size()) < target && !b2_.empty()) {
                PotteryItem item = b2_.front();
                b2_.pop_front();
                item.leave_b2_us = leaveB2Ts;
                batch.push_back(item);
            }
            if (!batch.empty()) {
                b2_take_ += batch.size();
                rec_.record(uid, WorkerRole::C_Kiln, EventType::Buffer2Take, batch.front().id,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()),
                            blockedTotal(), static_cast<int>(batch.size()));
                rec_.record(uid, WorkerRole::C_Kiln, EventType::KilnFireStart, batch.front().id,
                            static_cast<int>(b1_.size()), static_cast<int>(b2_.size()),
                            blockedTotal(), static_cast<int>(batch.size()));
                WakeAllConditionVariable(&cvB2NotFull_);
            }
            LeaveCriticalSection(&cs_);

            if (batch.empty()) {
                EnterCriticalSection(&cs_);
                kiln_busy_ = false;
                kiln_owner_ = 0;
                WakeAllConditionVariable(&cvKiln_);
                LeaveCriticalSection(&cs_);
                continue;
            }

            kiln_batch_ = static_cast<int>(batch.size());
            setState(uid, WorkerState::WorkingKiln);
            bool finishedWork = detail::interruptibleSleepMs(stop_evt_, static_cast<int>(cfg_.time_c_ms));
            rec_.addKilnBusyUs(static_cast<int64_t>(cfg_.time_c_ms) * 1000);

            // 出窑
            int64_t ts = detail::nowUsSteady();
            EnterCriticalSection(&cs_);
            finished_ += batch.size();
            addDone(uid, batch.size());
            for (auto &it : batch) {
                it.finished_us = ts;
                rec_.recordCompletedItem(it);
            }
            rec_.record(uid, WorkerRole::C_Kiln, EventType::KilnFireEnd, batch.front().id,
                        static_cast<int>(b1_.size()), static_cast<int>(b2_.size()),
                        blockedTotal(), static_cast<int>(batch.size()));
            kiln_batch_ = 0;
            kiln_busy_ = false;
            kiln_owner_ = 0;
            WakeAllConditionVariable(&cvKiln_);
            LeaveCriticalSection(&cs_);
            setState(uid, WorkerState::Idle);
            if (!finishedWork) break;
        }
        setState(uid, WorkerState::Stopped);
    }

    void timerLoop() {
        while (!stop_) {
            Sleep(50);
            if (cfg_.duration_sec > 0 && elapsedSec() >= cfg_.duration_sec) {
                stop_ = true;
                if (stop_evt_) SetEvent(stop_evt_);
                if (arb_) arb_->abortAll();
                EnterCriticalSection(&cs_);
                WakeAllConditionVariable(&cvResume_);
                WakeAllConditionVariable(&cvB1NotFull_);
                WakeAllConditionVariable(&cvB1NotEmpty_);
                WakeAllConditionVariable(&cvB2NotFull_);
                WakeAllConditionVariable(&cvB2NotEmpty_);
                WakeAllConditionVariable(&cvKnife_);
                WakeAllConditionVariable(&cvKiln_);
                LeaveCriticalSection(&cs_);
                break;
            }
        }
    }

    // ---------------- 数据成员 ----------------
    SimConfig cfg_;
    EventRecorder rec_;

    mutable CRITICAL_SECTION cs_;
    CONDITION_VARIABLE cvResume_;
    CONDITION_VARIABLE cvB1NotFull_;
    CONDITION_VARIABLE cvB1NotEmpty_;
    CONDITION_VARIABLE cvB2NotFull_;
    CONDITION_VARIABLE cvB2NotEmpty_;
    CONDITION_VARIABLE cvKnife_;
    CONDITION_VARIABLE cvKiln_;

    HANDLE stop_evt_ = nullptr;
    std::chrono::steady_clock::time_point start_tp_{};

    std::atomic<bool> stop_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> running_{false};
    std::atomic<int> blocked_a_{0}, blocked_b_{0}, blocked_c_{0};

    bool knife_busy_ = false;
    uint32_t knife_owner_ = 0;
    bool kiln_busy_ = false;
    uint32_t kiln_owner_ = 0;
    int kiln_batch_ = 0;

    std::deque<PotteryItem> b1_;
    std::deque<PotteryItem> b2_;
    uint64_t next_item_id_ = 1;
    int b1_reserved_ = 0;   // 已预留但尚未放入的 B1 名额
    int b2_reserved_ = 0;   // 已预留但尚未放入的 B2 名额
    uint64_t b1_put_ = 0, b1_take_ = 0, b2_put_ = 0, b2_take_ = 0, finished_ = 0;

    std::vector<WorkerRuntimeInfo> workers_;
    std::vector<std::thread> threads_;
    std::thread timer_thread_;

    std::unique_ptr<IKnifeArbitrator> arb_;
    std::unique_ptr<IKilnBatchPolicy> kiln_pol_;
};

std::unique_ptr<ISyncEngine> createMonitorEngine() {
    return std::make_unique<MonitorEngine>();
}

} // namespace pottery
