#include "common/i_storage.h"
#include "json.hpp"

namespace pottery {

// TODO(王梓航): 按 docs/接口文档与任务说明.md 5.4 节实现汇总指标计算与 JSON 本地存取
SimSummary computeSummary(const SimConfig &,
                          const RuntimeSnapshot &final_snap,
                          const EventRecorder &) {
    SimSummary s;
    s.total_duration_sec = final_snap.elapsed_sec;
    s.b1_put_count = final_snap.b1_total_put;
    s.b1_take_count = final_snap.b1_total_take;
    s.b2_put_count = final_snap.b2_total_put;
    s.b2_take_count = final_snap.b2_total_take;
    s.finished_items = final_snap.total_finished_items;
    return s;
}

namespace {
class JsonStorageStub : public IStorage {
public:
    explicit JsonStorageStub(std::string path) : path_(std::move(path)) {}
    void setStorageFile(const std::string &file_path) override { path_ = file_path; }
    bool saveRecord(ExperimentRecord &, std::string &) override { return true; }
    std::vector<ExperimentRecord> loadAllRecords(std::string &) const override { return {}; }
    std::vector<ExperimentRecord> queryRecords(const std::string &, int) const override { return {}; }
    bool deleteRecord(const std::string &, std::string &) override { return true; }
    bool exportCsv(const std::vector<ExperimentRecord> &, const std::string &, std::string &) const override {
        return true;
    }
private:
    std::string path_;
};
} // namespace

std::unique_ptr<IStorage> createStorage(const std::string &file_path) {
    return std::make_unique<JsonStorageStub>(file_path);
}

} // namespace pottery
