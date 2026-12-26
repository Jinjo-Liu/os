#pragma once

#include "types.h"
#include "event_recorder.h"
#include <memory>
#include <string>

namespace pottery {

class ISyncEngine {
public:
    virtual ~ISyncEngine() = default;

    virtual std::string name() const = 0;
    virtual bool start(const SimConfig &cfg, std::string &err_msg) = 0;
    virtual void pause() = 0;
    virtual void resume() = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;
    virtual RuntimeSnapshot getSnapshot() const = 0;
    virtual const EventRecorder &getRecorder() const = 0;
    virtual SimConfig getConfig() const = 0;
};

// 四套具体引擎的构造函数声明（供 engine_factory.cpp 汇总）
std::unique_ptr<ISyncEngine> createWinSemaphoreEngine();
std::unique_ptr<ISyncEngine> createAndSemaphoreSetEngine();
std::unique_ptr<ISyncEngine> createMonitorEngine();
std::unique_ptr<ISyncEngine> createLockFreeRingEngine();

// 统一工厂
std::unique_ptr<ISyncEngine> createSyncEngine(SyncMode mode);

} // namespace pottery
