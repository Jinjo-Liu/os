#include "common/i_storage.h"
#include "common/i_sync_engine.h"

// TODO(左恒健): 离线开发 UI 时开启 -DUSE_MOCK_FOR_GUI=ON，在此实现假引擎与假存储
namespace pottery {

namespace {
class MockEngine : public ISyncEngine {
public:
    std::string name() const override { return "MockEngine(离线UI调试用)"; }
    bool start(const SimConfig &cfg, std::string &err_msg) override {
        if (!cfg.validate(err_msg)) return false;
        cfg_ = cfg;
        running_ = true;
        return true;
    }
    void pause() override { paused_ = true; }
    void resume() override { paused_ = false; }
    void stop() override { running_ = false; }
    bool isRunning() const override { return running_; }
    RuntimeSnapshot getSnapshot() const override {
        RuntimeSnapshot s;
        s.is_running = running_;
        s.is_paused = paused_;
        s.b1_cap = cfg_.buffer1_cap;
        s.b2_cap = cfg_.buffer2_cap;
        return s;
    }
    const EventRecorder &getRecorder() const override { return recorder_; }
    SimConfig getConfig() const override { return cfg_; }
private:
    SimConfig cfg_;
    EventRecorder recorder_;
    bool running_ = false;
    bool paused_ = false;
};
} // namespace

std::unique_ptr<ISyncEngine> createSyncEngine(SyncMode) {
    return std::make_unique<MockEngine>();
}

} // namespace pottery
