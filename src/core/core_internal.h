#pragma once
// 成员 4 内部公共工具（不属于冻结区，可自由修改）
#include <chrono>
#include <cstdint>
#include <memory>
#include <windows.h>

#include "common/i_sync_engine.h"

namespace pottery {
namespace detail {

inline int64_t nowUsSteady() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now() - t0).count();
}

// 可中断睡眠：等待 stop 事件，最多 ms 毫秒。返回 false 表示收到停止信号。
inline bool interruptibleSleepMs(HANDLE stopEvent, int ms) {
    if (ms <= 0) return true;
    DWORD r = WaitForSingleObject(stopEvent, static_cast<DWORD>(ms));
    return r == WAIT_TIMEOUT;
}

} // namespace detail


} // namespace pottery
