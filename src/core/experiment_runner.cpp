#include "common/i_scheduler.h"
#include "common/i_storage.h"
#include "common/i_sync_engine.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace pottery;

const char *syncModeName(SyncMode m) {
    switch (m) {
        case SyncMode::WinSemaphore: return "WinSemaphore";
        case SyncMode::AndSemaphoreSet: return "AndSemaphoreSet";
        case SyncMode::Monitor: return "Monitor";
        case SyncMode::LockFreeRing: return "LockFreeRing";
    }
    return "Unknown";
}

const char *knifePolicyName(KnifePolicy p) {
    return (p == KnifePolicy::BackpressureAging) ? "BackpressureAging" : "DefaultOS";
}

const char *kilnPolicyName(KilnPolicy p) {
    switch (p) {
        case KilnPolicy::FixedBatch: return "FixedBatch";
        case KilnPolicy::TimeoutBatch: return "TimeoutBatch";
        case KilnPolicy::DynamicBatch: return "DynamicBatch";
    }
    return "Unknown";
}

struct ExpRow {
    std::string group_tag;
    SimConfig cfg;
    SimSummary sum;
};

bool runOneCase(const SimConfig &cfg,
                const std::string &notes,
                IStorage *storage,
                SimSummary &out_sum,
                std::string &err_msg) {
    auto engine = createSyncEngine(cfg.sync_mode);
    if (!engine) {
        err_msg = "createSyncEngine returned nullptr";
        return false;
    }
    if (!engine->start(cfg, err_msg)) {
        return false;
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(cfg.duration_sec + 3);
    while (engine->isRunning() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    engine->stop();

    const RuntimeSnapshot snap = engine->getSnapshot();
    out_sum = computeSummary(cfg, snap, engine->getRecorder());
    if (out_sum.theoretical_max_tps <= 0.0) {
        out_sum.theoretical_max_tps = computeTheoreticalMaxTps(cfg);
    }

    if (storage) {
        ExperimentRecord rec;
        rec.notes = notes;
        rec.config = cfg;
        rec.summary = out_sum;
        std::string save_err;
        if (!storage->saveRecord(rec, save_err)) {
            std::cerr << "  [WARN] saveRecord failed: " << save_err << "\n";
        }
    }
    return true;
}

bool writeCsv(const std::string &path, const std::vector<ExpRow> &rows) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs.is_open()) {
        return false;
    }
    // 写入 UTF-8 BOM，方便 Excel 直接双击打开不乱码
    ofs << "\xEF\xBB\xBF";
    ofs << "group,exp_name,sync_mode,knife_policy,kiln_policy,m,n,k,num_a,num_b,num_c,"
           "tA_ms,tB_ms,tC_ms,duration_s,finished_items,tps,theoretical_max_tps,"
           "avg_latency_ms,b1_avg_len,b2_avg_len,knife_util,kiln_idle,kiln_fill,"
           "block_events,jain_a,jain_b,little_obs_L,little_pred_L,little_rel_err\n";

    ofs << std::fixed << std::setprecision(4);
    for (const auto &r : rows) {
        ofs << r.group_tag << ","
            << r.cfg.experiment_name << ","
            << syncModeName(r.cfg.sync_mode) << ","
            << knifePolicyName(r.cfg.knife_policy) << ","
            << kilnPolicyName(r.cfg.kiln_policy) << ","
            << r.cfg.buffer1_cap << ","
            << r.cfg.buffer2_cap << ","
            << r.cfg.kiln_batch_k << ","
            << r.cfg.num_a << ","
            << r.cfg.num_b << ","
            << r.cfg.num_c << ","
            << r.cfg.time_a_ms << ","
            << r.cfg.time_b_ms << ","
            << r.cfg.time_c_ms << ","
            << r.sum.total_duration_sec << ","
            << r.sum.finished_items << ","
            << r.sum.throughput_per_sec << ","
            << r.sum.theoretical_max_tps << ","
            << r.sum.avg_item_latency_ms << ","
            << r.sum.b1_time_avg_len << ","
            << r.sum.b2_time_avg_len << ","
            << r.sum.knife_util_ratio << ","
            << r.sum.kiln_idle_ratio << ","
            << r.sum.avg_kiln_fill_ratio << ","
            << r.sum.total_block_events << ","
            << r.sum.jain_fairness_a << ","
            << r.sum.jain_fairness_b << ","
            << r.sum.little_observed_L << ","
            << r.sum.little_predicted_L << ","
            << r.sum.little_rel_error << "\n";
    }
    return true;
}

void printRowSummary(const ExpRow &r) {
    std::cout << std::fixed << std::setprecision(2)
              << "  [" << r.group_tag << "] " << r.cfg.experiment_name
              << " | done=" << r.sum.finished_items
              << " | tps=" << r.sum.throughput_per_sec << "/" << r.sum.theoretical_max_tps
              << " | lat=" << r.sum.avg_item_latency_ms << "ms"
              << " | kiln_idle=" << (r.sum.kiln_idle_ratio * 100.0) << "%"
              << " | blocks=" << r.sum.total_block_events
              << " | jain(A/B)=" << std::setprecision(3) << r.sum.jain_fairness_a << "/" << r.sum.jain_fairness_b
              << " | little_err=" << std::setprecision(2) << (r.sum.little_rel_error * 100.0) << "%\n";
}

// 实验一：四种同步机制同台对照
void runExp1SyncModes(int duration_sec, IStorage *storage) {
    std::cout << "\n=== 实验一：四种同步内核对比 ===\n";
    std::vector<ExpRow> rows;
    const SyncMode modes[] = {
        SyncMode::WinSemaphore,
        SyncMode::AndSemaphoreSet,
        SyncMode::Monitor,
        SyncMode::LockFreeRing
    };
    for (SyncMode m : modes) {
        SimConfig cfg;
        cfg.experiment_name = std::string("实验一_") + syncModeName(m);
        cfg.buffer1_cap = 6;
        cfg.buffer2_cap = 6;
        cfg.kiln_batch_k = 3;
        cfg.num_a = 3;
        cfg.num_b = 3;
        cfg.num_c = 2;
        cfg.time_a_ms = 25.0;
        cfg.time_b_ms = 25.0;
        cfg.time_c_ms = 140.0;
        cfg.duration_sec = duration_sec;
        cfg.sync_mode = m;
        cfg.knife_policy = KnifePolicy::DefaultOS;
        cfg.kiln_policy = KilnPolicy::FixedBatch;

        SimSummary sum;
        std::string err;
        if (runOneCase(cfg, "实验一：四种同步内核对比", storage, sum, err)) {
            rows.push_back({"exp1_sync", cfg, sum});
            printRowSummary(rows.back());
        } else {
            std::cerr << "  FAILED (" << cfg.experiment_name << "): " << err << "\n";
        }
    }
    writeCsv("./data/exp1_sync_modes.csv", rows);
}

// 实验二：刀受限 / 窑受限 / 临界波动三类工况下的抢刀调度对比
void runExp2KnifeScheduling(int duration_sec, IStorage *storage) {
    std::cout << "\n=== 实验二：三类工况下默认抢刀 vs 反压防饥饿调度 ===\n";
    struct Regime {
        std::string tag;
        std::string cn;
        double ta, tb, tc;
        int m, n, k;
    };
    const std::vector<Regime> regimes = {
        {"knife_bound", "刀受限",   70.0, 70.0, 180.0, 5, 6, 3},
        {"kiln_bound",  "窑受限",   30.0, 30.0, 360.0, 6, 6, 3},
        {"critical",    "临界波动", 45.0, 45.0, 270.0, 5, 6, 3}
    };

    std::vector<ExpRow> rows;
    for (const auto &rg : regimes) {
        for (KnifePolicy kp : {KnifePolicy::DefaultOS, KnifePolicy::BackpressureAging}) {
            SimConfig cfg;
            cfg.experiment_name = "实验二_" + rg.cn + "_" +
                                  (kp == KnifePolicy::BackpressureAging ? "反压老化" : "默认抢刀");
            cfg.buffer1_cap = rg.m;
            cfg.buffer2_cap = rg.n;
            cfg.kiln_batch_k = rg.k;
            cfg.num_a = 3;
            cfg.num_b = 3;
            cfg.num_c = 1;
            cfg.time_a_ms = rg.ta;
            cfg.time_b_ms = rg.tb;
            cfg.time_c_ms = rg.tc;
            cfg.duration_sec = duration_sec;
            cfg.sync_mode = SyncMode::WinSemaphore;
            cfg.knife_policy = kp;
            cfg.kiln_policy = KilnPolicy::FixedBatch;

            SimSummary sum;
            std::string err;
            if (runOneCase(cfg, "实验二：抢刀调度对比(" + rg.cn + ")", storage, sum, err)) {
                rows.push_back({rg.tag, cfg, sum});
                printRowSummary(rows.back());
            } else {
                std::cerr << "  FAILED (" << cfg.experiment_name << "): " << err << "\n";
            }
        }
    }
    writeCsv("./data/exp2_knife_scheduling.csv", rows);
}

// 实验三：低/中/高上游速率下三种入窑策略的权衡曲线（满窑率 vs 平均延迟）
void runExp3KilnBatching(int duration_sec, IStorage *storage) {
    std::cout << "\n=== 实验三：三种入窑策略（固定批 / 超时入窑 / 动态调k）对比 ===\n";
    struct SpeedCase {
        std::string tag;
        std::string cn;
        double ta, tb, tc;
    };
    const std::vector<SpeedCase> cases = {
        {"slow_upstream",   "慢上游", 120.0, 120.0, 240.0},
        {"medium_upstream", "中上游",  60.0,  60.0, 240.0},
        {"fast_upstream",   "快上游",  30.0,  30.0, 240.0}
    };

    std::vector<ExpRow> rows;
    for (const auto &sc : cases) {
        for (KilnPolicy kp : {KilnPolicy::FixedBatch, KilnPolicy::TimeoutBatch, KilnPolicy::DynamicBatch}) {
            SimConfig cfg;
            std::string kp_cn = (kp == KilnPolicy::FixedBatch) ? "固定批"
                              : (kp == KilnPolicy::TimeoutBatch) ? "超时入窑" : "动态调k";
            cfg.experiment_name = "实验三_" + sc.cn + "_" + kp_cn;
            cfg.buffer1_cap = 5;
            cfg.buffer2_cap = 8;
            cfg.kiln_batch_k = 4;
            cfg.num_a = 2;
            cfg.num_b = 2;
            cfg.num_c = 1;
            cfg.time_a_ms = sc.ta;
            cfg.time_b_ms = sc.tb;
            cfg.time_c_ms = sc.tc;
            cfg.kiln_timeout_ms = 350.0;
            cfg.duration_sec = duration_sec;
            cfg.sync_mode = SyncMode::WinSemaphore;
            cfg.knife_policy = KnifePolicy::BackpressureAging;
            cfg.kiln_policy = kp;

            SimSummary sum;
            std::string err;
            if (runOneCase(cfg, "实验三：入窑策略对比(" + sc.cn + ")", storage, sum, err)) {
                rows.push_back({sc.tag, cfg, sum});
                printRowSummary(rows.back());
            } else {
                std::cerr << "  FAILED (" << cfg.experiment_name << "): " << err << "\n";
            }
        }
    }
    writeCsv("./data/exp3_kiln_batching.csv", rows);
}

// 实验四：缓冲区容量 (m, n, k) 扫参与 Little 定律验证
void runExp4ParamSweepAndLittle(int duration_sec, IStorage *storage) {
    std::cout << "\n=== 实验四：缓冲区容量 (m, n, k) 扫参与 Little 定律验证 ===\n";
    struct SweepPoint { int m, n, k; };
    const std::vector<SweepPoint> points = {
        {2, 3, 3}, {4, 4, 3}, {4, 6, 3}, {6, 6, 3}, {8, 8, 3}, {6, 9, 4}, {10, 10, 5}
    };

    std::vector<ExpRow> rows;
    for (const auto &pt : points) {
        SimConfig cfg;
        std::ostringstream oss;
        oss << "实验四_m" << pt.m << "_n" << pt.n << "_k" << pt.k;
        cfg.experiment_name = oss.str();
        cfg.buffer1_cap = pt.m;
        cfg.buffer2_cap = pt.n;
        cfg.kiln_batch_k = pt.k;
        cfg.num_a = 2;
        cfg.num_b = 2;
        cfg.num_c = 1;
        cfg.time_a_ms = 40.0;
        cfg.time_b_ms = 40.0;
        cfg.time_c_ms = 240.0;
        cfg.duration_sec = duration_sec;
        cfg.sync_mode = SyncMode::WinSemaphore;
        cfg.knife_policy = KnifePolicy::BackpressureAging;
        cfg.kiln_policy = KilnPolicy::FixedBatch;

        SimSummary sum;
        std::string err;
        if (runOneCase(cfg, "实验四：容量扫参与Little定律验证", storage, sum, err)) {
            rows.push_back({"sweep", cfg, sum});
            printRowSummary(rows.back());
        } else {
            std::cerr << "  FAILED (" << cfg.experiment_name << "): " << err << "\n";
        }
    }
    writeCsv("./data/exp4_param_sweep_little.csv", rows);
}

} // namespace

int main(int argc, char *argv[]) {
    std::string which = "all";
    std::string json_path = "./data/experiments.json";
    int duration_sec = 15;
    bool reset_json = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.rfind("--exp=", 0) == 0) {
            which = arg.substr(6);
        } else if (arg.rfind("--duration=", 0) == 0) {
            duration_sec = std::max(1, std::stoi(arg.substr(11)));
        } else if (arg.rfind("--json=", 0) == 0) {
            json_path = arg.substr(7);
        } else if (arg == "--reset-json") {
            reset_json = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: pottery_exp [--exp=all|1|2|3|4] [--duration=15] [--json=./data/experiments.json] [--reset-json]\n";
            return 0;
        }
    }

    if (reset_json && std::filesystem::exists(json_path)) {
        std::filesystem::remove(json_path);
    }
    auto storage = createStorage(json_path);

    std::cout << "pottery_exp running: exp=" << which << ", duration=" << duration_sec
              << "s/case, json=" << json_path << "\n";
    if (which == "all" || which == "1") runExp1SyncModes(duration_sec, storage.get());
    if (which == "all" || which == "2") runExp2KnifeScheduling(duration_sec, storage.get());
    if (which == "all" || which == "3") runExp3KilnBatching(duration_sec, storage.get());
    if (which == "all" || which == "4") runExp4ParamSweepAndLittle(duration_sec, storage.get());

    std::cout << "\n全部指定实验运行完毕，CSV 与 JSON 历史记录已保存至 ./data/ 目录。\n";
    return 0;
}
