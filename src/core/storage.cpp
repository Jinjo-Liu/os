#ifndef NOMINMAX
#define NOMINMAX
#endif
// 汇总统计 + 本地 JSON 存取（成员 4 王梓航）
#include <memory>   // i_storage.h 用了 std::unique_ptr 但头文件里没带 <memory>
#include "common/i_storage.h"
#include "common/i_scheduler.h"
#include "common/event_recorder.h"

#include "json.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace pottery {
namespace {
using nlohmann::json;

double jainIndex(const std::vector<uint64_t> &xs) {
    if (xs.empty()) return 1.0;
    double sum = 0.0, sq = 0.0;
    for (auto x : xs) { sum += static_cast<double>(x); sq += static_cast<double>(x) * x; }
    if (sq <= 0.0) return 1.0;
    double n = static_cast<double>(xs.size());
    return (sum * sum) / (n * sq);
}

std::string ensureDir(const std::string &file_path) {
    std::error_code ec;
    std::filesystem::path p(file_path);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    return file_path;
}
} // namespace

// ---------------------------------------------------------------- 汇总计算
SimSummary computeSummary(const SimConfig &cfg,
                          const RuntimeSnapshot &final_snap,
                          const EventRecorder &recorder) {
    SimSummary s;
    s.total_duration_sec = final_snap.elapsed_sec;
    const double total_us = std::max(1.0, s.total_duration_sec * 1e6);

    s.b1_put_count = final_snap.b1_total_put;
    s.b1_take_count = final_snap.b1_total_take;
    s.b2_put_count = final_snap.b2_total_put;
    s.b2_take_count = final_snap.b2_total_take;
    s.finished_items = final_snap.total_finished_items;

    auto events = recorder.copyEvents();
    std::stable_sort(events.begin(), events.end(),
                     [](const EventRecord &a, const EventRecord &b) { return a.ts_us < b.ts_us; });

    // 时间加权平均队长（阶梯积分，64 位微秒防溢出）
    double integral1 = 0.0, integral2 = 0.0;
    int last1 = 0, last2 = 0;
    int64_t lastT = 0;
    uint64_t blockEvents = 0;
    double fillSum = 0.0;
    int fillCnt = 0;
    for (const auto &e : events) {
        int64_t t = e.ts_us;
        if (t > lastT) {
            integral1 += static_cast<double>(last1) * static_cast<double>(t - lastT);
            integral2 += static_cast<double>(last2) * static_cast<double>(t - lastT);
            lastT = t;
        }
        last1 = e.b1_count;
        last2 = e.b2_count;
        if (e.type == EventType::WaitBufferStart || e.type == EventType::WaitKnifeStart ||
            e.type == EventType::WaitKilnStart)
            blockEvents++;
        if (e.type == EventType::KilnFireStart && e.extra_val > 0) {
            fillSum += static_cast<double>(e.extra_val) / std::max(1, cfg.kiln_batch_k);
            fillCnt++;
        }
    }
    if (total_us > static_cast<double>(lastT)) {
        integral1 += static_cast<double>(last1) * (total_us - static_cast<double>(lastT));
        integral2 += static_cast<double>(last2) * (total_us - static_cast<double>(lastT));
    }
    s.b1_time_avg_len = integral1 / total_us;
    s.b2_time_avg_len = integral2 / total_us;
    // 基本要求 7：平均每分钟 Buffer 中的物品个数（此处取时间加权平均占用 L）
    s.b1_avg_items_per_min = s.b1_time_avg_len;
    s.b2_avg_items_per_min = s.b2_time_avg_len;
    s.kiln_batches = static_cast<uint64_t>(fillCnt);
    s.total_block_events = blockEvents;
    s.avg_kiln_fill_ratio = fillCnt > 0 ? fillSum / fillCnt : 0.0;

    // 吞吐与理论上限
    s.throughput_per_sec = s.total_duration_sec > 1e-9
                               ? static_cast<double>(s.finished_items) / s.total_duration_sec
                               : 0.0;
    s.theoretical_max_tps = computeTheoreticalMaxTps(cfg);

    // 延迟与缓冲停留时间
    auto items = recorder.copyCompletedItems();
    if (!items.empty()) {
        double lat = 0.0, w1 = 0.0, w2 = 0.0;
        int n1 = 0, n2 = 0;
        for (const auto &it : items) {
            if (it.finished_us > 0 && it.created_us > 0)
                lat += (it.finished_us - it.created_us) / 1000.0;
            if (it.leave_b1_us > 0 && it.enter_b1_us > 0) { w1 += (it.leave_b1_us - it.enter_b1_us) / 1000.0; n1++; }
            if (it.leave_b2_us > 0 && it.enter_b2_us > 0) { w2 += (it.leave_b2_us - it.enter_b2_us) / 1000.0; n2++; }
        }
        s.avg_item_latency_ms = lat / static_cast<double>(items.size());
        s.avg_b1_wait_ms = n1 ? w1 / n1 : 0.0;
        s.avg_b2_wait_ms = n2 ? w2 / n2 : 0.0;
    }
    s.knife_util_ratio = std::clamp(static_cast<double>(recorder.totalKnifeBusyUs()) / total_us, 0.0, 1.0);
    s.kiln_idle_ratio = std::clamp(1.0 - static_cast<double>(recorder.totalKilnBusyUs()) / total_us, 0.0, 1.0);

    // 公平性与按工人完成数
    for (const auto &w : final_snap.workers) {
        if (w.role == WorkerRole::A_Shape) s.per_worker_a_done.push_back(w.completed_count);
        else if (w.role == WorkerRole::B_Refine) s.per_worker_b_done.push_back(w.completed_count);
        else s.per_worker_c_done.push_back(w.completed_count);
    }
    s.jain_fairness_a = jainIndex(s.per_worker_a_done);
    s.jain_fairness_b = jainIndex(s.per_worker_b_done);

    // Little 定律
    s.little_observed_L = s.b1_time_avg_len + s.b2_time_avg_len;
    s.little_predicted_L = s.throughput_per_sec * (s.avg_b1_wait_ms + s.avg_b2_wait_ms) / 1000.0;
    double denom = std::max(s.little_observed_L, 1e-9);
    s.little_rel_error = std::fabs(s.little_observed_L - s.little_predicted_L) / denom;
    return s;
}

// ---------------------------------------------------------------- JSON 转换
namespace {

json cfgToJson(const SimConfig &c) {
    return json{
        {"experiment_name", c.experiment_name},
        {"buffer1_cap", c.buffer1_cap},
        {"buffer2_cap", c.buffer2_cap},
        {"kiln_batch_k", c.kiln_batch_k},
        {"num_a", c.num_a},
        {"num_b", c.num_b},
        {"num_c", c.num_c},
        {"time_a_ms", c.time_a_ms},
        {"time_b_ms", c.time_b_ms},
        {"time_c_ms", c.time_c_ms},
        {"random_interval", c.random_interval},
        {"random_seed", c.random_seed},
        {"duration_sec", c.duration_sec},
        {"sync_mode", static_cast<int>(c.sync_mode)},
        {"knife_policy", static_cast<int>(c.knife_policy)},
        {"kiln_policy", static_cast<int>(c.kiln_policy)},
        {"kiln_timeout_ms", c.kiln_timeout_ms},
        {"aging_threshold_ms", c.aging_threshold_ms},
        {"b2_low_ratio", c.b2_low_ratio},
        {"b2_high_ratio", c.b2_high_ratio},
        {"enable_trace", c.enable_trace},
        {"max_trace_events", c.max_trace_events},
    };
}

SimConfig jsonToCfg(const json &j) {
    SimConfig c;
    c.experiment_name = j.value("experiment_name", c.experiment_name);
    c.buffer1_cap = j.value("buffer1_cap", c.buffer1_cap);
    c.buffer2_cap = j.value("buffer2_cap", c.buffer2_cap);
    c.kiln_batch_k = j.value("kiln_batch_k", c.kiln_batch_k);
    c.num_a = j.value("num_a", c.num_a);
    c.num_b = j.value("num_b", c.num_b);
    c.num_c = j.value("num_c", c.num_c);
    c.time_a_ms = j.value("time_a_ms", c.time_a_ms);
    c.time_b_ms = j.value("time_b_ms", c.time_b_ms);
    c.time_c_ms = j.value("time_c_ms", c.time_c_ms);
    c.random_interval = j.value("random_interval", c.random_interval);
    c.random_seed = j.value("random_seed", c.random_seed);
    c.duration_sec = j.value("duration_sec", c.duration_sec);
    c.sync_mode = static_cast<SyncMode>(j.value("sync_mode", 0));
    c.knife_policy = static_cast<KnifePolicy>(j.value("knife_policy", 0));
    c.kiln_policy = static_cast<KilnPolicy>(j.value("kiln_policy", 0));
    c.kiln_timeout_ms = j.value("kiln_timeout_ms", c.kiln_timeout_ms);
    c.aging_threshold_ms = j.value("aging_threshold_ms", c.aging_threshold_ms);
    c.b2_low_ratio = j.value("b2_low_ratio", c.b2_low_ratio);
    c.b2_high_ratio = j.value("b2_high_ratio", c.b2_high_ratio);
    c.enable_trace = j.value("enable_trace", c.enable_trace);
    c.max_trace_events = j.value("max_trace_events", c.max_trace_events);
    return c;
}

json summaryToJson(const SimSummary &s) {
    return json{
        {"total_duration_sec", s.total_duration_sec},
        {"b1_put_count", s.b1_put_count}, {"b1_take_count", s.b1_take_count},
        {"b2_put_count", s.b2_put_count}, {"b2_take_count", s.b2_take_count},
        {"b1_avg_items_per_min", s.b1_avg_items_per_min},
        {"b2_avg_items_per_min", s.b2_avg_items_per_min},
        {"kiln_batches", s.kiln_batches},
        {"finished_items", s.finished_items},
        {"throughput_per_sec", s.throughput_per_sec},
        {"theoretical_max_tps", s.theoretical_max_tps},
        {"avg_item_latency_ms", s.avg_item_latency_ms},
        {"avg_b1_wait_ms", s.avg_b1_wait_ms},
        {"avg_b2_wait_ms", s.avg_b2_wait_ms},
        {"b1_time_avg_len", s.b1_time_avg_len},
        {"b2_time_avg_len", s.b2_time_avg_len},
        {"knife_util_ratio", s.knife_util_ratio},
        {"kiln_idle_ratio", s.kiln_idle_ratio},
        {"avg_kiln_fill_ratio", s.avg_kiln_fill_ratio},
        {"total_block_events", s.total_block_events},
        {"jain_fairness_a", s.jain_fairness_a},
        {"jain_fairness_b", s.jain_fairness_b},
        {"little_observed_L", s.little_observed_L},
        {"little_predicted_L", s.little_predicted_L},
        {"little_rel_error", s.little_rel_error},
        {"per_worker_a_done", s.per_worker_a_done},
        {"per_worker_b_done", s.per_worker_b_done},
        {"per_worker_c_done", s.per_worker_c_done},
    };
}

SimSummary jsonToSummary(const json &j) {
    SimSummary s;
    s.total_duration_sec = j.value("total_duration_sec", 0.0);
    s.b1_put_count = j.value("b1_put_count", uint64_t(0));
    s.b1_take_count = j.value("b1_take_count", uint64_t(0));
    s.b2_put_count = j.value("b2_put_count", uint64_t(0));
    s.b2_take_count = j.value("b2_take_count", uint64_t(0));
    s.b1_avg_items_per_min = j.value("b1_avg_items_per_min", 0.0);
    s.b2_avg_items_per_min = j.value("b2_avg_items_per_min", 0.0);
    s.kiln_batches = j.value("kiln_batches", uint64_t(0));
    s.finished_items = j.value("finished_items", uint64_t(0));
    s.throughput_per_sec = j.value("throughput_per_sec", 0.0);
    s.theoretical_max_tps = j.value("theoretical_max_tps", 0.0);
    s.avg_item_latency_ms = j.value("avg_item_latency_ms", 0.0);
    s.avg_b1_wait_ms = j.value("avg_b1_wait_ms", 0.0);
    s.avg_b2_wait_ms = j.value("avg_b2_wait_ms", 0.0);
    s.b1_time_avg_len = j.value("b1_time_avg_len", 0.0);
    s.b2_time_avg_len = j.value("b2_time_avg_len", 0.0);
    s.knife_util_ratio = j.value("knife_util_ratio", 0.0);
    s.kiln_idle_ratio = j.value("kiln_idle_ratio", 0.0);
    s.avg_kiln_fill_ratio = j.value("avg_kiln_fill_ratio", 0.0);
    s.total_block_events = j.value("total_block_events", uint64_t(0));
    s.jain_fairness_a = j.value("jain_fairness_a", 1.0);
    s.jain_fairness_b = j.value("jain_fairness_b", 1.0);
    s.little_observed_L = j.value("little_observed_L", 0.0);
    s.little_predicted_L = j.value("little_predicted_L", 0.0);
    s.little_rel_error = j.value("little_rel_error", 0.0);
    if (j.contains("per_worker_a_done")) s.per_worker_a_done = j["per_worker_a_done"].get<std::vector<uint64_t>>();
    if (j.contains("per_worker_b_done")) s.per_worker_b_done = j["per_worker_b_done"].get<std::vector<uint64_t>>();
    if (j.contains("per_worker_c_done")) s.per_worker_c_done = j["per_worker_c_done"].get<std::vector<uint64_t>>();
    return s;
}

json recordToJson(const ExperimentRecord &r) {
    return json{
        {"record_id", r.record_id},
        {"created_at", r.created_at},
        {"notes", r.notes},
        {"config", cfgToJson(r.config)},
        {"summary", summaryToJson(r.summary)},
    };
}

ExperimentRecord jsonToRecord(const json &j) {
    ExperimentRecord r;
    r.record_id = j.value("record_id", "");
    r.created_at = j.value("created_at", "");
    r.notes = j.value("notes", "");
    if (j.contains("config")) r.config = jsonToCfg(j["config"]);
    if (j.contains("summary")) r.summary = jsonToSummary(j["summary"]);
    return r;
}

std::string nowStamp() {
    using namespace std::chrono;
    auto t = system_clock::now();
    std::time_t tt = system_clock::to_time_t(t);
    std::tm tm{};
    localtime_s(&tm, &tt);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::string nowIso() {
    using namespace std::chrono;
    auto t = system_clock::now();
    std::time_t tt = system_clock::to_time_t(t);
    std::tm tm{};
    localtime_s(&tm, &tt);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

} // namespace

// ---------------------------------------------------------------- IStorage
class JsonStorage : public IStorage {
public:
    JsonStorage() = default;
    explicit JsonStorage(std::string path) : path_(std::move(path)) {}

    void setStorageFile(const std::string &file_path) override {
        std::lock_guard<std::mutex> lk(mu_);
        path_ = file_path;
    }

    bool saveRecord(ExperimentRecord &record, std::string &err_msg) override {
        std::lock_guard<std::mutex> lk(mu_);
        try {
            if (record.record_id.empty()) {
                static std::atomic<uint32_t> seq{0};
                char buf[80];
                std::snprintf(buf, sizeof(buf), "%s_%03u", nowStamp().c_str(),
                              seq.fetch_add(1) % 1000);
                record.record_id = buf;
            }
            if (record.created_at.empty()) record.created_at = nowIso();
            auto records = loadUnlocked(err_msg);
            records.push_back(record);
            json arr = json::array();
            for (const auto &r : records) arr.push_back(recordToJson(r));
            writeAtomic(arr.dump(2), err_msg);
            return true;
        } catch (const std::exception &e) {
            err_msg = std::string("保存失败: ") + e.what();
            return false;
        }
    }

    std::vector<ExperimentRecord> loadAllRecords(std::string &err_msg) const override {
        std::lock_guard<std::mutex> lk(mu_);
        auto v = loadUnlocked(err_msg);
        std::sort(v.begin(), v.end(), [](const ExperimentRecord &a, const ExperimentRecord &b) {
            return a.created_at > b.created_at;
        });
        return v;
    }

    std::vector<ExperimentRecord> queryRecords(const std::string &keyword,
                                               int filter_sync_mode) const override {
        std::lock_guard<std::mutex> lk(mu_);
        std::string err;
        auto all = loadUnlocked(err);
        std::vector<ExperimentRecord> out;
        for (auto &r : all) {
            if (filter_sync_mode >= 0 && static_cast<int>(r.config.sync_mode) != filter_sync_mode)
                continue;
            if (!keyword.empty() &&
                r.config.experiment_name.find(keyword) == std::string::npos &&
                r.notes.find(keyword) == std::string::npos)
                continue;
            out.push_back(r);
        }
        return out;
    }

    bool deleteRecord(const std::string &record_id, std::string &err_msg) override {
        std::lock_guard<std::mutex> lk(mu_);
        auto all = loadUnlocked(err_msg);
        size_t before = all.size();
        all.erase(std::remove_if(all.begin(), all.end(),
                                 [&](const ExperimentRecord &r) { return r.record_id == record_id; }),
                  all.end());
        if (all.size() == before) { err_msg = "未找到记录: " + record_id; return false; }
        json arr = json::array();
        for (const auto &r : all) arr.push_back(recordToJson(r));
        return writeAtomic(arr.dump(2), err_msg);
    }

    bool exportCsv(const std::vector<ExperimentRecord> &records,
                   const std::string &csv_path, std::string &err_msg) const override {
        try {
            ensureDir(csv_path);
            std::ofstream f(csv_path, std::ios::binary | std::ios::trunc);
            if (!f) { err_msg = "无法写入 CSV: " + csv_path; return false; }
            f << "record_id,created_at,experiment_name,sync_mode,knife_policy,kiln_policy,"
                 "finished_items,throughput_per_sec,avg_item_latency_ms,knife_util_ratio,"
                 "kiln_idle_ratio,total_block_events,jain_fairness_a,little_rel_error\n";
            for (const auto &r : records) {
                f << r.record_id << "," << r.created_at << ","
                  << "\"" << r.config.experiment_name << "\","
                  << static_cast<int>(r.config.sync_mode) << ","
                  << static_cast<int>(r.config.knife_policy) << ","
                  << static_cast<int>(r.config.kiln_policy) << ","
                  << r.summary.finished_items << ","
                  << r.summary.throughput_per_sec << ","
                  << r.summary.avg_item_latency_ms << ","
                  << r.summary.knife_util_ratio << ","
                  << r.summary.kiln_idle_ratio << ","
                  << r.summary.total_block_events << ","
                  << r.summary.jain_fairness_a << ","
                  << r.summary.little_rel_error << "\n";
            }
            return true;
        } catch (const std::exception &e) {
            err_msg = std::string("导出 CSV 失败: ") + e.what();
            return false;
        }
    }

private:
    std::vector<ExperimentRecord> loadUnlocked(std::string &err_msg) const {
        std::vector<ExperimentRecord> out;
        try {
            if (path_.empty()) return out;
            std::ifstream f(path_, std::ios::binary);
            if (!f) return out;                 // 文件不存在视为空，不报错
            std::stringstream ss;
            ss << f.rdbuf();
            if (ss.str().empty()) return out;
            json arr = json::parse(ss.str());
            if (!arr.is_array()) return out;
            for (const auto &j : arr) out.push_back(jsonToRecord(j));
        } catch (const std::exception &e) {
            err_msg = std::string("读取/解析失败: ") + e.what();
        }
        return out;
    }

    bool writeAtomic(const std::string &text, std::string &err_msg) const {
        try {
            ensureDir(path_);
            std::string tmp = path_ + ".tmp";
            {
                std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                if (!f) { err_msg = "无法写入临时文件: " + tmp; return false; }
                f.write(text.data(), static_cast<std::streamsize>(text.size()));
            }
            std::error_code ec;
            std::filesystem::rename(tmp, path_, ec);
            if (ec) {
                std::filesystem::remove(path_, ec);
                std::filesystem::rename(tmp, path_, ec);
                if (ec) { err_msg = "替换存储文件失败: " + ec.message(); return false; }
            }
            return true;
        } catch (const std::exception &e) {
            err_msg = std::string("写入失败: ") + e.what();
            return false;
        }
    }

    mutable std::mutex mu_;
    std::string path_ = "./data/experiments.json";
};

std::unique_ptr<IStorage> createStorage(const std::string &file_path) {
    return std::make_unique<JsonStorage>(file_path);
}

} // namespace pottery
