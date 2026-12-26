#include "common/i_sync_engine.h"

namespace pottery {

// TODO(宋宸宇): 按 docs/接口文档与任务说明.md 5.2 节实现 Windows 原生最少信号量引擎
namespace {
class WinSemaphoreEngineStub : public ISyncEngine {
public:
    std::string name() const override { return "Windows原生最少信号量(待实现)"; }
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

std::unique_ptr<ISyncEngine> createWinSemaphoreEngine() {
    return std::make_unique<WinSemaphoreEngineStub>();
}

} // namespace pottery
