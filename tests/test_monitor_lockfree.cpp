// 成员 4 独立自测：管程引擎 + 无锁环形队列引擎 + 汇总统计 + JSON 存取
// 不依赖宋宸宇/刘阳/左恒健的代码（stub_common.cpp 提供最小桩）
#include <memory>   // i_storage.h 未自带 <memory>
#include "common/event_recorder.h"
#include "common/i_storage.h"
#include "common/i_sync_engine.h"
#include "common/types.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace pottery;

namespace {
int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond) { std::printf("  [OK]   %s\n", msg); }                      \
        else { std::printf("  [FAIL] %s\n", msg); ++g_fail; }                 \
    } while (0)

SimConfig makeCfg(SyncMode mode) {
    SimConfig c;
    c.experiment_name = "成员4自测";
    c.buffer1_cap = 5;
    c.buffer2_cap = 6;
    c.kiln_batch_k = 3;
    c.num_a = 2;
    c.num_b = 2;
    c.num_c = 1;
    c.time_a_ms = 20.0;
    c.time_b_ms = 15.0;
    c.time_c_ms = 60.0;
    c.random_interval = false;
    c.random_seed = 42;
    c.duration_sec = 3;
    c.sync_mode = mode;
    c.knife_policy = KnifePolicy::DefaultOS;
    c.kiln_policy = KilnPolicy::FixedBatch;
    return c;
}

std::unique_ptr<ISyncEngine> makeEngine(SyncMode mode) {
    return createSyncEngine(mode);
}

// 跑一个引擎：启动 → 中途暂停/继续 → 等它自动结束
void runEngine(const char *label, SyncMode mode) {
    std::printf("\n===== 引擎：%s =====\n", label);
    auto engine = makeEngine(mode);
    if (!engine) { std::printf("  [FAIL] 工厂返回空\n"); ++g_fail; return; }
    std::printf("  name: %s\n", engine->name().c_str());

    std::string err;
    SimConfig cfg = makeCfg(mode);
    bool started = engine->start(cfg, err);
    CHECK(started, "start() 成功");
    if (!started) { std::printf("  err: %s\n", err.c_str()); return; }

    // 暂停 300ms 再继续
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    engine->pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    RuntimeSnapshot sPaused = engine->getSnapshot();
    CHECK(sPaused.is_paused, "pause() 后快照 is_paused=true");
    engine->resume();
    CHECK(!engine->getSnapshot().is_paused, "resume() 后 is_paused=false");

    // 等自动结束（duration_sec=3）
    auto t0 = std::chrono::steady_clock::now();
    while (engine->isRunning() &&
           std::chrono::steady_clock::now() - t0 < std::chrono::seconds(8)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    CHECK(!engine->isRunning(), "定时 3 秒后自动停止");

    // 秒停：再 stop 一次应该很快
    auto st0 = std::chrono::steady_clock::now();
    engine->stop();
    auto stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - st0).count();
    CHECK(stopMs < 300, "stop() 在 300ms 内返回");

    RuntimeSnapshot fin = engine->getSnapshot();
    std::printf("  快照: b1_put=%llu b1_take=%llu b2_put=%llu b2_take=%llu finished=%llu\n",
                (unsigned long long)fin.b1_total_put, (unsigned long long)fin.b1_total_take,
                (unsigned long long)fin.b2_total_put, (unsigned long long)fin.b2_total_take,
                (unsigned long long)fin.total_finished_items);

    // 数据守恒
    CHECK(fin.b1_total_put >= fin.b1_total_take, "数据守恒: b1_put >= b1_take");
    CHECK(fin.b1_total_take >= fin.b2_total_put, "数据守恒: b1_take >= b2_put");
    CHECK(fin.b2_total_put >= fin.b2_total_take, "数据守恒: b2_put >= b2_take");
    CHECK(fin.b2_total_take >= fin.total_finished_items, "数据守恒: b2_take >= finished");
    CHECK(fin.total_finished_items > 0, "完成件数 > 0");
    CHECK(fin.b1_count >= 0 && fin.b1_count <= cfg.buffer1_cap, "b1 占用在 [0, m]");
    CHECK(fin.b2_count >= 0 && fin.b2_count <= cfg.buffer2_cap, "b2 占用在 [0, n]");

    // 汇总统计
    SimSummary sum = computeSummary(cfg, fin, engine->getRecorder());
    std::printf("  汇总: finished=%llu throughput=%.2f/s 理论上限=%.2f/s 平均延迟=%.1fms\n",
                (unsigned long long)sum.finished_items, sum.throughput_per_sec,
                sum.theoretical_max_tps, sum.avg_item_latency_ms);
    std::printf("        L1=%.2f L2=%.2f 观测L=%.2f 推算L=%.2f 误差=%.3f JainA=%.3f JainB=%.3f\n",
                sum.b1_time_avg_len, sum.b2_time_avg_len, sum.little_observed_L,
                sum.little_predicted_L, sum.little_rel_error,
                sum.jain_fairness_a, sum.jain_fairness_b);
    CHECK(sum.throughput_per_sec > 0, "吞吐率 > 0");
    CHECK(sum.throughput_per_sec <= sum.theoretical_max_tps * 1.25,
          "吞吐率不超过理论上限(允许 25% 误差)");
    CHECK(sum.jain_fairness_a >= 0.0 && sum.jain_fairness_a <= 1.0 + 1e-9, "Jain(A) 在 [0,1]");
    CHECK(sum.jain_fairness_b >= 0.0 && sum.jain_fairness_b <= 1.0 + 1e-9, "Jain(B) 在 [0,1]");
    CHECK(sum.little_rel_error >= 0.0, "Little 误差非负");
    CHECK(sum.knife_util_ratio >= 0.0 && sum.knife_util_ratio <= 1.0 + 1e-6, "刀利用率在 [0,1]");
    CHECK(sum.kiln_idle_ratio >= 0.0 && sum.kiln_idle_ratio <= 1.0 + 1e-6, "窑空闲率在 [0,1]");

    // 事件记录
    auto events = engine->getRecorder().copyEvents();
    auto items = engine->getRecorder().copyCompletedItems();
    std::printf("  事件数=%zu 完成项=%zu\n", events.size(), items.size());
    CHECK(!events.empty(), "事件记录非空");
    CHECK(!items.empty(), "完成陶器记录非空");

    // 非法参数校验
    SimConfig bad = cfg;
    bad.buffer2_cap = 1;
    bad.kiln_batch_k = 3;
    std::string err2;
    CHECK(!engine->start(bad, err2) && !err2.empty(), "n < k 时 start() 拒绝并给出原因");
}

void testStorage() {
    std::printf("\n===== JSON 存取与 CSV 导出 =====\n");
    std::string dir = "build/test_data";
    std::filesystem::create_directories(dir);
    std::string file = dir + "/experiments.json";
    std::filesystem::remove(file);

    auto storage = createStorage(file);
    std::string err;

    // 造两条记录
    ExperimentRecord r1;
    r1.config = makeCfg(SyncMode::Monitor);
    r1.notes = "管程方案";
    r1.summary.finished_items = 120;
    r1.summary.throughput_per_sec = 40.0;
    ExperimentRecord r2;
    r2.config = makeCfg(SyncMode::LockFreeRing);
    r2.config.experiment_name = "无锁方案";
    r2.notes = "无锁环形队列";
    r2.summary.finished_items = 150;
    r2.summary.throughput_per_sec = 50.0;

    CHECK(storage->saveRecord(r1, err), "saveRecord r1");
    CHECK(storage->saveRecord(r2, err), "saveRecord r2");
    CHECK(!r1.record_id.empty() && !r2.record_id.empty(), "自动生成 record_id");

    auto all = storage->loadAllRecords(err);
    CHECK(all.size() == 2, "loadAllRecords 返回 2 条");
    auto q = storage->queryRecords("无锁", -1);
    CHECK(q.size() == 1, "queryRecords 关键字过滤");
    auto q2 = storage->queryRecords("", static_cast<int>(SyncMode::Monitor));
    CHECK(q2.size() == 1, "queryRecords 按 sync_mode 过滤");

    std::string csv = dir + "/export.csv";
    CHECK(storage->exportCsv(all, csv, err), "exportCsv 成功");
    CHECK(std::filesystem::exists(csv), "CSV 文件已生成");

    // 重新打开，验证持久化
    auto storage2 = createStorage(file);
    auto all2 = storage2->loadAllRecords(err);
    CHECK(all2.size() == 2 && all2[0].config.buffer1_cap == 5, "重新打开后数据还在");

    CHECK(storage2->deleteRecord(all2[0].record_id, err), "deleteRecord 成功");
    auto all3 = storage2->loadAllRecords(err);
    CHECK(all3.size() == 1, "删除后剩 1 条");

    std::string err3;
    CHECK(!storage2->deleteRecord("not_exist_id", err3) && !err3.empty(),
          "删除不存在的记录返回 false");
}

} // namespace

int main() {
    std::printf("成员 4 独立自测开始\n");
    runEngine("管程 Monitor", SyncMode::Monitor);
    runEngine("无锁 LockFreeRing", SyncMode::LockFreeRing);
    testStorage();

    std::printf("\n================ 结果 ================\n");
    if (g_fail == 0) std::printf("全部通过（0 项失败）\n");
    else std::printf("有 %d 项失败\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
