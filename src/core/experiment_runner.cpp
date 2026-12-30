#include "common/i_scheduler.h"
#include "common/i_storage.h"
#include "common/i_sync_engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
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
    int repeat_idx = 0;
    SimConfig cfg;
    SimSummary sum;
};

struct MeanStd {
    double mean = 0.0;
    double std = 0.0;
};

MeanStd calcMeanStd(const std::vector<double> &vals) {
    if (vals.empty()) return {};
    const double sum = std::accumulate(vals.begin(), vals.end(), 0.0);
    const double mean = sum / static_cast<double>(vals.size());
    if (vals.size() < 2) return {mean, 0.0};
    double sq = 0.0;
    for (double v : vals) {
        const double d = v - mean;
        sq += d * d;
    }
    return {mean, std::sqrt(sq / static_cast<double>(vals.size() - 1))};
}

struct AggRow {
    std::string group_tag;
    std::string exp_name;
    SimConfig base_cfg;
    int n_runs = 0;
    MeanStd tps, lat, kiln_idle, kiln_fill, blocks, jain_a, jain_b, little_err, b1_len, b2_len;
    double theoretical_max_tps = 0.0;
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

AggRow runRepeatedCase(const std::string &group_tag,
                       const SimConfig &base_cfg,
                       const std::string &notes,
                       int repeats,
                       IStorage *storage,
                       std::vector<ExpRow> &raw_out) {
    static const uint32_t kSeeds[] = {42u, 101u, 202u, 303u, 404u, 505u, 606u, 707u};
    std::vector<double> v_tps, v_lat, v_idle, v_fill, v_blk, v_ja, v_jb, v_lerr, v_b1, v_b2;

    for (int r = 0; r < repeats; ++r) {
        SimConfig cfg = base_cfg;
        cfg.random_seed = (r < 8) ? kSeeds[r] : (42u + static_cast<uint32_t>(r) * 97u);

        // 只将首轮代表样本写入 GUI 的 experiments.json，避免界面历史表出现上百条重复名
        IStorage *st = (r == 0) ? storage : nullptr;
        SimSummary sum;
        std::string err;
        if (!runOneCase(cfg, notes, st, sum, err)) {
            std::cerr << "  FAILED (" << cfg.experiment_name << " r=" << r << "): " << err << "\n";
            continue;
        }
        raw_out.push_back({group_tag, r + 1, cfg, sum});
        v_tps.push_back(sum.throughput_per_sec);
        v_lat.push_back(sum.avg_item_latency_ms);
        v_idle.push_back(sum.kiln_idle_ratio * 100.0);
        v_fill.push_back(sum.avg_kiln_fill_ratio * 100.0);
        v_blk.push_back(static_cast<double>(sum.total_block_events));
        v_ja.push_back(sum.jain_fairness_a);
        v_jb.push_back(sum.jain_fairness_b);
        v_lerr.push_back(sum.little_rel_error * 100.0);
        v_b1.push_back(sum.b1_time_avg_len);
        v_b2.push_back(sum.b2_time_avg_len);
    }

    AggRow agg;
    agg.group_tag = group_tag;
    agg.exp_name = base_cfg.experiment_name;
    agg.base_cfg = base_cfg;
    agg.n_runs = static_cast<int>(v_tps.size());
    agg.theoretical_max_tps = computeTheoreticalMaxTps(base_cfg);
    agg.tps = calcMeanStd(v_tps);
    agg.lat = calcMeanStd(v_lat);
    agg.kiln_idle = calcMeanStd(v_idle);
    agg.kiln_fill = calcMeanStd(v_fill);
    agg.blocks = calcMeanStd(v_blk);
    agg.jain_a = calcMeanStd(v_ja);
    agg.jain_b = calcMeanStd(v_jb);
    agg.little_err = calcMeanStd(v_lerr);
    agg.b1_len = calcMeanStd(v_b1);
    agg.b2_len = calcMeanStd(v_b2);

    std::cout << std::fixed << std::setprecision(2)
              << "  [" << agg.group_tag << "] " << agg.exp_name << " (n=" << agg.n_runs << ")"
              << " | tps=" << agg.tps.mean << "+/-" << agg.tps.std << " (max " << agg.theoretical_max_tps << ")"
              << " | lat=" << agg.lat.mean << "+/-" << agg.lat.std << "ms"
              << " | idle=" << agg.kiln_idle.mean << "+/-" << agg.kiln_idle.std << "%"
              << " | blk=" << std::setprecision(0) << agg.blocks.mean << "+/-" << agg.blocks.std
              << " | jainA=" << std::setprecision(3) << agg.jain_a.mean << "+/-" << agg.jain_a.std
              << " | little=" << std::setprecision(2) << agg.little_err.mean << "%\n";
    return agg;
}

bool writeRawCsv(const std::string &path, const std::vector<ExpRow> &rows) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs.is_open()) return false;
    ofs << "\xEF\xBB\xBF";
    ofs << "group,repeat,seed,exp_name,sync_mode,knife_policy,kiln_policy,m,n,k,num_a,num_b,num_c,"
           "tA_ms,tB_ms,tC_ms,duration_s,finished_items,tps,theoretical_max_tps,"
           "avg_latency_ms,b1_avg_len,b2_avg_len,knife_util,kiln_idle,kiln_fill,"
           "block_events,jain_a,jain_b,little_obs_L,little_pred_L,little_rel_err\n";
    ofs << std::fixed << std::setprecision(4);
    for (const auto &r : rows) {
        ofs << r.group_tag << "," << r.repeat_idx << "," << r.cfg.random_seed << ","
            << r.cfg.experiment_name << "," << syncModeName(r.cfg.sync_mode) << ","
            << knifePolicyName(r.cfg.knife_policy) << "," << kilnPolicyName(r.cfg.kiln_policy) << ","
            << r.cfg.buffer1_cap << "," << r.cfg.buffer2_cap << "," << r.cfg.kiln_batch_k << ","
            << r.cfg.num_a << "," << r.cfg.num_b << "," << r.cfg.num_c << ","
            << r.cfg.time_a_ms << "," << r.cfg.time_b_ms << "," << r.cfg.time_c_ms << ","
            << r.sum.total_duration_sec << "," << r.sum.finished_items << ","
            << r.sum.throughput_per_sec << "," << r.sum.theoretical_max_tps << ","
            << r.sum.avg_item_latency_ms << "," << r.sum.b1_time_avg_len << ","
            << r.sum.b2_time_avg_len << "," << r.sum.knife_util_ratio << ","
            << r.sum.kiln_idle_ratio << "," << r.sum.avg_kiln_fill_ratio << ","
            << r.sum.total_block_events << "," << r.sum.jain_fairness_a << ","
            << r.sum.jain_fairness_b << "," << r.sum.little_observed_L << ","
            << r.sum.little_predicted_L << "," << r.sum.little_rel_error << "\n";
    }
    return true;
}

bool writeStatsCsv(const std::string &path, const std::vector<AggRow> &rows) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs.is_open()) return false;
    ofs << "\xEF\xBB\xBF";
    ofs << "group,exp_name,sync_mode,knife_policy,kiln_policy,m,n,k,tA_ms,tB_ms,tC_ms,n_runs,"
           "theoretical_max_tps,tps_mean,tps_std,lat_ms_mean,lat_ms_std,"
           "kiln_idle_pct_mean,kiln_idle_pct_std,kiln_fill_pct_mean,kiln_fill_pct_std,"
           "blocks_mean,blocks_std,jain_a_mean,jain_a_std,jain_b_mean,jain_b_std,"
           "b1_len_mean,b2_len_mean,little_err_pct_mean,little_err_pct_std\n";
    ofs << std::fixed << std::setprecision(4);
    for (const auto &a : rows) {
        ofs << a.group_tag << "," << a.exp_name << ","
            << syncModeName(a.base_cfg.sync_mode) << ","
            << knifePolicyName(a.base_cfg.knife_policy) << ","
            << kilnPolicyName(a.base_cfg.kiln_policy) << ","
            << a.base_cfg.buffer1_cap << "," << a.base_cfg.buffer2_cap << "," << a.base_cfg.kiln_batch_k << ","
            << a.base_cfg.time_a_ms << "," << a.base_cfg.time_b_ms << "," << a.base_cfg.time_c_ms << ","
            << a.n_runs << "," << a.theoretical_max_tps << ","
            << a.tps.mean << "," << a.tps.std << ","
            << a.lat.mean << "," << a.lat.std << ","
            << a.kiln_idle.mean << "," << a.kiln_idle.std << ","
            << a.kiln_fill.mean << "," << a.kiln_fill.std << ","
            << a.blocks.mean << "," << a.blocks.std << ","
            << a.jain_a.mean << "," << a.jain_a.std << ","
            << a.jain_b.mean << "," << a.jain_b.std << ","
            << a.b1_len.mean << "," << a.b2_len.mean << ","
            << a.little_err.mean << "," << a.little_err.std << "\n";
    }
    return true;
}

// 实验一：四种同步内核对照（5 随机种子均值±标准差）
void runExp1SyncModes(int duration_sec, int repeats, IStorage *storage) {
    std::cout << "\n=== 实验一：四种同步内核对比（" << repeats << " 组随机种子） ===\n";
    std::vector<ExpRow> raw;
    std::vector<AggRow> stats;
    for (SyncMode m : {SyncMode::WinSemaphore, SyncMode::AndSemaphoreSet, SyncMode::Monitor, SyncMode::LockFreeRing}) {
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
        stats.push_back(runRepeatedCase("exp1_sync", cfg, "实验一：四种同步内核对比", repeats, storage, raw));
    }
    writeRawCsv("./data/exp1_sync_modes_raw.csv", raw);
    writeStatsCsv("./data/exp1_sync_modes_stats.csv", stats);
}

// 实验二：四类工况下默认抢刀 vs 反压防饥饿调度
void runExp2KnifeScheduling(int duration_sec, int repeats, IStorage *storage) {
    std::cout << "\n=== 实验二：四类工况下默认抢刀 vs 反压防饥饿调度（" << repeats << " 组随机种子） ===\n";
    struct Regime {
        std::string tag, cn;
        int m, n, k, na, nb, nc;
        double ta, tb, tc;
    };
    const std::vector<Regime> regimes = {
        {"knife_bound",      "刀受限",       5, 6, 3, 3, 3, 1, 70.0, 70.0, 180.0},
        {"kiln_bound",       "窑受限",       6, 6, 3, 3, 3, 1, 30.0, 30.0, 360.0},
        {"critical",         "临界波动",     5, 6, 3, 3, 3, 1, 45.0, 45.0, 270.0},
        {"asymmetric_flood", "上游过载洪峰", 10, 6, 3, 5, 2, 1, 30.0, 60.0, 270.0}
    };

    std::vector<ExpRow> raw;
    std::vector<AggRow> stats;
    for (const auto &rg : regimes) {
        for (KnifePolicy kp : {KnifePolicy::DefaultOS, KnifePolicy::BackpressureAging}) {
            SimConfig cfg;
            cfg.experiment_name = "实验二_" + rg.cn + "_" +
                                  (kp == KnifePolicy::BackpressureAging ? "反压老化" : "默认抢刀");
            cfg.buffer1_cap = rg.m;
            cfg.buffer2_cap = rg.n;
            cfg.kiln_batch_k = rg.k;
            cfg.num_a = rg.na;
            cfg.num_b = rg.nb;
            cfg.num_c = rg.nc;
            cfg.time_a_ms = rg.ta;
            cfg.time_b_ms = rg.tb;
            cfg.time_c_ms = rg.tc;
            cfg.duration_sec = duration_sec;
            cfg.sync_mode = SyncMode::WinSemaphore;
            cfg.knife_policy = kp;
            cfg.kiln_policy = KilnPolicy::FixedBatch;
            stats.push_back(runRepeatedCase(rg.tag, cfg, "实验二：抢刀调度对比(" + rg.cn + ")", repeats, storage, raw));
        }
    }
    writeRawCsv("./data/exp2_knife_scheduling_raw.csv", raw);
    writeStatsCsv("./data/exp2_knife_scheduling_stats.csv", stats);
}

// 实验三：低/中/高上游速率下三种入窑策略的权衡曲线
void runExp3KilnBatching(int duration_sec, int repeats, IStorage *storage) {
    std::cout << "\n=== 实验三：三种入窑策略对比（" << repeats << " 组随机种子） ===\n";
    struct SpeedCase { std::string tag, cn; double ta, tb, tc; };
    const std::vector<SpeedCase> cases = {
        {"slow_upstream",   "慢上游", 120.0, 120.0, 240.0},
        {"medium_upstream", "中上游",  60.0,  60.0, 240.0},
        {"fast_upstream",   "快上游",  30.0,  30.0, 240.0}
    };

    std::vector<ExpRow> raw;
    std::vector<AggRow> stats;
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
            stats.push_back(runRepeatedCase(sc.tag, cfg, "实验三：入窑策略对比(" + sc.cn + ")", repeats, storage, raw));
        }
    }
    writeRawCsv("./data/exp3_kiln_batching_raw.csv", raw);
    writeStatsCsv("./data/exp3_kiln_batching_stats.csv", stats);
}

// 实验四：缓冲区容量 (m, n, k) 扫参与 Little 定律验证
void runExp4ParamSweepAndLittle(int duration_sec, int repeats, IStorage *storage) {
    std::cout << "\n=== 实验四：缓冲区容量扫参与 Little 定律验证（" << repeats << " 组随机种子） ===\n";
    struct SweepPoint { int m, n, k; };
    const std::vector<SweepPoint> points = {
        {1, 3, 3}, {2, 3, 3}, {4, 4, 3}, {4, 6, 3}, {6, 6, 3}, {8, 8, 3}, {6, 9, 4}, {10, 10, 5}
    };

    std::vector<ExpRow> raw;
    std::vector<AggRow> stats;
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
        cfg.duration_sec = std::max(duration_sec, 10); // Little 定律至少跑 10s 保证稳态
        cfg.sync_mode = SyncMode::WinSemaphore;
        cfg.knife_policy = KnifePolicy::BackpressureAging;
        cfg.kiln_policy = KilnPolicy::FixedBatch;
        stats.push_back(runRepeatedCase("sweep", cfg, "实验四：容量扫参与Little定律验证", repeats, storage, raw));
    }
    writeRawCsv("./data/exp4_param_sweep_little_raw.csv", raw);
    writeStatsCsv("./data/exp4_param_sweep_little_stats.csv", stats);
}

// 实验五：Windows 默认 15.6ms 时钟中断粒度对不同操作耗时吞吐偏差的影响
void runExp5TimerGranularity(int duration_sec, int repeats, IStorage *storage) {
    std::cout << "\n=== 实验五：Windows 时钟中断粒度对不同操作耗时的吞吐偏差（" << repeats << " 组随机种子） ===\n";
    const double speeds[] = {10.0, 25.0, 50.0, 80.0, 120.0};
    std::vector<ExpRow> raw;
    std::vector<AggRow> stats;
    for (double t : speeds) {
        SimConfig cfg;
        std::ostringstream oss;
        oss << "实验五_耗时" << static_cast<int>(t) << "ms";
        cfg.experiment_name = oss.str();
        cfg.buffer1_cap = 6;
        cfg.buffer2_cap = 6;
        cfg.kiln_batch_k = 3;
        cfg.num_a = 2;
        cfg.num_b = 2;
        cfg.num_c = 1;
        cfg.time_a_ms = t;
        cfg.time_b_ms = t;
        cfg.time_c_ms = t * 4.0; // 窑足够快，确保系统纯受泥塑刀理论上限 1000/(2t) 制约
        cfg.random_interval = false; // 关闭随机波动，纯粹测 Windows 定时器真实偏差
        cfg.duration_sec = duration_sec;
        cfg.sync_mode = SyncMode::WinSemaphore;
        cfg.knife_policy = KnifePolicy::DefaultOS;
        cfg.kiln_policy = KilnPolicy::FixedBatch;
        stats.push_back(runRepeatedCase("timer_granularity", cfg, "实验五：Windows时钟精度偏差实测", repeats, storage, raw));
    }
    writeRawCsv("./data/exp5_timer_granularity_raw.csv", raw);
    writeStatsCsv("./data/exp5_timer_granularity_stats.csv", stats);
}

} // namespace

int main(int argc, char *argv[]) {
    std::string which = "all";
    std::string json_path = "./data/experiments.json";
    int duration_sec = 8;
    int repeats = 5;
    bool reset_json = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.rfind("--exp=", 0) == 0) {
            which = arg.substr(6);
        } else if (arg.rfind("--duration=", 0) == 0) {
            duration_sec = std::max(1, std::stoi(arg.substr(11)));
        } else if (arg.rfind("--repeats=", 0) == 0) {
            repeats = std::clamp(std::stoi(arg.substr(10)), 1, 8);
        } else if (arg.rfind("--json=", 0) == 0) {
            json_path = arg.substr(7);
        } else if (arg == "--reset-json") {
            reset_json = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: pottery_exp [--exp=all|1|2|3|4|5] [--duration=8] [--repeats=5] [--json=./data/experiments.json] [--reset-json]\n";
            return 0;
        }
    }

    if (reset_json && std::filesystem::exists(json_path)) {
        std::filesystem::remove(json_path);
    }
    auto storage = createStorage(json_path);

    std::cout << "pottery_exp running: exp=" << which << ", duration=" << duration_sec
              << "s/run, repeats=" << repeats << ", json=" << json_path << "\n";
    if (which == "all" || which == "1") runExp1SyncModes(duration_sec, repeats, storage.get());
    if (which == "all" || which == "2") runExp2KnifeScheduling(duration_sec, repeats, storage.get());
    if (which == "all" || which == "3") runExp3KilnBatching(duration_sec, repeats, storage.get());
    if (which == "all" || which == "4") runExp4ParamSweepAndLittle(duration_sec, repeats, storage.get());
    if (which == "all" || which == "5") runExp5TimerGranularity(duration_sec, std::min(repeats, 3), storage.get());

    std::cout << "\n全部实验运行完毕，逐次原始表(*_raw.csv)、均值标准差汇总表(*_stats.csv)与 JSON 均已保存至 ./data/ 目录。\n";
    return 0;
}
