// 仅用于离线界面演示。此文件提供全部链接符号，不与 pottery_core 混编。
#include "common/i_storage.h"
#include "common/i_sync_engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <random>
#include <sstream>

namespace pottery {
namespace {
using Clock = std::chrono::steady_clock;
using Us = std::chrono::microseconds;
using State = WorkerState;
using Role = WorkerRole;
using Event = EventType;

// 一次轮询可能跨越多个事件。写记录时使用事件的逻辑时刻，避免全部落在帧边界。
thread_local int64_t eventTime = -1;
struct EventTimeScope {
    explicit EventTimeScope(int64_t us) { eventTime = us; }
    ~EventTimeScope() { eventTime = -1; }
};
} // namespace

struct EventRecorder::Impl {
    mutable std::mutex mutex;
    Clock::time_point start = Clock::now();
    uint32_t limit = 0;
    std::vector<EventRecord> events;
    std::vector<PotteryItem> items;
    int64_t knife = 0, kiln = 0;
};

EventRecorder::EventRecorder() : impl_(new Impl) {}
EventRecorder::~EventRecorder() { delete impl_; }
void EventRecorder::reset(bool enabled, uint32_t limit) {
    std::lock_guard lock(impl_->mutex);
    impl_->start = Clock::now();
    impl_->limit = enabled ? limit : 0;
    impl_->events.clear();
    impl_->items.clear();
    impl_->knife = impl_->kiln = 0;
}
int64_t EventRecorder::nowUs() const {
    std::lock_guard lock(impl_->mutex);
    return std::chrono::duration_cast<Us>(Clock::now() - impl_->start).count();
}
void EventRecorder::record(uint32_t uid, Role role, Event type, uint64_t item,
                           int b1, int b2, int blocked, int extra) {
    const auto time = eventTime >= 0 ? eventTime : nowUs();
    std::lock_guard lock(impl_->mutex);
    if (impl_->events.size() < impl_->limit)
        impl_->events.push_back({time, uid, role, type, item, b1, b2, blocked, extra});
}
void EventRecorder::recordCompletedItem(const PotteryItem &item) {
    std::lock_guard lock(impl_->mutex);
    impl_->items.push_back(item);
}
void EventRecorder::addKnifeBusyUs(int64_t us) {
    std::lock_guard lock(impl_->mutex);
    impl_->knife += us;
}
void EventRecorder::addKilnBusyUs(int64_t us) {
    std::lock_guard lock(impl_->mutex);
    impl_->kiln += us;
}
std::vector<EventRecord> EventRecorder::copyEvents() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->events;
}
std::vector<PotteryItem> EventRecorder::copyCompletedItems() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->items;
}
int64_t EventRecorder::totalKnifeBusyUs() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->knife;
}
int64_t EventRecorder::totalKilnBusyUs() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->kiln;
}

namespace {
// 离散事件演示：单刀和单窑可并行，每次只推进到下一个完成时刻或超时点。
// 不创建后台线程，也不模拟四种同步原语的性能差异。
class Simulation {
    SimConfig cfg;
    EventRecorder &rec;
    std::deque<PotteryItem> b1, b2, batch;
    PotteryItem current;
    std::vector<std::mt19937> generators;
    int knife = -1, kiln = -1;
    int nextA = 0, nextB = 0, nextC = 0;
    int64_t now = 0, knifeEnd = 0, kilnEnd = 0, lastA = 0, lastB = 0;

    int64_t duration(int index, double ms) {
        if (cfg.random_interval)
            ms *= std::uniform_real_distribution<double>(0.5, 1.5)(generators[index]);
        return std::max<int64_t>(1, std::llround(ms * 1000));
    }
    void log(int index, Event type, uint64_t id = 0, int extra = 0) {
        const auto &w = snap.workers[index];
        EventTimeScope stamp(now);
        rec.record(w.worker_uid, w.role, type, id, int(b1.size()), int(b2.size()),
                   snap.blocked_total, extra);
    }
    void transition(int index, State next) {
        auto &w = snap.workers[index];
        if (w.state == next) return;
        auto wait = [&](State state, bool entering) {
            Event e;
            switch (state) {
            case State::WaitingBuffer: e = entering ? Event::WaitBufferStart : Event::WaitBufferEnd; break;
            case State::WaitingKnife: e = entering ? Event::WaitKnifeStart : Event::WaitKnifeEnd; break;
            case State::WaitingKiln: e = entering ? Event::WaitKilnStart : Event::WaitKilnEnd; break;
            default: return;
            }
            int &count = w.role == Role::A_Shape ? snap.blocked_a
                       : w.role == Role::B_Refine ? snap.blocked_b : snap.blocked_c;
            count += entering ? 1 : -1;
            snap.blocked_total += entering ? 1 : -1;
            log(index, e);
        };
        wait(w.state, false);
        w.state = next;
        wait(next, true);
    }
    void finishKnife() {
        auto &w = snap.workers[knife];
        if (w.role == Role::A_Shape) {
            current.enter_b1_us = now;
            b1.push_back(current);
            ++snap.b1_total_put;
            log(knife, Event::Buffer1Put, current.id);
            log(knife, Event::KnifeRelease, current.id);
        } else {
            log(knife, Event::KnifeRelease, current.id);
            current.enter_b2_us = now;
            b2.push_back(current);
            ++snap.b2_total_put;
            log(knife, Event::Buffer2Put, current.id);
        }
        ++w.completed_count;
        w.current_item_id = 0;
        transition(knife, State::Idle);
        knife = snap.knife_holder_uid = -1;
    }
    void finishKiln() {
        auto &w = snap.workers[kiln];
        for (auto &item : batch) {
            item.finished_us = now;
            rec.recordCompletedItem(item);
        }
        log(kiln, Event::KilnFireEnd, batch.front().id, int(batch.size()));
        w.completed_count += batch.size();
        snap.total_finished_items += batch.size();
        batch.clear();
        snap.kiln_current_batch = 0;
        w.current_item_id = 0;
        transition(kiln, State::Idle);
        kiln = snap.kiln_holder_uid = -1;
    }
    int64_t timeoutAt() const {
        return b2.front().enter_b2_us + std::llround(cfg.kiln_timeout_ms * 1000);
    }
    void tryKiln() {
        if (kiln >= 0 || b2.empty()) return;
        int target = cfg.kiln_batch_k;
        if (cfg.kiln_policy == KilnPolicy::DynamicBatch)
            target = std::clamp(int(std::ceil(cfg.time_c_ms / (cfg.time_a_ms + cfg.time_b_ms))), 1, target);
        if (int(b2.size()) < target &&
            !(cfg.kiln_policy == KilnPolicy::TimeoutBatch && now >= timeoutAt())) return;
        kiln = cfg.num_a + cfg.num_b + nextC;
        nextC = (nextC + 1) % cfg.num_c;
        transition(kiln, State::WorkingKiln);
        snap.kiln_holder_uid = int(snap.workers[kiln].worker_uid);
        while (!b2.empty() && int(batch.size()) < target) {
            batch.push_back(b2.front());
            b2.pop_front();
            batch.back().leave_b2_us = now;
            ++snap.b2_total_take;
            log(kiln, Event::Buffer2Take, batch.back().id);
        }
        snap.workers[kiln].current_item_id = batch.front().id;
        snap.kiln_current_batch = int(batch.size());
        log(kiln, Event::KilnFireStart, batch.front().id, snap.kiln_current_batch);
        kilnEnd = now + duration(kiln, cfg.time_c_ms);
    }
    void dispatch() {
        tryKiln();
        const bool canA = int(b1.size()) < cfg.buffer1_cap;
        const bool canB = !b1.empty() && int(b2.size()) < cfg.buffer2_cap;
        if (knife < 0 && (canA || canB)) {
            bool preferB = b1.size() >= 2;
            if (cfg.knife_policy == KnifePolicy::BackpressureAging) {
                const double level = double(b2.size()) / cfg.buffer2_cap;
                if (now - std::min(lastA, lastB) >= cfg.aging_threshold_ms * 1000)
                    preferB = lastB < lastA;
                else if (level < cfg.b2_low_ratio || level > cfg.b2_high_ratio)
                    preferB = true;
            }
            const bool refine = canB && (!canA || preferB);
            if (refine) {
                knife = cfg.num_a + nextB;
                nextB = (nextB + 1) % cfg.num_b;
                lastB = now;
                current = b1.front();
            } else {
                knife = nextA;
                nextA = (nextA + 1) % cfg.num_a;
                lastA = now;
                current = {snap.b1_total_put + 1, now};
            }
            transition(knife, State::WorkingKnife);
            snap.knife_holder_uid = int(snap.workers[knife].worker_uid);
            snap.workers[knife].current_item_id = current.id;
            log(knife, Event::KnifeAcquire, current.id);
            if (refine) {
                b1.pop_front();
                current.leave_b1_us = now;
                ++snap.b1_total_take;
                log(knife, Event::Buffer1Take, current.id);
            }
            knifeEnd = now + duration(knife, refine ? cfg.time_b_ms : cfg.time_a_ms);
        }
        snap.b1_count = int(b1.size());
        snap.b2_count = int(b2.size());
        snap.b1_free = snap.b1_cap - snap.b1_count;
        snap.b2_free = snap.b2_cap - snap.b2_count;
        for (int i = 0; i < int(snap.workers.size()); ++i) {
            if (i == knife || i == kiln) continue;
            State wait = State::WaitingBuffer;
            switch (snap.workers[i].role) {
            case Role::A_Shape:
                if (snap.b1_free > 0) wait = State::WaitingKnife;
                break;
            case Role::B_Refine:
                if (snap.b1_count && snap.b2_free) wait = State::WaitingKnife;
                break;
            case Role::C_Kiln:
                if (kiln >= 0 || i != cfg.num_a + cfg.num_b + nextC) wait = State::WaitingKiln;
                break;
            }
            transition(i, wait);
        }
    }
public:
    RuntimeSnapshot snap;
    Simulation(const SimConfig &config, EventRecorder &recorder) : cfg(config), rec(recorder) {
        rec.reset(cfg.enable_trace, cfg.max_trace_events);
        snap.b1_cap = cfg.buffer1_cap;
        snap.b2_cap = cfg.buffer2_cap;
        snap.is_running = true;
        auto add = [&](Role role, int count) {
            for (int i = 0; i < count; ++i) {
                uint32_t uid = 100 * int(role) + i;
                snap.workers.push_back({uid, role});
                generators.emplace_back(cfg.random_seed + uid * 1009);
            }
        };
        add(Role::A_Shape, cfg.num_a);
        add(Role::B_Refine, cfg.num_b);
        add(Role::C_Kiln, cfg.num_c);
        dispatch();
    }
    void advance(int64_t limit) {
        while (now < limit) {
            int64_t next = limit;
            if (knife >= 0) next = std::min(next, knifeEnd);
            if (kiln >= 0) next = std::min(next, kilnEnd);
            else if (!b2.empty() && cfg.kiln_policy == KilnPolicy::TimeoutBatch)
                next = std::min(next, timeoutAt());
            if (knife >= 0) rec.addKnifeBusyUs(next - now);
            if (kiln >= 0) rec.addKilnBusyUs(next - now);
            now = next;
            if (knife >= 0 && now == knifeEnd) finishKnife();
            if (kiln >= 0 && now == kilnEnd) finishKiln();
            dispatch();
        }
        snap.elapsed_sec = now / 1e6;
    }
    void stop() {
        for (int i = 0; i < int(snap.workers.size()); ++i) {
            transition(i, State::Stopped);
            snap.workers[i].current_item_id = 0;
        }
        snap.knife_holder_uid = snap.kiln_holder_uid = -1;
        snap.kiln_current_batch = 0;
        snap.is_running = snap.is_paused = false;
    }
};

class MockSyncEngine final : public ISyncEngine {
    mutable std::mutex mutex;
    SimConfig cfg;
    EventRecorder recorder;
    std::unique_ptr<Simulation> sim;
    Clock::time_point origin, pausedAt;

    void update(Clock::time_point time) const {
        if (!sim || !sim->snap.is_running || sim->snap.is_paused) return;
        const auto elapsed = std::chrono::duration_cast<Us>(time - origin).count();
        const int64_t end = int64_t(cfg.duration_sec) * 1000000;
        if (end > 0 && elapsed >= end) {
            sim->advance(end);
            sim->stop();
        } else sim->advance(elapsed);
    }
public:
    std::string name() const override { return "离线模拟引擎"; }
    bool start(const SimConfig &config, std::string &error) override {
        std::lock_guard lock(mutex);
        error.clear();
        if (!config.validate(error)) return false;
        cfg = config;
        sim = std::make_unique<Simulation>(cfg, recorder);
        origin = Clock::now();
        return true;
    }
    void pause() override {
        std::lock_guard lock(mutex);
        if (!sim || sim->snap.is_paused) return;
        pausedAt = Clock::now();
        update(pausedAt);
        if (sim->snap.is_running) sim->snap.is_paused = true;
    }
    void resume() override {
        std::lock_guard lock(mutex);
        if (!sim || !sim->snap.is_paused) return;
        origin += Clock::now() - pausedAt;
        sim->snap.is_paused = false;
    }
    void stop() override {
        std::lock_guard lock(mutex);
        update(Clock::now());
        if (sim && sim->snap.is_running) sim->stop();
    }
    bool isRunning() const override {
        std::lock_guard lock(mutex);
        update(Clock::now());
        return sim && sim->snap.is_running;
    }
    RuntimeSnapshot getSnapshot() const override {
        std::lock_guard lock(mutex);
        update(Clock::now());
        if (!sim) return {};
        auto result = sim->snap;
        if (result.is_paused)
            for (auto &w : result.workers) w.state = State::Paused;
        return result;
    }
    const EventRecorder &getRecorder() const override { return recorder; }
    SimConfig getConfig() const override {
        std::lock_guard lock(mutex);
        return cfg;
    }
};
} // namespace

std::unique_ptr<ISyncEngine> createSyncEngine(SyncMode) {
    return std::make_unique<MockSyncEngine>();
}

SimSummary computeSummary(const SimConfig &cfg, const RuntimeSnapshot &snap, const EventRecorder &rec) {
    SimSummary s;
    s.total_duration_sec = snap.elapsed_sec;
    s.b1_put_count = snap.b1_total_put;
    s.b1_take_count = snap.b1_total_take;
    s.b2_put_count = snap.b2_total_put;
    s.b2_take_count = snap.b2_total_take;
    s.finished_items = snap.total_finished_items;
    s.theoretical_max_tps = std::min(1000 / (cfg.time_a_ms + cfg.time_b_ms),
                                     1000.0 * cfg.kiln_batch_k / cfg.time_c_ms);
    for (const auto &w : snap.workers) {
        auto &values = w.role == Role::A_Shape ? s.per_worker_a_done :
                       w.role == Role::B_Refine ? s.per_worker_b_done : s.per_worker_c_done;
        values.push_back(w.completed_count);
    }
    auto fairness = [](const std::vector<uint64_t> &values) {
        double sum = 0, squares = 0;
        for (double n : values) {
            sum += n;
            squares += n * n;
        }
        return squares ? sum * sum / (values.size() * squares) : 1.0;
    };
    s.jain_fairness_a = fairness(s.per_worker_a_done);
    s.jain_fairness_b = fairness(s.per_worker_b_done);
    if (snap.elapsed_sec <= 0) return s;
    const double us = snap.elapsed_sec * 1e6;
    s.throughput_per_sec = s.finished_items / snap.elapsed_sec;
    s.knife_util_ratio = rec.totalKnifeBusyUs() / us;
    s.kiln_idle_ratio = 1 - rec.totalKilnBusyUs() / us;
    const auto items = rec.copyCompletedItems();
    int64_t lastBatch = -1;
    for (const auto &item : items) {
        s.avg_item_latency_ms += (item.finished_us - item.created_us) / (1000.0 * items.size());
        s.avg_b1_wait_ms += (item.leave_b1_us - item.enter_b1_us) / (1000.0 * items.size());
        s.avg_b2_wait_ms += (item.leave_b2_us - item.enter_b2_us) / (1000.0 * items.size());
        if (item.finished_us != lastBatch) ++s.kiln_batches;
        lastBatch = item.finished_us;
    }
    if (s.kiln_batches)
        s.avg_kiln_fill_ratio = double(items.size()) / s.kiln_batches / cfg.kiln_batch_k;
    double prior = 0;
    int b1 = 0, b2 = 0;
    auto integrate = [&](double t) {
        s.b1_time_avg_len += b1 * (t - prior) / us;
        s.b2_time_avg_len += b2 * (t - prior) / us;
        prior = t;
    };
    const auto events = rec.copyEvents();
    for (const auto &e : events) {
        integrate(e.ts_us);
        b1 = e.b1_count;
        b2 = e.b2_count;
        if (e.type == Event::WaitBufferStart || e.type == Event::WaitKnifeStart ||
            e.type == Event::WaitKilnStart) ++s.total_block_events;
    }
    if (events.size() < cfg.max_trace_events) integrate(us);
    s.b1_avg_items_per_min = s.b1_time_avg_len;
    s.b2_avg_items_per_min = s.b2_time_avg_len;
    s.little_observed_L = s.b1_time_avg_len + s.b2_time_avg_len;
    s.little_predicted_L = s.throughput_per_sec * (s.avg_b1_wait_ms + s.avg_b2_wait_ms) / 1000;
    s.little_rel_error = std::abs(s.little_observed_L - s.little_predicted_L) /
                         std::max(s.little_observed_L, 1e-9);
    return s;
}

namespace {
std::string dateTime(const char *format) {
    const auto t = std::time(nullptr);
    std::ostringstream out;
    out << std::put_time(std::localtime(&t), format);
    return out.str();
}

std::string csvField(const std::string &value) {
    std::string out = "\"";
    if (!value.empty() && value.find_first_of("=+-@\t\r\n") == 0) out += '\'';
    for (char c : value) {
        if (c == '"') out += '"';
        out += c;
    }
    return out + '"';
}

class MockStorage final : public IStorage {
    std::vector<ExperimentRecord> records;
    uint64_t sequence = 0;
public:
    MockStorage() {
        // 每个示例使用同一离散模型，直接推进到结束，打开界面即可对比。
        const char *names[] = {"固定批次", "窑炉负载", "超时入窑", "动态批次"};
        for (int i = 0; i < 4; ++i) {
            ExperimentRecord r;
            auto &c = r.config;
            c.experiment_name = names[i];
            c.sync_mode = SyncMode(i);
            c.time_c_ms = i == 1 ? 680 : 220 + 30 * i;
            c.time_a_ms += 15 * i;
            c.kiln_batch_k = i == 2 ? 5 : 3;
            c.kiln_policy = i == 2 ? KilnPolicy::TimeoutBatch :
                            i == 3 ? KilnPolicy::DynamicBatch : KilnPolicy::FixedBatch;
            c.knife_policy = KnifePolicy(i % 2);
            r.notes = "离线示例";
            EventRecorder recorder;
            Simulation demo(c, recorder);
            demo.advance(c.duration_sec * 1000000LL);
            demo.stop();
            r.summary = computeSummary(c, demo.snap, recorder);
            std::string error;
            saveRecord(r, error);
        }
    }
    void setStorageFile(const std::string &) override {} // 仅保存在此实例中
    bool saveRecord(ExperimentRecord &r, std::string &error) override {
        error.clear();
        if (r.record_id.empty())
            r.record_id = dateTime("%Y%m%d_%H%M%S_") + std::to_string(++sequence);
        if (r.created_at.empty()) r.created_at = dateTime("%Y-%m-%d %H:%M:%S");
        for (const auto &old : records) {
            if (old.record_id == r.record_id) {
                error = "记录编号重复";
                return false;
            }
        }
        records.insert(records.begin(), r);
        return true;
    }
    std::vector<ExperimentRecord> loadAllRecords(std::string &error) const override {
        error.clear();
        return records;
    }
    std::vector<ExperimentRecord> queryRecords(const std::string &key, int mode) const override {
        std::vector<ExperimentRecord> out;
        for (const auto &r : records)
            if ((mode < 0 || int(r.config.sync_mode) == mode) &&
                (r.config.experiment_name.find(key) != std::string::npos ||
                 r.notes.find(key) != std::string::npos)) out.push_back(r);
        return out;
    }
    bool deleteRecord(const std::string &id, std::string &error) override {
        error.clear();
        auto it = std::find_if(records.begin(), records.end(),
                               [&](const auto &r) { return r.record_id == id; });
        if (it == records.end()) {
            error = "未找到指定记录";
            return false;
        }
        records.erase(it);
        return true;
    }
    bool exportCsv(const std::vector<ExperimentRecord> &rows, const std::string &path,
                   std::string &error) const override {
        error.clear();
        std::ofstream file(std::filesystem::u8path(path), std::ios::binary);
        file << "\xEF\xBB\xBF" "实验名称,时间,备注,同步方案,刀策略,窑策略,m,n,k,A人数,B人数,C人数,"
                "运行时间(s),成品数,吞吐率(件/s),平均延迟(ms),窑空闲率,阻塞次数,"
                "Jain_A,Jain_B,Little相对误差,B1放入,B1取出,B2放入,B2取出,B1平均占用,B2平均占用\r\n";
        for (const auto &r : rows) {
            const auto &c = r.config;
            const auto &s = r.summary;
            file << csvField(c.experiment_name) << ',' << csvField(r.created_at) << ','
                 << csvField(r.notes) << ',' << int(c.sync_mode) << ',' << int(c.knife_policy)
                 << ',' << int(c.kiln_policy) << ',' << c.buffer1_cap << ',' << c.buffer2_cap
                 << ',' << c.kiln_batch_k << ',' << c.num_a << ',' << c.num_b << ',' << c.num_c
                 << ',' << s.total_duration_sec << ',' << s.finished_items << ',' << s.throughput_per_sec
                 << ',' << s.avg_item_latency_ms << ',' << s.kiln_idle_ratio << ',' << s.total_block_events
                 << ',' << s.jain_fairness_a << ',' << s.jain_fairness_b << ',' << s.little_rel_error
                 << ',' << s.b1_put_count << ',' << s.b1_take_count << ',' << s.b2_put_count << ','
                 << s.b2_take_count << ',' << s.b1_avg_items_per_min << ',' << s.b2_avg_items_per_min << "\r\n";
        }
        file.close();
        if (!file) error = "写入 CSV 失败，请检查目录权限或文件是否已被占用";
        return error.empty();
    }
};
} // namespace

std::unique_ptr<IStorage> createStorage(const std::string &) {
    return std::make_unique<MockStorage>();
}
} // namespace pottery
