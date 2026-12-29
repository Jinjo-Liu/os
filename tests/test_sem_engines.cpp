#include "common/event_recorder.h"
#include "common/i_sync_engine.h"

#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void checkCond(bool ok, const char *expr, int line, const std::string &detail = "") {
    if (!ok) {
        ++g_failures;
        std::cerr << "[FAIL] Line " << line << ": (" << expr << ") " << detail << "\n";
    }
}

#define CHECK(expr) checkCond(static_cast<bool>(expr), #expr, __LINE__)
#define CHECK_MSG(expr, msg) checkCond(static_cast<bool>(expr), #expr, __LINE__, (msg))

void testEventRecorderConcurrent() {
    std::cout << "=== [1/5] Testing EventRecorder Concurrency, Monotonicity & Cap ===\n";
    pottery::EventRecorder rec;
    rec.reset(true, 5000);

    std::vector<std::thread> workers;
    for (uint32_t t = 0; t < 8; ++t) {
        workers.emplace_back([&rec, t]() {
            for (int i = 0; i < 1000; ++i) {
                rec.record(t, pottery::WorkerRole::A_Shape, pottery::EventType::Buffer1Put,
                           static_cast<uint64_t>(i + 1), 2, 3, 1, 0);
                rec.addKnifeBusyUs(10);
                rec.addKilnBusyUs(5);
            }
        });
    }
    for (auto &w : workers) w.join();

    const auto events = rec.copyEvents();
    CHECK(events.size() == 5000); // 8000 recorded, capped cleanly at 5000
    for (size_t i = 1; i < events.size(); ++i) {
        if (events[i].ts_us < events[i - 1].ts_us) {
            CHECK_MSG(false, "Event timestamps must be monotonically non-decreasing");
            break;
        }
    }
    CHECK(rec.totalKnifeBusyUs() == 80000);
    CHECK(rec.totalKilnBusyUs() == 40000);

    // Disabled mode test
    rec.reset(false, 1000);
    rec.record(0, pottery::WorkerRole::A_Shape, pottery::EventType::Buffer1Put, 1, 1, 0, 0);
    CHECK(rec.copyEvents().empty());
    std::cout << "  PASS: 8-thread 8000-event cap(5000) & monotonic timestamps verified.\n";
}

void testInvalidConfigRejected(pottery::SyncMode mode, const std::string &label) {
    auto engine = pottery::createSyncEngine(mode);
    std::string err;

    // n < k 死锁参数必须被拒绝
    pottery::SimConfig bad = {};
    bad.buffer1_cap = 4;
    bad.buffer2_cap = 2;
    bad.kiln_batch_k = 3;
    CHECK(!engine->start(bad, err));
    CHECK(!err.empty());

    // m = 0 非法参数
    pottery::SimConfig bad2 = {};
    bad2.buffer1_cap = 0;
    CHECK(!engine->start(bad2, err));

    std::cout << "  PASS [" << label << "]: Invalid config (n < k, m = 0) rejected (" << err << ").\n";
}

void testEngineFiveSecondRunAndInvariants(pottery::SyncMode mode, const std::string &label) {
    auto engine = pottery::createSyncEngine(mode);

    pottery::SimConfig cfg;
    cfg.experiment_name = label + "_5s_自测";
    cfg.buffer1_cap = 5;
    cfg.buffer2_cap = 7;
    cfg.kiln_batch_k = 3;
    cfg.num_a = 3;
    cfg.num_b = 3;
    cfg.num_c = 2; // 多烧窑工人并发测试，验证不会分摊余料死锁
    cfg.time_a_ms = 18.0;
    cfg.time_b_ms = 16.0;
    cfg.time_c_ms = 45.0;
    cfg.random_interval = true;
    cfg.random_seed = 20261226;
    cfg.duration_sec = 5; // 严格按文档 5.2 自测标准跑满 5 秒
    cfg.sync_mode = mode;

    std::string err;
    CHECK_MSG(engine->start(cfg, err), err);
    CHECK(engine->isRunning());

    // 运行期间每 25ms 采样校验实时快照不变量，并在第 1.5s 注入一次 pause/resume
    bool paused_tested = false;
    double snap_at_pause = 0.0;
    while (engine->isRunning()) {
        const auto snap = engine->getSnapshot();
        CHECK(snap.b1_count >= 0 && snap.b1_count <= cfg.buffer1_cap);
        CHECK(snap.b2_count >= 0 && snap.b2_count <= cfg.buffer2_cap);
        CHECK(snap.b1_count + snap.b1_free == cfg.buffer1_cap);
        CHECK(snap.b2_count + snap.b2_free == cfg.buffer2_cap);
        CHECK(snap.blocked_a >= 0 && snap.blocked_b >= 0 && snap.blocked_c >= 0);
        CHECK(snap.blocked_total == snap.blocked_a + snap.blocked_b + snap.blocked_c);
        CHECK(snap.b1_total_put >= snap.b1_total_take);
        CHECK(snap.b1_total_take >= snap.b2_total_put);
        CHECK(snap.b2_total_put >= snap.b2_total_take);
        CHECK(snap.b2_total_take >= snap.total_finished_items);

        if (!paused_tested && snap.elapsed_sec >= 1.2) {
            paused_tested = true;
            engine->pause();
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            const auto ps1 = engine->getSnapshot();
            CHECK(ps1.is_paused);
            snap_at_pause = ps1.elapsed_sec;
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
            const auto ps2 = engine->getSnapshot();
            // 暂停期间有效运行时间不得增长！
            CHECK_MSG(std::abs(ps2.elapsed_sec - snap_at_pause) < 0.02,
                      "Paused duration must not be counted in elapsed_sec");
            engine->resume();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    engine->stop(); // 幂等清理校验
    const auto fin = engine->getSnapshot();
    const auto &rec = engine->getRecorder();
    const auto events = rec.copyEvents();
    const auto items = rec.copyCompletedItems();

    // 核心守恒方程校验
    CHECK(!fin.is_running);
    CHECK(fin.blocked_total == 0);
    CHECK(fin.b1_total_put >= fin.b1_total_take);
    CHECK(fin.b1_total_take >= fin.b2_total_put);
    CHECK(fin.b2_total_put >= fin.b2_total_take);
    CHECK(fin.b2_total_take >= fin.total_finished_items);
    CHECK(fin.total_finished_items > 0);
    CHECK(fin.b1_total_put - fin.b1_total_take == static_cast<uint64_t>(fin.b1_count));
    CHECK(fin.b2_total_put - fin.b2_total_take == static_cast<uint64_t>(fin.b2_count));

    // 各角色工人完成件数之和校验
    uint64_t sum_a = 0, sum_b = 0, sum_c = 0;
    for (const auto &w : fin.workers) {
        CHECK(w.state == pottery::WorkerState::Stopped);
        if (w.role == pottery::WorkerRole::A_Shape) sum_a += w.completed_count;
        else if (w.role == pottery::WorkerRole::B_Refine) sum_b += w.completed_count;
        else if (w.role == pottery::WorkerRole::C_Kiln) sum_c += w.completed_count;
    }
    CHECK(sum_a == fin.b1_total_put);
    CHECK(sum_b == fin.b2_total_put);
    CHECK(sum_c == fin.total_finished_items);

    // 事件流与已完成陶器生命周期时间戳单调性校验
    CHECK(!events.empty());
    CHECK(items.size() == fin.total_finished_items);
    CHECK(rec.totalKnifeBusyUs() > 0);
    CHECK(rec.totalKilnBusyUs() > 0);

    for (const auto &it : items) {
        CHECK(it.id > 0);
        CHECK(0 <= it.created_us && it.created_us <= it.enter_b1_us);
        CHECK(it.enter_b1_us <= it.leave_b1_us);
        CHECK(it.leave_b1_us <= it.enter_b2_us);
        CHECK(it.enter_b2_us <= it.leave_b2_us);
        CHECK(it.leave_b2_us <= it.finished_us);
    }

    std::cout << "  PASS [" << engine->name() << "]: 5.0s active run (excluding 470ms pause) -> "
              << "elapsed=" << std::fixed << std::setprecision(2) << fin.elapsed_sec << "s"
              << ", B1(" << fin.b1_total_put << "/" << fin.b1_total_take << ", rem=" << fin.b1_count << ")"
              << ", B2(" << fin.b2_total_put << "/" << fin.b2_total_take << ", rem=" << fin.b2_count << ")"
              << ", Fired=" << fin.total_finished_items
              << ", Events=" << events.size() << "\n";
}

void testFastStopAndStopWhilePaused(pottery::SyncMode mode, const std::string &label) {
    auto engine = pottery::createSyncEngine(mode);

    // 1. 长耗时下秒停测试（单步 5000ms，验证 < 300ms 硬性秒停红线）
    pottery::SimConfig cfg;
    cfg.time_a_ms = 5000.0;
    cfg.time_b_ms = 5000.0;
    cfg.time_c_ms = 5000.0;
    cfg.duration_sec = 0;
    cfg.sync_mode = mode;

    std::string err;
    CHECK(engine->start(cfg, err));
    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    const auto t0 = std::chrono::steady_clock::now();
    engine->stop();
    const auto t1 = std::chrono::steady_clock::now();
    const double stop_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    CHECK_MSG(stop_ms < 300.0, "stop() must finish within 300ms even during 5000ms simulated work!");

    // 2. 暂停状态下直接点击停止测试（不得死锁）
    cfg.time_a_ms = 15.0;
    cfg.time_b_ms = 15.0;
    cfg.time_c_ms = 30.0;
    cfg.knife_policy = pottery::KnifePolicy::BackpressureAging;
    cfg.kiln_policy = pottery::KilnPolicy::TimeoutBatch;
    cfg.kiln_timeout_ms = 60.0;
    CHECK(engine->start(cfg, err));
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    engine->pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    const auto p0 = std::chrono::steady_clock::now();
    engine->stop();
    const auto p1 = std::chrono::steady_clock::now();
    const double pause_stop_ms = std::chrono::duration<double, std::milli>(p1 - p0).count();
    CHECK_MSG(pause_stop_ms < 300.0, "stop() while paused must not deadlock!");

    std::cout << "  PASS [" << label << "]: Interruptible stop()=" << std::fixed << std::setprecision(2)
              << stop_ms << "ms (<300ms SLA), stop-while-paused=" << pause_stop_ms << "ms.\n";
}

} // namespace

int main() {
    std::cout << "================================================================\n";
    std::cout << "  OS Course Design - Member 2 (Song Chenyu) Self-Test Suite\n";
    std::cout << "================================================================\n";

    testEventRecorderConcurrent();

    std::cout << "\n=== [2/5] Testing Invalid Parameter Validation ===\n";
    testInvalidConfigRejected(pottery::SyncMode::WinSemaphore, "WinSemaphore");
    testInvalidConfigRejected(pottery::SyncMode::AndSemaphoreSet, "AndSemaphoreSet");

    std::cout << "\n=== [3/5] Testing WinSemaphoreEngine (5s Run + Pause/Resume + Conservation) ===\n";
    testEngineFiveSecondRunAndInvariants(pottery::SyncMode::WinSemaphore, "WinSemaphore");

    std::cout << "\n=== [4/5] Testing AndSemaphoreSetEngine (5s Run + Pause/Resume + Conservation) ===\n";
    testEngineFiveSecondRunAndInvariants(pottery::SyncMode::AndSemaphoreSet, "AndSemaphoreSet");

    std::cout << "\n=== [5/5] Testing <300ms Interruptible Stop & Stop-While-Paused ===\n";
    testFastStopAndStopWhilePaused(pottery::SyncMode::WinSemaphore, "WinSemaphore");
    testFastStopAndStopWhilePaused(pottery::SyncMode::AndSemaphoreSet, "AndSemaphoreSet");

    std::cout << "================================================================\n";
    if (g_failures == 0) {
        std::cout << "  ALL TESTS PASSED (0 failures)!\n";
        std::cout << "================================================================\n";
        return 0;
    }
    std::cerr << "  TESTS FAILED (" << g_failures << " failures)!\n";
    return 1;
}
