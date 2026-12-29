#include "common/i_scheduler.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <iostream>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using namespace pottery;

namespace {

void check(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        std::exit(1);
    }
}

void testConfigAndBottleneckModel() {
    SimConfig cfg;
    std::string err;
    check(cfg.validate(err), "default config should be valid");

    // n < k 必须被拦住
    SimConfig bad = cfg;
    bad.buffer2_cap = 2;
    bad.kiln_batch_k = 3;
    check(!bad.validate(err), "n < k must be rejected");

    // 刀受限：1000 / (60+40) = 10.0/s < 1000*3 / 200 = 15.0/s
    cfg.time_a_ms = 60.0;
    cfg.time_b_ms = 40.0;
    cfg.time_c_ms = 200.0;
    cfg.kiln_batch_k = 3;
    check(std::fabs(computeTheoreticalMaxTps(cfg) - 10.0) < 1e-6, "knife-bound theoretical TPS");

    // 窑受限：1000 / (20+20) = 25.0/s > 1000*3 / 300 = 10.0/s
    cfg.time_a_ms = 20.0;
    cfg.time_b_ms = 20.0;
    cfg.time_c_ms = 300.0;
    cfg.kiln_batch_k = 3;
    check(std::fabs(computeTheoreticalMaxTps(cfg) - 10.0) < 1e-6, "kiln-bound theoretical TPS");

    std::cout << "[PASS] Test 1: Config validation & bottleneck theoretical max TPS\n";
}

void testBackpressureDecisions() {
    SimConfig cfg;
    cfg.aging_threshold_ms = 5000.0; // 本测试关闭老化，专注验证水位策略
    cfg.b2_low_ratio = 0.30;
    cfg.b2_high_ratio = 0.80;

    auto arb = createKnifeArbitrator(cfg);

    auto runOrderCase = [&](const BufferLevels &lvl, WorkerRole expected_first, const char *label) {
        arb->reset();
        // 主线程先占刀
        check(arb->acquireKnife(WorkerRole::A_Shape, 999, lvl), "holder acquire");

        std::mutex order_mtx;
        std::vector<WorkerRole> order;
        std::atomic<int> ready{0};

        // 故意先让 A 入队，再让 B 入队，验证水位策略能打破纯 FIFO
        std::thread tA([&]() {
            ready.fetch_add(1);
            check(arb->acquireKnife(WorkerRole::A_Shape, 0, lvl), "A acquire");
            {
                std::lock_guard<std::mutex> lk(order_mtx);
                order.push_back(WorkerRole::A_Shape);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            arb->releaseKnife(lvl);
        });

        while (ready.load() < 1) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));

        std::thread tB([&]() {
            ready.fetch_add(1);
            check(arb->acquireKnife(WorkerRole::B_Refine, 100, lvl), "B acquire");
            {
                std::lock_guard<std::mutex> lk(order_mtx);
                order.push_back(WorkerRole::B_Refine);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            arb->releaseKnife(lvl);
        });

        while (ready.load() < 2) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));

        // 释放刀，观察谁先拿到
        arb->releaseKnife(lvl);
        tA.join();
        tB.join();

        check(order.size() == 2, "both A and B must complete");
        check(order[0] == expected_first, label);
    };

    // Case 2a: Buffer2 低水位 (1/6 < 0.30) -> B 必须先于更早排队的 A 拿刀
    runOrderCase(BufferLevels{3, 5, 1, 6}, WorkerRole::B_Refine, "low B2 must prioritize B");

    // Case 2b: Buffer2 高水位 (5/6 > 0.80) 且 Buffer1 >= 50% (4/5) -> 反压节流 A，优先给 B
    runOrderCase(BufferLevels{4, 5, 5, 6}, WorkerRole::B_Refine, "high B2 + high B1 must prioritize B");

    // Case 2c: Buffer1 偏空 (0/5 < 0.25) 且 Buffer2 正常 (4/6) -> 优先给 A
    runOrderCase(BufferLevels{0, 5, 4, 6}, WorkerRole::A_Shape, "low B1 + healthy B2 must prioritize A");

    std::cout << "[PASS] Test 2: Backpressure dynamic knife priority rules\n";
}

void testAgingPreventsStarvation() {
    SimConfig cfg;
    cfg.aging_threshold_ms = 60.0;
    cfg.b2_low_ratio = 0.30;
    auto arb = createKnifeArbitrator(cfg);

    // Buffer2 一直为 0，正常情况下始终优先 B
    const BufferLevels low_b2{3, 5, 0, 6};
    check(arb->acquireKnife(WorkerRole::B_Refine, 999, low_b2), "initial hold");

    std::atomic<bool> a_acquired{false};
    std::atomic<bool> stop_b{false};

    // A 在 t=0 入队等待
    std::thread tA([&]() {
        if (arb->acquireKnife(WorkerRole::A_Shape, 0, low_b2)) {
            a_acquired.store(true);
            arb->releaseKnife(low_b2);
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // 多个 B 线程不断抢刀，每次持刀 20ms，看 A 是否在超过 60ms 老化阈值后立刻插队成功
    std::vector<std::thread> b_threads;
    for (int i = 0; i < 3; ++i) {
        b_threads.emplace_back([&, i]() {
            while (!stop_b.load()) {
                if (!arb->acquireKnife(WorkerRole::B_Refine, 100 + i, low_b2)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                arb->releaseKnife(low_b2);
            }
        });
    }

    auto t0 = std::chrono::steady_clock::now();
    arb->releaseKnife(low_b2);

    while (!a_acquired.load()) {
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        check(elapsed_ms < 500, "A starved despite aging_threshold_ms=60ms!");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    stop_b.store(true);
    tA.join();
    for (auto &tb : b_threads) tb.join();

    auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - t0)
                         .count();
    std::cout << "[PASS] Test 3: Aging prevented starvation (A acquired in " << waited_ms << " ms)\n";
}

void testConcurrencyAndAbortAll() {
    SimConfig cfg;
    cfg.aging_threshold_ms = 50.0;
    auto arb = createKnifeArbitrator(cfg);

    std::atomic<int> active_holders{0};
    std::atomic<int> max_holders{0};
    std::atomic<int> total_ops{0};

    constexpr int kThreads = 12;
    constexpr int kOpsPerThread = 150;
    std::vector<std::thread> workers;
    for (int i = 0; i < kThreads; ++i) {
        workers.emplace_back([&, i]() {
            std::mt19937 rng(100 + i);
            WorkerRole role = (i % 2 == 0) ? WorkerRole::A_Shape : WorkerRole::B_Refine;
            for (int k = 0; k < kOpsPerThread; ++k) {
                BufferLevels lvl{static_cast<int>(rng() % 6), 5, static_cast<int>(rng() % 7), 6};
                check(arb->acquireKnife(role, static_cast<uint32_t>(i), lvl), "stress acquire");
                int cur = active_holders.fetch_add(1) + 1;
                int prev_max = max_holders.load();
                while (cur > prev_max && !max_holders.compare_exchange_weak(prev_max, cur)) {}
                std::this_thread::yield();
                active_holders.fetch_sub(1);
                total_ops.fetch_add(1);
                arb->releaseKnife(lvl);
            }
        });
    }
    for (auto &w : workers) w.join();

    check(max_holders.load() == 1, "knife mutual exclusion violated!");
    check(total_ops.load() == kThreads * kOpsPerThread, "all stress ops must finish");

    // 测试 abortAll() 瞬间唤醒所有阻塞线程
    arb->reset();
    BufferLevels lvl{2, 5, 2, 6};
    check(arb->acquireKnife(WorkerRole::A_Shape, 0, lvl), "hold before abort");

    std::atomic<int> aborted_count{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 8; ++i) {
        waiters.emplace_back([&, i]() {
            bool ok = arb->acquireKnife(WorkerRole::B_Refine, 100 + i, lvl);
            if (!ok) aborted_count.fetch_add(1);
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    auto t0 = std::chrono::steady_clock::now();
    arb->abortAll();
    for (auto &w : waiters) w.join();
    auto exit_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t0)
                       .count();

    check(aborted_count.load() == 8, "all 8 blocked waiters must return false on abortAll");
    check(exit_ms < 100, "abortAll must unblock all threads within 100ms");

    std::cout << "[PASS] Test 4: High-concurrency mutual exclusion (" << total_ops.load()
              << " ops) & instant abortAll (" << exit_ms << " ms)\n";
}

void testKilnBatchPolicies() {
    // FixedBatch
    {
        SimConfig cfg;
        cfg.kiln_batch_k = 4;
        cfg.kiln_policy = KilnPolicy::FixedBatch;
        auto pol = createKilnBatchPolicy(cfg);
        int tk = 0, tw = 0;
        pol->decideBatch(1, 100000, tk, tw);
        check(tk == 4 && tw == -1, "FixedBatch must return (k, -1)");
    }

    // TimeoutBatch
    {
        SimConfig cfg;
        cfg.kiln_batch_k = 4;
        cfg.kiln_timeout_ms = 350.0;
        cfg.kiln_policy = KilnPolicy::TimeoutBatch;
        auto pol = createKilnBatchPolicy(cfg);
        int tk = 0, tw = 0;
        pol->decideBatch(1, 100000, tk, tw);
        check(tk == 4 && tw == 350, "TimeoutBatch must return (k, timeout_ms)");
    }

    // DynamicBatch：上游快时 target 趋近 k，上游慢时 target 自动降小
    {
        SimConfig cfg;
        cfg.kiln_batch_k = 5;
        cfg.time_c_ms = 250.0;
        cfg.kiln_timeout_ms = 300.0;
        cfg.kiln_policy = KilnPolicy::DynamicBatch;
        auto pol = createKilnBatchPolicy(cfg);

        // 模拟上游极快：每 20ms 到一件
        for (int i = 0; i < 6; ++i) {
            pol->onBuffer2Arrival(i * 20000LL);
        }
        int tk_fast = 0, tw_fast = 0;
        pol->decideBatch(2, 110000LL, tk_fast, tw_fast);
        check(tk_fast == 5, "DynamicBatch under fast upstream should target full k=5");

        // 模拟上游极慢：每 400ms 到一件
        pol->reset();
        for (int i = 0; i < 5; ++i) {
            pol->onBuffer2Arrival(i * 400000LL);
        }
        int tk_slow = 0, tw_slow = 0;
        pol->decideBatch(1, 1700000LL, tk_slow, tw_slow);
        check(tk_slow < 5 && tk_slow >= 1, "DynamicBatch under slow upstream should reduce target_k");
        check(tw_slow > 0 && tw_slow <= 300, "DynamicBatch max_wait_ms should stay within budget");

        // Buffer2 已经攒满 k 件时直接按满窑目标 k 触发，且给非零时间预算防截断
        int tk_full = 0, tw_full = 0;
        pol->decideBatch(5, 1700000LL, tk_full, tw_full);
        check(tk_full == 5 && tw_full > 0, "DynamicBatch with k items ready should target k with positive wait budget");
    }

    std::cout << "[PASS] Test 5: All 3 KilnBatchPolicy modes (Fixed / Timeout / Dynamic)\n";
}

} // namespace

int main() {
    testConfigAndBottleneckModel();
    testBackpressureDecisions();
    testAgingPreventsStarvation();
    testConcurrencyAndAbortAll();
    testKilnBatchPolicies();
    std::cout << "\nALL SCHEDULER TESTS PASSED!\n";
    return 0;
}
