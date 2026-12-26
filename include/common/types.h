#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pottery {

enum class SyncMode : int {
    WinSemaphore = 0,     // 宋宸宇：Windows 原生最少信号量
    AndSemaphoreSet = 1,  // 宋宸宇：AND 型信号量集 (Swait)
    Monitor = 2,          // 王梓航：管程 (CRITICAL_SECTION + CONDITION_VARIABLE)
    LockFreeRing = 3      // 王梓航：无锁环形队列 + 细粒度资源锁
};

enum class KnifePolicy : int {
    DefaultOS = 0,        // 默认：直接走同步内核自身的锁/信号量，不做额外优先级干预
    BackpressureAging = 1 // 刘阳：按两个缓冲区当前占用动态分刀 + 等待超时防饥饿老化
};

enum class KilnPolicy : int {
    FixedBatch = 0,       // 固定凑满 k 个才开烧
    TimeoutBatch = 1,     // 凑满 k 个或等待满 kiln_timeout_ms（至少 1 个）即开烧
    DynamicBatch = 2      // 根据上游近期到达率动态调整目标批次大小 [1, k]
};

enum class WorkerRole : int {
    A_Shape = 0,          // 塑形工人
    B_Refine = 1,         // 精修上色工人
    C_Kiln = 2            // 烧制工人
};

enum class WorkerState : int {
    Idle = 0,             // 空闲 / 准备中
    WaitingBuffer = 1,    // 等待缓冲区空位或物品（阻塞）
    WaitingKnife = 2,     // 等待泥塑刀（阻塞）
    WaitingKiln = 3,      // 等待窑（阻塞）
    WorkingKnife = 4,     // 持刀工作中（A塑形 或 B精修）
    WorkingKiln = 5,      // 烧窑中（C烧制）
    Paused = 6,           // 已暂停
    Stopped = 7           // 已结束
};

enum class EventType : int {
    WaitBufferStart = 0,
    WaitBufferEnd = 1,
    WaitKnifeStart = 2,
    WaitKnifeEnd = 3,
    KnifeAcquire = 4,
    KnifeRelease = 5,
    Buffer1Put = 6,
    Buffer1Take = 7,
    Buffer2Put = 8,
    Buffer2Take = 9,
    WaitKilnStart = 10,
    WaitKilnEnd = 11,
    KilnFireStart = 12,
    KilnFireEnd = 13
};

// 单件陶器的全生命周期时间戳（单位：微秒，相对于仿真启动时刻 t=0）
struct PotteryItem {
    uint64_t id = 0;
    int64_t created_us = 0;      // A 开始塑形
    int64_t enter_b1_us = 0;     // 放入 Buffer1
    int64_t leave_b1_us = 0;     // B 从 Buffer1 取出
    int64_t enter_b2_us = 0;     // B 放入 Buffer2
    int64_t leave_b2_us = 0;     // C 从 Buffer2 取出
    int64_t finished_us = 0;     // C 烧制完成出窑
};

// 单条微秒级运行事件（供甘特图与等待段分析）
struct EventRecord {
    int64_t ts_us = 0;           // 相对启动时间的微秒数
    uint32_t worker_uid = 0;     // A: 0..num_a-1, B: 100..100+num_b-1, C: 200..200+num_c-1
    WorkerRole role = WorkerRole::A_Shape;
    EventType type = EventType::Buffer1Put;
    uint64_t item_id = 0;        // 关联的陶器编号（无关联填 0）
    int b1_count = 0;            // 事件发生瞬间 Buffer1 物品数
    int b2_count = 0;            // 事件发生瞬间 Buffer2 物品数
    int blocked_count = 0;       // 事件发生瞬间总阻塞线程数
    int extra_val = 0;           // 附加值（如 KilnFireStart 时填本次实际入窑个数）
};

// 单名工人的实时状态（供 UI 动画渲染）
struct WorkerRuntimeInfo {
    uint32_t worker_uid = 0;
    WorkerRole role = WorkerRole::A_Shape;
    WorkerState state = WorkerState::Idle;
    uint64_t current_item_id = 0;
    uint64_t completed_count = 0;
};

// 仿真输入参数配置
struct SimConfig {
    std::string experiment_name = "默认实验";

    int buffer1_cap = 5;         // m
    int buffer2_cap = 6;         // n
    int kiln_batch_k = 3;        // k
    int num_a = 2;               // A 工人数量
    int num_b = 2;               // B 工人数量
    int num_c = 1;               // C 工人数量
    double time_a_ms = 80.0;     // A 塑形平均耗时 (ms)
    double time_b_ms = 60.0;     // B 精修平均耗时 (ms)
    double time_c_ms = 250.0;    // C 烧制一窑平均耗时 (ms)

    bool random_interval = true; // 开启后单次耗时在 [0.5x, 1.5x] 内均匀随机
    uint32_t random_seed = 42;   // 固定随机种子，保证对照组可复现
    int duration_sec = 20;       // 定时自动停止秒数；0 表示仅手动 stop()

    SyncMode sync_mode = SyncMode::WinSemaphore;
    KnifePolicy knife_policy = KnifePolicy::DefaultOS;
    KilnPolicy kiln_policy = KilnPolicy::FixedBatch;

    double kiln_timeout_ms = 500.0;
    double aging_threshold_ms = 200.0;
    double b2_low_ratio = 0.30;
    double b2_high_ratio = 0.80;

    bool enable_trace = true;
    uint32_t max_trace_events = 200000;

    bool validate(std::string &err_msg) const {
        if (buffer1_cap < 1) { err_msg = "Buffer1 容量 m 必须 >= 1"; return false; }
        if (kiln_batch_k < 1) { err_msg = "每窑烧制个数 k 必须 >= 1"; return false; }
        if (buffer2_cap < kiln_batch_k) {
            err_msg = "Buffer2 容量 n 必须 >= 每窑个数 k，否则 C 永远凑不满一窑会死锁";
            return false;
        }
        if (num_a < 1 || num_b < 1 || num_c < 1) {
            err_msg = "A、B、C 工人数量均必须 >= 1";
            return false;
        }
        if (time_a_ms <= 0.0 || time_b_ms <= 0.0 || time_c_ms <= 0.0) {
            err_msg = "工人操作耗时必须 > 0";
            return false;
        }
        return true;
    }
};

// 实时运行快照（UI 线程每 30~50ms 拉取一次）
struct RuntimeSnapshot {
    bool is_running = false;
    bool is_paused = false;
    double elapsed_sec = 0.0;

    int b1_cap = 0;
    int b1_count = 0;
    int b1_free = 0;
    int b2_cap = 0;
    int b2_count = 0;
    int b2_free = 0;

    int blocked_total = 0;
    int blocked_a = 0;
    int blocked_b = 0;
    int blocked_c = 0;

    int knife_holder_uid = -1;
    int kiln_holder_uid = -1;
    int kiln_current_batch = 0;

    uint64_t b1_total_put = 0;
    uint64_t b1_total_take = 0;
    uint64_t b2_total_put = 0;
    uint64_t b2_total_take = 0;
    uint64_t total_finished_items = 0;

    std::vector<WorkerRuntimeInfo> workers;
};

// 运行结束后的汇总统计
struct SimSummary {
    double total_duration_sec = 0.0;
    uint64_t b1_put_count = 0;
    uint64_t b1_take_count = 0;
    uint64_t b2_put_count = 0;
    uint64_t b2_take_count = 0;
    double b1_avg_items_per_min = 0.0;
    double b2_avg_items_per_min = 0.0;

    uint64_t kiln_batches = 0;
    uint64_t finished_items = 0;
    double throughput_per_sec = 0.0;
    double theoretical_max_tps = 0.0;
    double avg_item_latency_ms = 0.0;
    double avg_b1_wait_ms = 0.0;
    double avg_b2_wait_ms = 0.0;
    double b1_time_avg_len = 0.0;
    double b2_time_avg_len = 0.0;
    double knife_util_ratio = 0.0;
    double kiln_idle_ratio = 0.0;
    double avg_kiln_fill_ratio = 0.0;
    uint64_t total_block_events = 0;
    double jain_fairness_a = 1.0;
    double jain_fairness_b = 1.0;

    double little_observed_L = 0.0;
    double little_predicted_L = 0.0;
    double little_rel_error = 0.0;

    std::vector<uint64_t> per_worker_a_done;
    std::vector<uint64_t> per_worker_b_done;
    std::vector<uint64_t> per_worker_c_done;
};

// 持久化存储的单条历史实验记录
struct ExperimentRecord {
    std::string record_id;
    std::string created_at;
    std::string notes;
    SimConfig config;
    SimSummary summary;
};

} // namespace pottery
