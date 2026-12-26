#include "common/i_sync_engine.h"

namespace pottery {

// TODO(王梓航): 按 docs/接口文档与任务说明.md 5.4 节实现管程引擎 (CRITICAL_SECTION + CONDITION_VARIABLE)
namespace {
class MonitorEngineStub : public ISyncEngine {
public:
    std::string name() const override { return "管程(待实现)"; }
    bool start(const SimConfig &cfg, std::string &err_msg) override {
        if (!cfg.validate(err_msg)) return false;
        cfg_ = cfg;
        return true;
    }
    void pause() override {}
    void resume() override {}
    void stop() override {}
    bool isRunning() const override { return false; }
    RuntimeSnapshot getSnapshot() const override { return {}; }
    const EventRecorder &getRecorder() const override { return recorder_; }
    SimConfig getConfig() const override { return cfg_; }
private:
    SimConfig cfg_;
    EventRecorder recorder_;
};
} // namespace

std::unique_ptr<ISyncEngine> createMonitorEngine() {
    return std::make_unique<MonitorEngineStub>();
}

} // namespace pottery
